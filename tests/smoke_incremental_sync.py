"""Installed all-backend incremental evidence; loopback only, actual body counts."""
import argparse
from collections import Counter
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from daggerml import core, remotes
from daggerml._incremental_files import Manifest
import sync_smoke_helpers as full

MAP = full.MAP


class Client:
    def __init__(self, work, env=None, config=None, server=None):
        self.work, self.env, self.config, self.server = work, {**os.environ, **(env or {})}, config, server
        self.driver = work / "consumer.py"
        shutil.copyfile(Path(__file__).with_name("incremental_consumer.py"), self.driver)
        self.results = []; self.use_pack_cache = server is not None

    def prepare(self, label, source, root, state, ref, expected, operation):
        return self.run(label, "-R", source, "prepare", "upstream", ref, "--source-id", root,
                        "--state", state, "--expected", expected, "--operation-id", operation)

    def fetch(self, label, state, root, local, ref, expected, **kwargs):
        return self.run(label, "-R", local, "fetch", "upstream", ref, "--source-id", root,
                        "--state", state, "--expected", expected, **kwargs)

    def run(self, label, *args, ok=True, status=None, map_size=None):
        report = self.work / (label + ".json")
        command = [sys.executable, "-IB", str(self.driver), "--map-size", str(MAP if map_size is None else map_size)]
        if self.config: command.extend(("--ssh-config", str(self.config), "--timeout", "180"))
        if self.use_pack_cache: command.extend(("--pack-cache", str(self.work / "pack-cache")))
        start = len(self.server.wire) if self.server else 0
        command.extend(map(str, args))
        child = subprocess.run(command, capture_output=True, text=True, timeout=240,
                               env={**self.env, "DML_INCREMENTAL_OBSERVATIONS": str(report)})
        observation = {"label": label, "code": child.returncode, "output": child.stdout.strip(),
                       "error": child.stderr.strip(), **json.loads(report.read_bytes())}
        if self.server:
            from s3_loopback_support import wire_snapshot
            wire = wire_snapshot(self.server, start); observation["wire"] = wire
            observation["requests"] = {method: sum(row["method"] == method for row in wire) for method in ("GET", "HEAD", "PUT")}
            observation["body_sent"] = sum(row["request_body_bytes"] for row in wire)
            observation["body_received"] = sum(row["response_body_bytes"] for row in wire)
            observation["pack_body_sent"] = sum(row["request_body_bytes"] for row in wire if "/packs/" in row["key"])
            observation["pack_body_received"] = sum(row["response_body_bytes"] for row in wire if "/packs/" in row["key"])
        else:
            observation["piece_body_sent"] = sum(row["bytes"] for row in observation["transfers"]
                                                   if row["kind"] == "pieces" and row["op"] == "put")
            observation["piece_body_received"] = sum(row["bytes"] for row in observation["transfers"]
                                                       if row["kind"] == "pieces" and row["op"] == "get")
        self.results.append(observation); print(json.dumps(observation), flush=True)
        if ok: assert child.returncode == 0 and len(child.stdout.strip()) == 32 and not child.stderr, observation
        else: assert child.returncode != 0 and not child.stdout and (status is None or status in child.stderr), observation
        return observation


def verify(path, root, expected):
    """Independent public-binding all-parent and exact payload verification."""
    pending, seen = [root], set()
    with full.txn(path) as txn:
        while pending:
            commit = pending.pop()
            if commit.hex() in seen: continue
            seen.add(commit.hex())
            view, tree, count = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, commit))
            pending.extend(core.object_view_parent(view, i) for i in range(count))
            tree_view, _, _ = core.object_decode(core.txn_get_object(txn, core.REC_TREE, tree))
            dag, _ = core.object_view_entry(tree_view, 0)
            _, node, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, dag))
            _, datum, _ = core.object_decode(core.txn_get_object(txn, core.REC_NODE, node))
            payload, kind = core.datum_decode(core.txn_get_datum(txn, datum))
            value, size = expected[commit.hex()]; prefix = f"payload-{value:04d}-".encode()
            wanted = (prefix + b"x" * size)[:size]
            assert kind == core.DATUM_STRING and len(payload) == size and hashlib.sha256(payload).digest() == hashlib.sha256(wanted).digest()
    assert seen == set(expected)


def manifest(state):
    intent = json.loads((state / "intent.json").read_bytes())
    return intent, Manifest(state / "data/manifests" / intent["manifest_sha256"])


def exercise_repository(work, backend, size):
    work.mkdir()
    source, peer, local = (work / name for name in ("source", "peer", "local"))
    selected, commits = full.history(source, size)
    expected = {key: (value, size) for key, value in commits.items()}
    replacement = full.seed(peer, "private", 99, 1024)
    local_head = full.seed(local, "main", 100, 1024)
    @contextmanager
    def transport():
        if backend == "ssh":
            with full.ssh_server(work, peer) as (config, marker):
                yield Client(work, config=config), {"host": "dml-full-loopback"}, marker
        else: yield Client(work), {"repository": str(peer)}, None
    with transport() as (client, target, drop):
        for path in (source, local):
            with full.core_repo(path) as handle:
                remotes.add_remote(handle, b"upstream", backend.encode("ascii"), target)
        state, fetched = work / "push-state", work / "fetch-state"
        client.prepare("prepare", source, selected.hex(), state, "main", "absent", "initial")
        intent, first = manifest(state)
        assert first.count == 45 and (first.total > 64 << 20 if size*9 > 64 << 20 else first.total > size*9)
        before = full.identity(peer)
        if backend == "ssh":
            (work / "unsupported-profile").touch()
            client.run("capability-refused", "push", "--state", state, ok=False, status="unsupported_profile")
            (work / "unsupported-profile").unlink()
            assert not (peer / ".dml-incremental-sync-v1").exists()
        paused = client.run("push-paused", "--piece-budget", "3", "push", "--state", state, ok=False, status="paused")
        assert full.identity(peer) == before and full.head(peer) is None
        source.rename(work / "retired-source"); source = work / "retired-source"
        resumed = client.run("push-resumed", "resume", state)
        assert paused["piece_body_sent"]+resumed["piece_body_sent"] == sum(length for _, length in first.rows())
        assert paused["piece_body_received"]+resumed["piece_body_received"] == 0
        verify(peer, selected, expected)
        pieces = peer / ".dml-incremental-sync-v1/pieces"
        client.run("fetch-paused", "--piece-budget", "3", "-R", local, "fetch", "upstream", "main", "--state", fetched,
                   "--source-id", selected.hex(), "--expected", "absent", ok=False, status="paused")
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") is None
        full.point(peer, "main", replacement)
        corrupt = next((fetched / "data/pieces").glob("[0-9a-f]"*64)); corrupt.write_bytes(corrupt.read_bytes()[:-1])
        client.run("fetch-corrupt", "resume", fetched, ok=False, status="integrity_error")
        assert full.head(local, remote="upstream") is None
        corrupt.unlink(); client.run("fetch-resumed", "resume", fetched)
        verify(local, selected, expected)
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") == selected.hex()
        full.point(peer, "main", selected)
        for ref, expected_tip, operation in (("mirror", "absent", "mirror"), ("main", selected.hex(), "old-same")):
            saved = work / (operation+"-state")
            client.prepare(operation+"-prepare", source, selected.hex(), saved, ref, expected_tip, operation)
            result = client.run(operation+"-push", "push", "--state", saved)
            assert result["piece_body_sent"] == result["piece_body_received"] == 0
        changed = full.seed(source, "changed", 10, 1024, selected); next_root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), next_root.hex(): (10, 1024)}
        next_state, next_fetch = work / "next-state", work / "next-fetch"
        client.prepare("next-prepare", source, next_root.hex(), next_state, "main", selected.hex(), "next")
        _, second = manifest(next_state); old_hashes = {digest for digest, _ in first.rows()}
        new_rows = [(digest, length) for digest, length in second.rows() if digest not in old_hashes]
        assert Counter((digest, length) for digest, length in second.rows() if digest in old_hashes) == Counter(first.rows())
        assert second.count == 51 and len(new_rows) == 6 and sum(length for _, length in new_rows) == 1452
        shutil.rmtree(peer / ".dml-incremental-sync-v1")
        changed_push = client.run("changed-push", "push", "--state", next_state)
        assert changed_push["piece_body_sent"] == 1452 and changed_push["piece_body_received"] == 0
        verify(peer, next_root, expected_next)
        shutil.rmtree(fetched / "data")
        changed_fetch = client.fetch("changed-fetch", next_fetch, next_root.hex(), local, "main", selected.hex())
        assert changed_fetch["piece_body_sent"] == 0 and changed_fetch["piece_body_received"] == 1452
        verify(local, next_root, expected_next); assert full.head(local) == local_head.hex()
        same = work / "same-state"
        client.prepare("same-prepare", source, next_root.hex(), same, "main", next_root.hex(), "same")
        result = client.run("same-tip", "push", "--state", same)
        assert result["piece_body_sent"] == result["piece_body_received"] == 0
        result = client.fetch("same-fetch", work / "same-fetch", next_root.hex(), local, "main", next_root.hex())
        assert result["piece_body_sent"] == result["piece_body_received"] == 0
        with full.core_repo(local) as repo:
            core.repo_apply_tracking(repo, b"upstream", b"main", next_root, b"reviewed", None)
        verify(local, next_root, expected_next)
        assert full.head(local, "reviewed") == next_root.hex() and full.head(local) == local_head.hex()
        extra = full.seed(source, "extra", 11, 1024, next_root); lost_piece = work / "lost-piece"
        client.prepare("piece-prepare", source, extra.hex(), lost_piece, "piece-review", "absent", "piece")
        if drop:
            (work / "drop-piece").touch()
            result = client.run("piece-ack-lost", "push", "--state", lost_piece, ok=False, status="transport_error")
            saved = core.operation_load(lost_piece)
            try: lifecycle = core.operation_inspect(saved)
            finally: core.operation_close(saved)
            result["publication_lifecycle"] = lifecycle
            assert not lifecycle["attempted"] and not lifecycle["acknowledged"] and not lifecycle["completed"]
            completed = full.staged(pieces); client.run("piece-resumed", "resume", lost_piece)
            assert all(full.staged(pieces).get(key) == value for key, value in completed.items())
        else: client.run("piece-resumed", "push", "--state", lost_piece)
        lost = work / "lost-final"
        client.prepare("lost-prepare", source, next_root.hex(), lost, "lost-review", "absent", "lost")
        if drop: drop.touch()
        client.run("lost-publication", "push", "--state", lost, ok=backend == "filesystem", status="outcome_unknown")
        client.run("lost-lookup", "lookup", lost)
        stale = work / "stale-state"
        client.prepare("stale-prepare", source, next_root.hex(), stale, "main", selected.hex(), "stale")
        frozen = full.identity(peer)
        client.run("stale-rejected", "push", "--state", stale, ok=False, status="invalid_state")
        assert full.identity(peer) == frozen
        with full.txn(peer, True) as txn:
            for ref in ("main", "mirror", "piece-review", "lost-review"):
                core.txn_ref_update(txn, ref.encode(), replacement)
            core.txn_collect_garbage(txn); core.txn_commit(txn)
        shutil.rmtree(peer / ".dml-incremental-sync-v1"); shutil.rmtree(source); shutil.rmtree(state / "data")
        frozen = full.identity(peer)
        client.run("historical-lookup", "lookup", state); client.run("historical-retry", "push", "--state", state)
        assert full.identity(peer) == frozen
        (work / "summary.json").write_text(json.dumps({"backend": backend, "first_stream_bytes": first.total,
            "first_frames": first.count, "changed_stream_bytes": second.total, "changed_frames": second.count,
            "shared_frames": first.count, "new_required_frame_bytes": 1452, "observations": client.results}, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__); parser.add_argument("work", type=Path)
    parser.add_argument("--backend", choices=("filesystem", "ssh", "s3", "all"), default="all")
    parser.add_argument("--record-bytes", type=int, default=8 << 20)
    parser.add_argument("--s3-adapter", type=Path, help="installed dml-remote-s3 executable (default: PATH)")
    args = parser.parse_args(); args.work.mkdir()
    for backend in (("filesystem", "ssh", "s3") if args.backend == "all" else (args.backend,)):
        if backend == "s3":
            from packed_incremental_smoke import exercise
            exercise(args.work / backend, args.record_bytes, args.s3_adapter, Client, verify)
        else: exercise_repository(args.work / backend, backend, args.record_bytes)
    print("Installed incremental consumers passed; real AWS/IAM/TLS not exercised.")


if __name__ == "__main__": main()

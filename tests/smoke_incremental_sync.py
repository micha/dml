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
from s3_loopback_support import s3_adapter_environment, s3_server, wire_snapshot

MAP = full.MAP


class Client:
    def __init__(self, work, env=None, config=None, server=None):
        self.work, self.env, self.config, self.server = work, {**os.environ, **(env or {})}, config, server
        self.driver = work / "consumer.py"
        shutil.copyfile(Path(__file__).with_name("incremental_consumer.py"), self.driver)
        self.results = []
        self.use_manifest_cache = server is not None

    def prepare(self, label, source, root, state, ref, expected, operation):
        return self.run(label, "-R", source, "prepare", "upstream", ref, "--source-id", root,
                        "--state", state, "--expected", expected, "--operation-id", operation)

    def fetch(self, label, state, root, local, ref, expected, **kwargs):
        return self.run(label, "-R", local, "fetch", "upstream", ref, "--source-id", root,
                        "--state", state, "--expected", expected, **kwargs)

    def run(self, label, *args, ok=True, status=None):
        report = self.work / (label + ".json")
        command = [sys.executable, "-IB", str(self.driver), "--map-size", str(MAP)]
        if self.config:
            command.extend(("--ssh-config", str(self.config), "--timeout", "180"))
        if self.use_manifest_cache:
            command.extend(("--manifest-cache", str(self.work / "manifest-cache")))
        start = len(self.server.wire) if self.server else 0
        command.extend(map(str, args))
        child = subprocess.run(command, capture_output=True, text=True, timeout=240,
                               env={**self.env, "DML_INCREMENTAL_OBSERVATIONS": str(report)})
        observation = {"label": label, "code": child.returncode, "output": child.stdout.strip(),
                       "error": child.stderr.strip(), **json.loads(report.read_bytes())}
        if self.server:
            wire = wire_snapshot(self.server, start)
            observation["wire"] = wire
            observation["requests"] = {method: sum(row["method"] == method for row in wire) for method in ("GET", "HEAD", "PUT")}
            observation["body_sent"] = sum(row["request_body_bytes"] for row in wire)
            observation["body_received"] = sum(row["response_body_bytes"] for row in wire)
            observation["piece_body_sent"] = sum(row["request_body_bytes"] for row in wire if "/pieces/" in row["key"])
            observation["piece_body_received"] = sum(row["response_body_bytes"] for row in wire if "/pieces/" in row["key"])
        else:
            observation["piece_body_sent"] = sum(row["bytes"] for row in observation["transfers"]
                                                   if row["kind"] == "pieces" and row["op"] == "put")
            observation["piece_body_received"] = sum(row["bytes"] for row in observation["transfers"]
                                                       if row["kind"] == "pieces" and row["op"] == "get")
        self.results.append(observation)
        print(json.dumps(observation), flush=True)
        if ok:
            assert child.returncode == 0 and len(child.stdout.strip()) == 32 and not child.stderr, observation
        else:
            assert child.returncode != 0 and not child.stdout and (status is None or status in child.stderr), observation
        return observation


def verify(path, root, expected):
    """Independent public-binding all-parent and exact payload verification."""
    pending, seen = [root], set()
    with full.txn(path) as txn:
        while pending:
            commit = pending.pop()
            if commit.hex() in seen:
                continue
            seen.add(commit.hex())
            view, tree, count = core.object_decode(core.txn_get_object(txn, core.REC_COMMIT, commit))
            pending.extend(core.object_view_parent(view, i) for i in range(count))
            tree_view, _, _ = core.object_decode(core.txn_get_object(txn, core.REC_TREE, tree))
            dag, _ = core.object_view_entry(tree_view, 0)
            _, node, _ = core.object_decode(core.txn_get_object(txn, core.REC_DAG, dag))
            _, datum, _ = core.object_decode(core.txn_get_object(txn, core.REC_NODE, node))
            payload, kind = core.datum_decode(core.txn_get_datum(txn, datum))
            value, size = expected[commit.hex()]
            prefix = f"payload-{value:04d}-".encode()
            wanted = (prefix + b"x" * size)[:size]
            assert kind == core.DATUM_STRING and len(payload) == size and hashlib.sha256(payload).digest() == hashlib.sha256(wanted).digest()
    assert seen == set(expected)


def manifest(state):
    intent = json.loads((state / "intent.json").read_bytes())
    return intent, Manifest(state / "data" / "manifests" / intent["manifest_sha256"])


def piece_reads(wire):
    return Counter((row["key"].rsplit("/", 1)[1], row["response_body_bytes"])
                   for row in wire if row["method"] == "GET" and row["status"] == 200
                   and "/pieces/" in row["key"])


def audit_cas_fetch(selection, continuation, manifest, transferred):
    """Separate native SELECT closure validation from sealed FETCH transfer."""
    boundaries = [index for index, row in enumerate(selection["wire"])
                  if row["method"] == "GET" and row["key"].endswith("/manifests/" + manifest.digest)]
    assert len(boundaries) == 2, boundaries
    boundary = boundaries[1]
    assert piece_reads(selection["wire"][:boundary]) == Counter(manifest.rows())
    assert piece_reads(selection["wire"][boundary:] + continuation) == Counter(transferred)


def exercise(work, backend, size, s3_adapter=None):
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
                yield Client(work, config=config), {"host": "dml-full-loopback"}, marker, None
        elif backend == "s3":
            with s3_server(work) as server, s3_adapter_environment(work, server, adapter=s3_adapter) as env:
                yield Client(work, env, server=server), {
                    "bucket": "dml-full-fixture", "prefix": "repository", "region": "us-east-1"}, None, server
        else:
            yield Client(work), {"repository": str(peer)}, None, None

    with transport() as (client, target, drop, server):
        for path in (source, local):
            with full.core_repo(path) as handle:
                remotes.add_remote(handle, b"upstream", backend.encode("ascii"), target)
        state, fetched = work / "push-state", work / "fetch-state"
        client.prepare("prepare", source, selected.hex(), state, "main", "absent", "initial")
        intent, first = manifest(state)
        assert first.count == 45 and (first.total > 64 << 20 if size * 9 > 64 << 20 else first.total > size * 9)
        before = full.identity(peer)
        if backend == "ssh":
            (work / "unsupported-profile").touch()
            client.run("capability-refused", "push", "--state", state, ok=False, status="unsupported_profile")
            (work / "unsupported-profile").unlink()
            assert not (peer / ".dml-incremental-sync-v1").exists()
        elif server:
            metadata = server.objects / "repository" / "metadata.json"
            metadata.parent.mkdir()
            metadata.write_bytes(encoded_json({"profile": "dml-full-sync-v1", "progress_scope": "stream-sha256",
                                               "version": 1, "heads": {}, "receipts": {}}))
            refused = client.run("m1-layout-refused", "push", "--state", state, ok=False, status="unsupported_profile")
            assert refused["requests"]["PUT"] == 0
            metadata.unlink()
        paused = client.run("push-paused", "--piece-budget", "3", "push", "--state", state, ok=False, status="paused")
        assert full.identity(peer) == before and full.head(peer) is None
        source.rename(work / "retired-source")
        source = work / "retired-source"
        resumed = client.run("push-resumed", "resume", state)
        # Actual record bodies exclude the current multi-root DMLL header.
        first_frame_bytes = sum(length for _, length in first.rows())
        assert paused["piece_body_sent"] + resumed["piece_body_sent"] == first_frame_bytes
        assert paused["piece_body_received"] + resumed["piece_body_received"] == (first_frame_bytes if server else 0)
        if not server:
            verify(peer, selected, expected)
        pieces = server.objects / "repository" / "pieces" if server else peer / ".dml-incremental-sync-v1" / "pieces"
        original_pieces = full.staged(pieces)
        received = client.run("fetch-paused", "--piece-budget", "3", "-R", local, "fetch", "upstream", "main",
                              "--state", fetched, "--source-id", selected.hex(), "--expected", "absent",
                              ok=False, status="paused")
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") is None
        # Verify captured source selection survives head movement in a new process.
        if not server:
            full.point(peer, "main", replacement)
        else:
            saved_metadata = metadata.read_bytes()
            value = json.loads(saved_metadata)
            value["heads"].pop("main")
            metadata.write_bytes(json.dumps(value, sort_keys=True, separators=(",", ":")).encode())
        # A completed but damaged local frame is never trusted on resume.
        corrupt = next((fetched / "data" / "pieces").glob("[0-9a-f]" * 64))
        reacquired = corrupt.name, corrupt.stat().st_size
        corrupt.write_bytes(corrupt.read_bytes()[:-1])
        client.run("fetch-corrupt", "resume", fetched, ok=False, status="integrity_error")
        assert full.head(local, remote="upstream") is None
        corrupt.unlink()  # Explicit repair of this fixture's own completion file.
        fetch_resumed = client.run("fetch-resumed", "resume", fetched)
        if server:
            audit_cas_fetch(received, fetch_resumed["wire"], first, [*first.rows(), reacquired])
        verify(local, selected, expected)
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") == selected.hex()
        if not server:
            full.point(peer, "main", selected)
        else:
            metadata.write_bytes(saved_metadata)
            # Capture a real paused public fetch, then populate native bytes
            # unpinned through bounded disk APIs. Sealed FETCH must still reject
            # damaged source storage without downloading reused record bodies.
            reuse_local, reuse_state = work / "reuse-local", work / "reuse-state"
            reuse_head = full.seed(reuse_local, "main", 101, 1024)
            with full.core_repo(reuse_local) as handle:
                remotes.add_remote(handle, b"upstream", b"s3", target)
            client.run("reuse-fetch-paused", "--piece-budget", "1", "-R", reuse_local,
                       "fetch", "upstream", "main", "--source-id", selected.hex(), "--expected", "absent",
                       "--state", reuse_state, ok=False, status="paused")
            physical = core.operation_path_identity(reuse_local, True)
            stream = work / "reuse-input.dmll"
            with full.txn(source) as tx:
                core.txn_export_file(tx, stream, work, (selected,), (), False)
            with full.core_repo(reuse_local) as handle:
                core.repo_import_file(handle, stream, work / "reuse-import")
            stream.unlink()
            assert core.operation_path_identity(reuse_local, True) == physical
            assert full.head(reuse_local) == reuse_head.hex() and full.head(reuse_local, remote="upstream") is None
            verify(reuse_local, selected, expected)
            reuse_before, local_before = full.identity(reuse_local), full.identity(local)
            source_rows = list(first.rows())  # This fixture has exactly 45 rows.
            victim_digest, victim_size = source_rows[-1]
            victim = pieces / victim_digest
            saved_piece = victim.read_bytes()
            victim.unlink()
            missing_state = work / "fetch-source-missing"
            bad = client.fetch("fetch-source-missing", missing_state, selected.hex(), local,
                               "main", selected.hex(), ok=False, status="not_found")
            assert bad["requests"]["PUT"] == 0 and not missing_state.exists() and not victim.exists()
            assert piece_reads(bad["wire"]) == Counter(source_rows[:-1])
            assert full.identity(local) == local_before and full.head(local, remote="upstream") == selected.hex()
            bad = client.run("sealed-fetch-source-missing", "resume", reuse_state, ok=False, status="integrity_error")
            assert bad["piece_body_received"] == 0 and bad["requests"]["PUT"] == 0
            assert full.identity(reuse_local) == reuse_before and full.head(reuse_local, remote="upstream") is None
            victim.write_bytes(saved_piece[:-1])
            corrupt_state = work / "fetch-source-corrupt"
            bad = client.fetch("fetch-source-corrupt", corrupt_state, selected.hex(), local,
                               "main", selected.hex(), ok=False, status="integrity_error")
            assert bad["requests"]["PUT"] == 0 and not corrupt_state.exists()
            assert piece_reads(bad["wire"]) == Counter([*source_rows[:-1], (victim_digest, victim_size - 1)])
            assert full.identity(local) == local_before and full.head(local, remote="upstream") == selected.hex()
            bad = client.run("sealed-fetch-source-corrupt", "resume", reuse_state, ok=False, status="integrity_error")
            assert bad["piece_body_received"] == 0 and bad["requests"]["PUT"] == 0
            assert full.identity(reuse_local) == reuse_before and full.head(reuse_local, remote="upstream") is None
            victim.write_bytes(saved_piece)
            repaired = client.run("sealed-fetch-source-resumed", "resume", reuse_state)
            assert repaired["piece_body_received"] == 0
            assert full.head(reuse_local) == reuse_head.hex() and full.head(reuse_local, remote="upstream") == selected.hex()
        # Two heads and three receipts share the original closure. S3's broad
        # preflight must dedup those 45 records, not HEAD them per receipt.
        for ref, expected_tip, operation in (("mirror", "absent", "mirror"), ("main", selected.hex(), "old-same")):
            saved = work / (operation + "-state")
            client.prepare(operation + "-prepare", source, selected.hex(), saved, ref, expected_tip, operation)
            extra_result = client.run(operation + "-push", "push", "--state", saved)
            assert extra_result["piece_body_sent"] == extra_result["piece_body_received"] == 0
        # Real changed snapshot: five new typed records with a small changed
        # value, then another commit; six new frames total exactly 1452 bytes.
        changed = full.seed(source, "changed", 10, 1024, selected)
        next_root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), next_root.hex(): (10, 1024)}
        next_state, next_fetch = work / "next-state", work / "next-fetch"
        client.prepare("next-prepare", source, next_root.hex(), next_state, "main", selected.hex(), "next")
        next_intent, second = manifest(next_state)
        old_hashes = {digest for digest, _ in first.rows()}
        new_rows = [(digest, length) for digest, length in second.rows() if digest not in old_hashes]
        shared_rows = [(digest, length) for digest, length in second.rows() if digest in old_hashes]
        assert Counter(shared_rows) == Counter(first.rows())
        assert second.count == 51 and len(new_rows) == 6 and sum(length for _, length in new_rows) == 1452
        if not server:
            # Meaningful reuse from the native receiver, not a warm external cache.
            shutil.rmtree(peer / ".dml-incremental-sync-v1")
        else:
            victim = pieces / next(iter(old_hashes))
            saved = victim.read_bytes()
            frozen = metadata.read_bytes()
            victim.unlink()
            missing = client.run("old-missing-no-repair", "push", "--state", next_state, ok=False, status="integrity_error")
            assert not victim.exists() and metadata.read_bytes() == frozen and missing["requests"]["PUT"] == 0
            victim.write_bytes(saved[:-1])
            damaged = client.run("old-corrupt-no-repair", "push", "--state", next_state, ok=False, status="integrity_error")
            assert victim.read_bytes() == saved[:-1] and metadata.read_bytes() == frozen and damaged["requests"]["PUT"] == 0
            victim.write_bytes(saved)
        changed_push = client.run("changed-push", "push", "--state", next_state)
        assert changed_push["piece_body_sent"] == 1452 and changed_push["piece_body_received"] == (1452 if server else 0)
        if not server:
            verify(peer, next_root, expected_next)
        # New fetch state with no earlier state/payload cache. Only native
        # receiver records can account for skipping the 45 shared old frames.
        shutil.rmtree(fetched / "data")
        changed_fetch = client.fetch("changed-fetch", next_fetch, next_root.hex(), local,
                                    "main", selected.hex())
        assert changed_fetch["piece_body_sent"] == 0
        if server:
            audit_cas_fetch(changed_fetch, [], second, new_rows)
            assert changed_fetch["piece_body_received"] == sum(length for _, length in second.rows()) + 1452
        else:
            assert changed_fetch["piece_body_received"] == 1452
        verify(local, next_root, expected_next)
        assert full.head(local) == local_head.hex()
        same = work / "same-state"
        client.prepare("same-prepare", source, next_root.hex(), same, "main", next_root.hex(), "same")
        client.use_manifest_cache = False  # Explicit default/cold control behavior.
        same_push = client.run("same-tip-cold", "push", "--state", same)
        client.use_manifest_cache = server is not None
        assert same_push["piece_body_sent"] == same_push["piece_body_received"] == 0
        if server:
            old_manifest_gets = [row for row in same_push["wire"] if row["method"] == "GET" and "/manifests/" in row["key"]]
            assert sum(row["response_body_bytes"] for row in old_manifest_gets) == first.size
            warm_state = work / "same-warm"
            client.prepare("warm-prepare", source, next_root.hex(), warm_state, "main", next_root.hex(), "same-warm")
            warm = client.run("same-tip-warm", "push", "--state", warm_state)
            assert warm["piece_body_sent"] == warm["piece_body_received"] == 0
            assert not [row for row in warm["wire"] if row["method"] == "GET" and "/manifests/" in row["key"]]
        same_fetch = client.fetch("same-fetch", work / "same-fetch", next_root.hex(), local,
                                 "main", next_root.hex())
        assert same_fetch["piece_body_sent"] == 0
        if server:
            audit_cas_fetch(same_fetch, [], second, [])
            assert same_fetch["piece_body_received"] == sum(length for _, length in second.rows())
        else:
            assert same_fetch["piece_body_received"] == 0
        # Offline inspect and guarded apply do not instantiate any endpoint.
        wire_before = len(server.wire) if server else 0
        with full.core_repo(local) as repo:
            core.repo_apply_tracking(repo, b"upstream", b"main", next_root, b"reviewed", None)
        verify(local, next_root, expected_next)
        assert full.head(local, "reviewed") == next_root.hex() and full.head(local) == local_head.hex()
        if server:
            assert len(server.wire) == wire_before
        # Lost piece ACK: durable completed frame is skipped by a NEW process.
        extra = full.seed(source, "extra", 11, 1024, next_root)
        lost_piece = work / "lost-piece"
        client.prepare("piece-prepare", source, extra.hex(), lost_piece, "piece-review", "absent", "piece")
        if drop:
            (work / "drop-piece").touch()
        if server:
            server.fault = "piece_ack"
        if backend != "filesystem":
            # CAS immutable PUT attempts participate in native session
            # uncertainty; repository-side staging is not ref publication.
            piece_failure = client.run("piece-ack-lost", "push", "--state", lost_piece, ok=False,
                                       status="outcome_unknown" if server else "transport_error")
            saved = core.operation_load(lost_piece)
            try:
                lifecycle = core.operation_inspect(saved)
            finally:
                core.operation_close(saved)
            piece_failure["publication_lifecycle"] = lifecycle
            assert not lifecycle["attempted"] and not lifecycle["acknowledged"] and not lifecycle["completed"]
            if server:
                assert not any(row["method"] == "PUT" and row["key"].endswith("/metadata.json")
                               for row in piece_failure["wire"])
            completed = full.staged(pieces)
            retried = client.run("piece-resumed", "resume", lost_piece)
            assert all(full.staged(pieces).get(key) == value for key, value in completed.items())
            if server:
                assert not [row for row in retried["wire"] if row["method"] in ("GET", "PUT")
                            and "/pieces/" in row["key"] and row["key"].split("/")[-1] in completed]
        else:
            client.run("piece-resumed", "push", "--state", lost_piece)
        lost = work / "lost-final"
        client.prepare("lost-prepare", source, next_root.hex(), lost, "lost-review", "absent", "lost")
        if drop:
            drop.touch()
        if server:
            server.fault = "lost_ack"
        client.run("lost-publication", "push", "--state", lost, ok=backend == "filesystem", status="outcome_unknown")
        client.run("lost-lookup", "lookup", lost)
        stale = work / "stale-state"
        client.prepare("stale-prepare", source, next_root.hex(), stale, "main", selected.hex(), "stale")
        frozen = metadata.read_bytes() if server else full.identity(peer)
        stale_result = client.run("stale-rejected", "push", "--state", stale, ok=False, status="invalid_state")
        assert (metadata.read_bytes() if server else full.identity(peer)) == frozen
        if server:
            assert stale_result["requests"]["PUT"] == 0
            racing = work / "racing-state"
            client.prepare("race-prepare", source, next_root.hex(), racing, "raced", "absent", "raced")
            old_metadata = json.loads(metadata.read_bytes())
            # Existing loopback writer copies review, so provide that unrelated
            # source pointer before the deliberately racing conditional write.
            old_metadata["heads"]["review"] = old_metadata["heads"]["main"]
            metadata.write_bytes(encoded_json(old_metadata))
            server.fault = "unrelated"
            race = client.run("unrelated-cas", "push", "--state", racing, ok=False, status="conflict")
            current = json.loads(metadata.read_bytes())
            assert current["receipts"] == old_metadata["receipts"] and current["heads"]["unrelated"] == old_metadata["heads"]["review"]
            assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in race["wire"]) == 1
            # Cold rejected divergence: no candidate-local old bytes. Validation
            # honestly GETs the complete old payload; this is not delta cost.
            foreign = full.seed(source, "foreign", 12, 1024)
            cold = work / "cold-state"
            client.prepare("cold-prepare", source, foreign.hex(), cold, "main", next_root.hex(), "cold")
            cold_result = client.run("cold-divergent", "push", "--state", cold, ok=False, status="invalid_state")
            assert cold_result["piece_body_received"] >= sum(length for _, length in second.rows())
        # Historical lookup works with source, captured payload and receiver
        # published history gone. S3 deletion here is only fixture-owned fault
        # injection, not a remote-GC implementation or supported lifecycle.
        if not server:
            with full.txn(peer, True) as txn:
                for ref, root in (("main", next_root), ("mirror", selected), ("piece-review", extra), ("lost-review", next_root)):
                    core.txn_ref_update(txn, ref.encode(), replacement)
                core.txn_collect_garbage(txn)
                core.txn_commit(txn)
            shutil.rmtree(peer / ".dml-incremental-sync-v1")
        else:
            shutil.rmtree(server.objects / "repository" / "pieces")
            shutil.rmtree(server.objects / "repository" / "manifests")
        shutil.rmtree(source)
        shutil.rmtree(state / "data")
        frozen = metadata.read_bytes() if server else full.identity(peer)
        lookup = client.run("historical-lookup", "lookup", state)
        retry = client.run("historical-retry", "push", "--state", state)
        assert (metadata.read_bytes() if server else full.identity(peer)) == frozen
        if server:
            assert all(row["method"] == "GET" and row["key"].endswith("metadata.json") for result in (lookup, retry) for row in result["wire"])
        (work / "summary.json").write_text(json.dumps({"backend": backend, "first_stream_bytes": first.total,
            "first_frames": first.count, "changed_stream_bytes": second.total, "changed_frames": second.count,
            "shared_frames": first.count, "new_required_frame_bytes": 1452, "observations": client.results}, indent=2))


def encoded_json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("--backend", choices=("filesystem", "ssh", "s3", "all"), default="all")
    parser.add_argument("--record-bytes", type=int, default=8 << 20)
    parser.add_argument("--s3-adapter", type=Path, help="installed dml-remote-s3 executable (default: PATH)")
    args = parser.parse_args()
    args.work.mkdir()
    for backend in (("filesystem", "ssh", "s3") if args.backend == "all" else (args.backend,)):
        exercise(args.work / backend, backend, args.record_bytes, args.s3_adapter)
    print("Installed incremental consumers passed; real AWS/IAM/TLS not exercised.")


if __name__ == "__main__":
    main()

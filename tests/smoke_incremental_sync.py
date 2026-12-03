"""Installed all-backend incremental evidence; loopback only, actual body counts."""
import argparse
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys

from daggerml import core
from daggerml._incremental_files import Manifest
import smoke_full_sync as full

MAP = full.MAP


class Counter:
    def __init__(self, stream):
        self.stream, self.count = stream, 0
    def read(self, size=-1):
        value = self.stream.read(size)
        self.count += len(value)
        return value
    def write(self, value):
        count = self.stream.write(value)
        self.count += count
        return count
    def __getattr__(self, key):
        return getattr(self.stream, key)


class CountedHandler(full.Handler):
    def end_headers(self):
        super().end_headers()
        if isinstance(self.wfile, Counter):
            self.header_bytes = self.wfile.count
    def reply(self, status, *args, **kwargs):
        if (self.command == "PUT" and "/pieces/" in self.path and status == 200
                and self.server.fault == "piece_ack"):
            self.server.fault = None
            self.close_connection = True
            self.connection.shutdown(socket.SHUT_RDWR)
            self.connection.close()
            return
        return super().reply(status, *args, **kwargs)
    def dispatch(self):
        original_in, original_out = self.rfile, self.wfile
        self.rfile, self.wfile = Counter(original_in), Counter(original_out)
        self.header_bytes = 0
        index = len(self.server.wire)
        try:
            super().dispatch()
        finally:
            self.server.wire[index].update(request_body_bytes=self.rfile.count,
                                            response_body_bytes=self.wfile.count - self.header_bytes)
            self.rfile, self.wfile = original_in, original_out
    do_GET = do_HEAD = do_PUT = dispatch


class Client:
    def __init__(self, work, env=None, config=None, server=None):
        self.work, self.env, self.config, self.server = work, {**os.environ, **(env or {})}, config, server
        self.driver = work / "consumer.py"
        shutil.copyfile(Path(__file__).with_name("incremental_consumer.py"), self.driver)
        self.results = []
        self.use_manifest_cache = server is not None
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
            wire = self.server.wire[start:]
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


def exercise(work, backend, size):
    work.mkdir()
    source, peer, local = (work / name for name in ("source", "peer", "local"))
    selected, commits = full.history(source, size)
    expected = {key: (value, size) for key, value in commits.items()}
    replacement = full.seed(peer, "private", 99, 1024)
    local_head = full.seed(local, "main", 100, 1024)
    with full.core_repo(source) as repo:
        try:
            core.repo_export_commit(repo, selected)
        except core.Error as error:
            assert error.args[0] == "invalid_bounds" if size * 9 > 64 << 20 else False
        else:
            assert size * 9 < 64 << 20

    @contextmanager
    def transport():
        if backend == "ssh":
            with full.ssh_server(work, peer, module="incremental_sync") as (config, marker):
                wrapper = work / "forced.py"
                text = wrapper.read_text()
                text = text.replace('raise SystemExit(incremental_sync.main', '''original_put=incremental_sync.LocalEndpoint.put
def put(self,kind,digest,size,stream):
 result=original_put(self,kind,digest,size,stream)
 marker=Path(sys.argv[2]).with_name("drop-piece")
 if kind=="pieces" and marker.exists():
  marker.unlink();os._exit(0)
 return result
incremental_sync.LocalEndpoint.put=put
raise SystemExit(incremental_sync.main''')
                wrapper.write_text(text)
                yield Client(work, config=config), ("--backend", "ssh", "--host", "dml-full-loopback"), marker, None
        elif backend == "s3":
            original = full.Handler
            full.Handler = CountedHandler
            try:
                with full.s3_server(work) as server:
                    yield Client(work, {"DML_INCREMENTAL_SDK_URL": f"http://127.0.0.1:{server.server_port}"}, server=server), (
                        "--backend", "s3", "--bucket", "dml-full-fixture", "--prefix", "repository", "--region", "us-east-1"), None, server
            finally:
                full.Handler = original
        else:
            yield Client(work), ("--backend", "filesystem", "--repository", peer), None, None

    with transport() as (client, target, drop, server):
        state, fetched = work / "push-state", work / "fetch-state"
        client.run("prepare", "prepare", source, selected.hex(), state, "main", "absent", "initial", *target)
        intent, first = manifest(state)
        assert first.count == 45 and (first.total > 64 << 20 if size * 9 > 64 << 20 else first.total > size * 9)
        before = full.identity(peer)
        if backend == "filesystem":
            client.env["DML_INCREMENTAL_HIDE_CAPABILITY"] = "1"
            client.run("capability-refused", "push", state, ok=False, status="unsupported_profile")
            client.env.pop("DML_INCREMENTAL_HIDE_CAPABILITY")
            assert not (peer / ".dml-incremental-sync-v1").exists()
        elif backend == "ssh":
            (work / "unsupported-profile").touch()
            client.run("capability-refused", "push", state, ok=False, status="unsupported_profile")
            (work / "unsupported-profile").unlink()
            assert not (peer / ".dml-incremental-sync-v1").exists()
        else:
            metadata = server.objects / "repository" / "metadata.json"
            metadata.parent.mkdir()
            metadata.write_bytes(b'{"profile":"dml-full-sync-v1","progress_scope":"stream-sha256","version":1,"heads":{},"receipts":{}}')
            refused = client.run("m1-layout-refused", "push", state, ok=False, status="unsupported_profile")
            assert refused["requests"]["PUT"] == 0
            metadata.unlink()
        paused = client.run("push-paused", "--piece-budget", "3", "push", state, ok=False, status="paused")
        assert full.identity(peer) == before and full.head(peer) is None
        source.rename(work / "retired-source")
        source = work / "retired-source"
        resumed = client.run("push-resumed", "resume", state)
        assert paused["piece_body_sent"] + resumed["piece_body_sent"] == first.total - 32
        assert paused["piece_body_received"] + resumed["piece_body_received"] == (first.total - 32 if server else 0)
        if not server:
            verify(peer, selected, expected)
        pieces = server.objects / "repository" / "pieces" if server else peer / ".dml-incremental-sync-v1" / "pieces"
        original_pieces = full.staged(pieces)
        received = client.run("fetch-paused", "--piece-budget", "3", "fetch", fetched, selected.hex(), local,
                              "upstream", "main", "absent", *target, ok=False, status="paused")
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
        corrupt.write_bytes(corrupt.read_bytes()[:-1])
        client.run("fetch-corrupt", "resume", fetched, ok=False, status="integrity_error")
        assert full.head(local, remote="upstream") is None
        corrupt.unlink()  # Explicit repair of this fixture's own completion file.
        client.run("fetch-resumed", "resume", fetched)
        verify(local, selected, expected)
        assert full.head(local) == local_head.hex() and full.head(local, remote="upstream") == selected.hex()
        if not server:
            full.point(peer, "main", selected)
        else:
            metadata.write_bytes(saved_metadata)
            # Exact local native bytes must not mask damaged selected source
            # storage. Fresh fetch states contain no earlier completion bits.
            victim = pieces / next(iter(original_pieces))
            saved_piece = victim.read_bytes()
            victim.unlink()
            bad = client.run("fetch-source-missing", "fetch", work / "fetch-source-missing", selected.hex(), local,
                             "upstream", "main", selected.hex(), *target, ok=False, status="integrity_error")
            assert bad["piece_body_received"] == 0 and not victim.exists()
            assert full.head(local, remote="upstream") == selected.hex()
            victim.write_bytes(saved_piece[:-1])
            bad = client.run("fetch-source-corrupt", "fetch", work / "fetch-source-corrupt", selected.hex(), local,
                             "upstream", "main", selected.hex(), *target, ok=False, status="integrity_error")
            assert bad["piece_body_received"] == 0 and full.head(local, remote="upstream") == selected.hex()
            victim.write_bytes(saved_piece)
        # Two heads and three receipts share the original closure. S3's broad
        # preflight must dedup those 45 records, not HEAD them per receipt.
        for ref, expected_tip, operation in (("mirror", "absent", "mirror"), ("main", selected.hex(), "old-same")):
            saved = work / (operation + "-state")
            client.run(operation + "-prepare", "prepare", source, selected.hex(), saved, ref, expected_tip, operation, *target)
            extra_result = client.run(operation + "-push", "push", saved)
            assert extra_result["piece_body_sent"] == extra_result["piece_body_received"] == 0
        # Real changed snapshot: five new typed records with a small changed
        # value, then another commit; >99.99% of old payload remains shared.
        changed = full.seed(source, "changed", 10, 1024, selected)
        next_root = full.extend_same_tree(source, changed)
        expected_next = {**expected, changed.hex(): (10, 1024), next_root.hex(): (10, 1024)}
        next_state, next_fetch = work / "next-state", work / "next-fetch"
        client.run("next-prepare", "prepare", source, next_root.hex(), next_state, "main", selected.hex(), "next", *target)
        next_intent, second = manifest(next_state)
        old_hashes = {digest for digest, _ in first.rows()}
        new_rows = [(digest, length) for digest, length in second.rows() if digest not in old_hashes]
        assert second.count == 51 and len(new_rows) == 6 and sum(length for _, length in new_rows) == 1452
        if not server:
            # Meaningful reuse from the native receiver, not a warm external cache.
            shutil.rmtree(peer / ".dml-incremental-sync-v1")
        else:
            victim = pieces / next(iter(old_hashes))
            saved = victim.read_bytes()
            frozen = metadata.read_bytes()
            victim.unlink()
            missing = client.run("old-missing-no-repair", "push", next_state, ok=False, status="integrity_error")
            assert not victim.exists() and metadata.read_bytes() == frozen and missing["requests"]["PUT"] == 0
            victim.write_bytes(saved[:-1])
            damaged = client.run("old-corrupt-no-repair", "push", next_state, ok=False, status="integrity_error")
            assert victim.read_bytes() == saved[:-1] and metadata.read_bytes() == frozen and damaged["requests"]["PUT"] == 0
            victim.write_bytes(saved)
        changed_push = client.run("changed-push", "push", next_state)
        assert changed_push["piece_body_sent"] == 1452 and changed_push["piece_body_received"] == (1452 if server else 0)
        if not server:
            verify(peer, next_root, expected_next)
        # New fetch state with no earlier state/payload cache. Only native
        # receiver records can account for skipping the 45 shared old frames.
        shutil.rmtree(fetched / "data")
        changed_fetch = client.run("changed-fetch", "fetch", next_fetch, next_root.hex(), local,
                                  "upstream", "main", selected.hex(), *target)
        assert changed_fetch["piece_body_received"] == 1452 and changed_fetch["piece_body_sent"] == 0
        verify(local, next_root, expected_next)
        assert full.head(local) == local_head.hex()
        same = work / "same-state"
        client.run("same-prepare", "prepare", source, next_root.hex(), same, "main", next_root.hex(), "same", *target)
        client.use_manifest_cache = False  # Explicit default/cold control behavior.
        same_push = client.run("same-tip-cold", "push", same)
        client.use_manifest_cache = server is not None
        assert same_push["piece_body_sent"] == same_push["piece_body_received"] == 0
        if server:
            old_manifest_gets = [row for row in same_push["wire"] if row["method"] == "GET" and "/manifests/" in row["key"]]
            assert sum(row["response_body_bytes"] for row in old_manifest_gets) == first.size
            warm_state = work / "same-warm"
            client.run("warm-prepare", "prepare", source, next_root.hex(), warm_state, "main", next_root.hex(), "same-warm", *target)
            warm = client.run("same-tip-warm", "push", warm_state)
            assert warm["piece_body_sent"] == warm["piece_body_received"] == 0
            assert not [row for row in warm["wire"] if row["method"] == "GET" and "/manifests/" in row["key"]]
        same_fetch = client.run("same-fetch", "fetch", work / "same-fetch", next_root.hex(), local,
                               "upstream", "main", next_root.hex(), *target)
        assert same_fetch["piece_body_sent"] == same_fetch["piece_body_received"] == 0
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
        client.run("piece-prepare", "prepare", source, extra.hex(), lost_piece, "piece-review", "absent", "piece", *target)
        if drop:
            (work / "drop-piece").touch()
        if server:
            server.fault = "piece_ack"
        if backend != "filesystem":
            client.run("piece-ack-lost", "push", lost_piece, ok=False, status="transport_error")
            completed = full.staged(pieces)
            retried = client.run("piece-resumed", "resume", lost_piece)
            assert all(full.staged(pieces).get(key) == value for key, value in completed.items())
            if server:
                assert not [row for row in retried["wire"] if row["method"] in ("GET", "PUT")
                            and "/pieces/" in row["key"] and row["key"].split("/")[-1] in completed]
        else:
            client.run("piece-resumed", "push", lost_piece)
        lost = work / "lost-final"
        client.run("lost-prepare", "prepare", source, next_root.hex(), lost, "lost-review", "absent", "lost", *target)
        if drop:
            drop.touch()
        if server:
            server.fault = "lost_ack"
        client.run("lost-publication", "push", lost, ok=backend == "filesystem", status="outcome_unknown")
        client.run("lost-lookup", "lookup", lost)
        stale = work / "stale-state"
        client.run("stale-prepare", "prepare", source, next_root.hex(), stale, "main", selected.hex(), "stale", *target)
        frozen = metadata.read_bytes() if server else full.identity(peer)
        stale_result = client.run("stale-rejected", "push", stale, ok=False, status="invalid_state")
        assert (metadata.read_bytes() if server else full.identity(peer)) == frozen
        if server:
            assert stale_result["requests"]["PUT"] == 0
            racing = work / "racing-state"
            client.run("race-prepare", "prepare", source, next_root.hex(), racing, "raced", "absent", "raced", *target)
            old_metadata = json.loads(metadata.read_bytes())
            # Existing loopback writer copies review, so provide that unrelated
            # source pointer before the deliberately racing conditional write.
            old_metadata["heads"]["review"] = old_metadata["heads"]["main"]
            metadata.write_bytes(encoded_json(old_metadata))
            server.fault = "unrelated"
            race = client.run("unrelated-cas", "push", racing, ok=False, status="conflict")
            current = json.loads(metadata.read_bytes())
            assert current["receipts"] == old_metadata["receipts"] and current["heads"]["unrelated"] == old_metadata["heads"]["review"]
            assert sum(row["method"] == "PUT" and row["key"].endswith("metadata.json") for row in race["wire"]) == 1
            # Cold rejected divergence: no candidate-local old bytes. Validation
            # honestly GETs the complete old payload; this is not delta cost.
            foreign = full.seed(source, "foreign", 12, 1024)
            cold = work / "cold-state"
            client.run("cold-prepare", "prepare", source, foreign.hex(), cold, "main", next_root.hex(), "cold", *target)
            cold_result = client.run("cold-divergent", "push", cold, ok=False, status="invalid_state")
            assert cold_result["piece_body_received"] >= second.total - 32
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
        retry = client.run("historical-retry", "push", state)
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
    args = parser.parse_args()
    args.work.mkdir()
    for backend in (("filesystem", "ssh", "s3") if args.backend == "all" else (args.backend,)):
        exercise(args.work / backend, backend, args.record_bytes)
    print("Installed incremental consumers passed; real AWS/IAM/TLS not exercised.")


if __name__ == "__main__":
    main()

"""Observe real executable-adapter sessions/workflows; Quint owns verdicts.

The repository fixture is an opaque transport fixture, not a native remote.
The CAS fixture runs the real client's checksum/closure/publication policy.
"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
from io import BytesIO
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from daggerml import core, remotes, _incremental_sync as app, remote_adapter as transport
from daggerml._incremental_files import capture
from daggerml._sync_files import Files, SyncError, file_hash, repository
from sync_test_helpers import seed
from native_stream_helpers import import_expected
from run_histories import (add_quint_arguments, check_verdicts, evaluate, quint_command,
                           read_histories)


def fixture_encoded(value):
    """Independent fixture codec, including deliberately over-limit peer state."""
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def invoke(call):
    try:
        return "ok", call()
    except (core.Error, SyncError) as error:
        return (error.status if isinstance(error, SyncError) else error.args[0]), None


def trace(directory):
    file = directory / "trace.jsonl"
    return [json.loads(line) for line in file.read_bytes().splitlines()] if file.exists() else []


def process_alive(pid):
    if os.name != "nt":
        try:
            os.kill(pid, 0)
            return True
        except ProcessLookupError:
            return False
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    handle = kernel.OpenProcess(0x1000, False, pid)
    if not handle:
        return False
    try:
        code = wintypes.DWORD()
        return bool(kernel.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259
    finally:
        kernel.CloseHandle(handle)


def snapshot(directory):
    objects = directory / "objects"
    return {str(file.relative_to(objects)): sha256(file.read_bytes()).hexdigest()
            for file in objects.rglob("*") if file.is_file()} if objects.exists() else {}


from operation_fixtures import scalar, selection, alter_scalar


def observe(backend, mode, directory):
    source, local, remote = (directory / name for name in ("source", "local", "remote"))
    ids, base = seed(source)
    aliases = {value.hex(): name for name, value in ids.items()}
    target = {"backend": backend, "directory": str(remote)}
    args = SimpleNamespace(map_size=app.MAP_SIZE, piece_budget=None, runtime_options={}, timeout=10,
                           pack_cache=None)
    with repository(local, app.MAP_SIZE, create=True) as repo:
        import_expected(repo, base, b"private", None)
        if backend == "testcas": remotes.add_remote(repo, b"upstream", backend.encode(), {"directory": str(remote)})

    def state(name, selected, expected, operation):
        path = directory / name; path.mkdir()
        if backend == "testcas":
            with repository(source, app.MAP_SIZE) as repo:
                tx = core.txn_begin(repo, core.TXN_READ)
                try: core.cas_source_validate(tx, (ids[selected],))
                finally: core.txn_abort(tx)
            picked = {"root": ids[selected].hex(), "stream_sha256": None, "manifest_sha256": None}
        else:
            picked = selection(capture(source, ids[selected], Files(path / "data"), app.MAP_SIZE))
        intent = scalar("push", target, "head", "review", ids[expected].hex() if expected else None,
                        picked, operation_id=operation, repository=source if backend == "testcas" else None, label=None)
        app.save_state(path, intent)
        return path, picked, intent

    def fetch_intent(picked):
        value = scalar("fetch", target, "head", "review", None, picked, repository=local)
        if backend == "testcas": value["local"]["definition"] = {"backend": backend, "target": {"directory": str(remote)}}
        return value

    def endpoint(options=None):
        timeout = 60 if mode.startswith("list-heads") else 10
        return transport.open_adapter(backend, {"directory": str(remote)}, options or {}, timeout, app.MAP_SIZE)

    initial, _, _ = state("initial", "base", None, "initial")
    setup, _ = invoke(lambda: app.resume(initial, args))
    changed, manifest, intent = state("changed", "merge", "base", "changed")
    if backend == "testcas" and mode in ("short-batch", "lying-head"):
        args.piece_budget = 0
        planned, _ = invoke(lambda: app.resume(changed, args))
        args.piece_budget = None
        if planned != "paused": setup = planned
        if mode == "lying-head":
            pack, = json.loads((changed / "data/plan.json").read_bytes())["packs"]
            shutil.copyfile(changed / "data/packs" / pack["sha256"], remote / "objects/packs" / pack["sha256"])
    paused = "unobserved"
    status, result, recovery, collision = "unobserved", None, "unobserved", "unobserved"
    tracking, head, listed, ordered = "not_found", "unobserved", [], True
    listed_count, listed_bytes, listed_exact = 0, 0, True
    expected_heads = {}
    if mode in ("list-heads-large", "list-heads-invalid-bounds", "list-heads-over-limit"):
        saved = json.loads((remote / "state.json").read_bytes())
        pointer = saved["heads"]["review"]
        count = 8192 if mode == "list-heads-large" else 65536
        # Insert in reverse order so exact sorted output is independently tested.
        saved["heads"].update({f"head-{index:05}" + "x" * 118: pointer for index in reversed(range(count))})
        (remote / "state.json").write_bytes(fixture_encoded(saved))
        expected_heads = dict(sorted((name, value["root"]) for name, value in saved["heads"].items()))
    before_native = file_hash(local / "data.mdb", 1 << 40)[0]
    before = snapshot(remote)
    start = len(trace(remote))
    options = {"session_secret": "temporary-secret"}
    sessions = []
    spawn_calls = []
    original_popen = subprocess.Popen
    def spawn(*positional, **kwargs):
        spawn_calls.append((positional, kwargs))
        process = original_popen(*positional, **kwargs)
        sessions.append(process)
        return process

    fault = mode.removeprefix("fetch-") if mode.startswith("fetch-") else mode
    if mode not in ("workflow", "scalar-only", "list-heads", "list-heads-large", "list-heads-invalid-bounds", "list-heads-unsupported", "batch-bound", "batch-order", "receipt", "missing-executable", "invalid-backend", "invalid-options"):
        options["fault"] = fault
    if mode == "scalar-only":
        options["batch"] = False
    if mode == "list-heads-unsupported":
        options["list_heads"] = False
    if mode == "timeout":
        args.timeout = 0.25
    args.runtime_options = options
    with patch.object(transport.subprocess, "Popen", spawn):
        if mode in ("workflow", "receipt"):
            args.piece_budget = 0 if backend == "testcas" else 1
            paused, _ = invoke(lambda: app.resume(changed, args))
            args.piece_budget = None
            args.runtime_options = {**options, "session_secret": "different-secret"}
            status, result = invoke(lambda: app.resume(changed, args))
            later, later_manifest, _ = state("later", "next", "merge", "later")
            later_status, _ = invoke(lambda: app.resume(later, args))
            if later_status != "ok":
                setup = later_status
            # Exact historical lookup is payload-free after the head advances.
            lookup_start = len(trace(remote))
            recovery, _ = invoke(lambda: app.resume(changed, args, lookup=True))
            lookup_trace = trace(remote)[lookup_start:]
            wrong = directory / "collision"
            wrong.mkdir()
            app.save_state(wrong, alter_scalar(intent, **({"root": ids["base"].hex()} if backend == "testcas" else {"stream_sha256": "0" * 64})))
            collision, _ = invoke(lambda: app.resume(wrong, args, lookup=True))
            fetch_state = directory / "fetch"
            fetch_state.mkdir()
            app.save_state(fetch_state, fetch_intent(later_manifest))
            fetch_status, _ = invoke(lambda: app.resume(fetch_state, args))
            if fetch_status != "ok":
                setup = fetch_status
        elif mode.startswith("fetch-"):
            # Publish cleanly first, then request corrupt/truncated remote bodies
            # into a fresh external cache. No failed fetch may mutate LMDB.
            args.runtime_options = {}
            published, _ = invoke(lambda: app.resume(changed, args))
            if published != "ok":
                setup = published
            before = snapshot(remote)
            start = len(trace(remote))
            args.runtime_options = options
            fetched = directory / "bad-fetch"
            fetched.mkdir()
            app.save_state(fetched, fetch_intent(manifest))
            status, result = invoke(lambda: app.resume(fetched, args))
            lookup_trace = []
        elif mode.startswith("list-heads"):
            def listing():
                nonlocal listed, listed_count, listed_bytes, listed_exact
                with endpoint(options) as remote_endpoint:
                    result = remote_endpoint.list_heads()
                    if mode == "list-heads-large":
                        listed_count = len(result)
                        listed_bytes = len(fixture_encoded({"ok": result}))
                        listed_exact = (result == expected_heads and list(result) == list(expected_heads))
                    else:
                        listed = [f"{name}:{aliases.get(value, value)}" for name, value in result.items()]
            status, _ = invoke(listing)
            lookup_trace = []
        elif mode == "batch-order":
            def ordered_batch():
                nonlocal ordered
                existing = next((remote / "objects" / ("packs" if backend == "testcas" else "pieces")).iterdir())
                known = (existing.name, existing.stat().st_size)
                expected = [index in (1, 129, 255) for index in range(256)]
                items = [known if present else ("0" * 64, 1) for present in expected]
                with endpoint() as remote_endpoint:
                    ordered = (list(remote_endpoint.available(tuple({"sha256": digest, "size": size} for digest, size in items)))
                               if backend == "testcas" else remote_endpoint.has_batch("pieces", items)) == expected
            status, _ = invoke(ordered_batch)
            lookup_trace = []
        elif mode == "batch-bound":
            def oversized():
                with endpoint() as remote_endpoint:
                    if backend == "testcas": remote_endpoint.available(({"sha256": "0"*64, "size": 1},)*257)
                    else: remote_endpoint.has_batch("pieces", [("0" * 64, 1)] * 257)
            status, _ = invoke(oversized)
            lookup_trace = []
        elif mode == "timer-failure":
            with patch.object(transport.Timer, "start", side_effect=RuntimeError("test-only exhausted threads")):
                status, _ = invoke(lambda: app.resume(changed, args))
            lookup_trace = []
        elif mode == "missing-executable":
            status, _ = invoke(lambda: transport.AdapterSession("unavailableadapter", {}, timeout=10))
            lookup_trace = []
        elif mode == "invalid-options":
            status, _ = invoke(lambda: transport.AdapterSession(backend, {"directory": str(remote)}, [], timeout=10))
            lookup_trace = []
        elif mode == "invalid-backend":
            status, _ = invoke(lambda: transport.AdapterSession("../../bad", {}, timeout=10))
            lookup_trace = []
        else:
            status, result = invoke(lambda: app.resume(changed, args))
            args.runtime_options = {}
            if mode in ("crash-before-publish", "crash-after-publish", "bad-publish-reply", "close-noise", "close-nonzero",
                        "close-error", "publish-transport-error", "publish-protocol-error", "publish-rejected-close-nonzero",
                        "conflict-close-nonzero"):
                lookup_start = len(trace(remote))
                recovery, _ = invoke(lambda: app.resume(changed, args, lookup=True))
                lookup_trace = trace(remote)[lookup_start:]
            else:
                lookup_trace = []
        # Fresh process observation is separate from the measured attempt.
        measured = trace(remote)[start:]
        def read_head():
            with endpoint() as remote_endpoint:
                return remote_endpoint.tip("review")
        _, actual_head = invoke(read_head)
        head = aliases.get(actual_head, actual_head or "unobserved")

    with repository(local, app.MAP_SIZE) as repo:
        txn = core.txn_begin(repo, core.TXN_READ)
        try:
            try:
                tracking = aliases.get(core.txn_tracking_ref_get(txn, b"upstream", b"review").hex(), "unknown")
            except core.Error as error:
                tracking = error.args[0]
            private = aliases.get(core.txn_ref_get(txn, b"private").hex(), "unknown")
            report = core.txn_check_integrity(txn)
            integrity = sum(report[key] for key in ("broken_refs", "invalid_entries", "invalid_objects",
                                                     "broken_reachable_edges")) == 0
        finally:
            core.txn_abort(txn)
    after_native = file_hash(local / "data.mdb", 1 << 40)[0]
    durable = b"".join(file.read_bytes() for saved in (changed, directory / "fetch") if saved.exists()
                       for file in saved.glob("*.json"))
    batch_ops = [row for row in measured if row["op"] in ("has_batch", "head_batch")]
    payload_lookup = sum(row["op"] in ("put", "put_immutable", "get", "head", "head_batch", "has", "has_batch")
                         for row in lookup_trace)
    return {"backend": backend, "mode": mode, "setup": setup, "status": status,
            "root": aliases.get(result, result or ""), "paused": paused, "head": head,
            "tracking": tracking, "private": private,
            "nativeUnchanged": before_native == after_native, "remoteUnchanged": before == snapshot(remote),
            "recovery": recovery, "collision": collision, "lookupPayload": payload_lookup,
            "batches": len(batch_ops), "scalars": sum(row["op"] in ("has", "head") for row in measured),
            # Include every measured phase: preflight, staging, publication and
            # fetch. Scalar manifest probes do not mask scalar piece regressions.
            "scalarPieceProbes": sum(row["op"] == "has" and row.get("kind") == "pieces"
                                     or row["op"] == "head" and row.get("key", "").startswith("pieces/")
                                     for row in measured),
            "puts": sum(row["op"] in ("put", "put_immutable") for row in measured),
            "publications": sum(row["op"] in ("publish", "cas_metadata") for row in measured),
            "batchBound": all(0 < len(row.get("items", row.get("keys", []))) <= 256 for row in batch_ops),
            "ordered": ordered,
            "largeBatch": any(len(json.dumps({key: value for key, value in row.items() if key != "pid"},
                                               separators=(",", ":"), sort_keys=True)) > 4096 for row in batch_ops),
            "safeArgv": all(len(positional) == 1 and isinstance(positional[0], list) and len(positional[0]) == 1
                            and not kwargs.get("shell", False) and kwargs.get("stdin") == subprocess.PIPE
                            and kwargs.get("stdout") == subprocess.PIPE for positional, kwargs in spawn_calls),
            "childrenReaped": all(process.poll() is not None for process in sessions)
                              and not any(process_alive(row["pid"]) for row in trace(remote)),
            "runtimeNotSaved": b"runtime_options" not in durable and b'"fault"' not in durable
                               and b"temporary-secret" not in durable and b"different-secret" not in durable,
            "listed": listed, "listedCount": listed_count, "listedBytes": listed_bytes,
            "sourceHeadsBytes": len(fixture_encoded({"ok": expected_heads})) if expected_heads else 0,
            "listedExact": listed_exact, "integrity": integrity}


@contextmanager
def executables(directory, repo_exe, cas_exe):
    directory.mkdir()
    suffix = ".exe" if os.name == "nt" else ""
    for backend, executable in (("testrepo", repo_exe), ("testcas", cas_exe)):
        path = directory / ("dml-remote-" + backend + suffix)
        shutil.copy2(executable, path)
        path.chmod(0o755)
    env = {"PATH": str(directory) + os.pathsep + os.environ.get("PATH", ""),
           "DML_TEST_ADAPTER_PYTHON": sys.executable,
           "DML_TEST_ADAPTER_FIXTURE": str(Path(__file__).with_name("remote_adapter_fixture.py").resolve())}
    with patch.dict(os.environ, env):
        yield


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("histories", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testrepo-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-adapter-conformance-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        histories = read_histories(quint_command(args), args.histories.resolve(), directory / "histories.json", ["init"])
        observations = []
        with executables(directory / "bin", args.testrepo_exe, args.testcas_exe):
            for index, history in enumerate(histories):
                attempts = []
                for step, request in enumerate(history):
                    if request["op"] != "adapter_case" or len(request["args"]) != 2:
                        raise ValueError("unexpected conformance history request")
                    case_dir = directory / f"case-{index}-{step}"
                    case_dir.mkdir()
                    attempts.append(observe(*request["args"], case_dir))
                observations.append({"attempts": attempts})
        state = evaluate(quint_command(args), args.rules.resolve(), directory, observations)
        check_verdicts(histories, observations, state)
        print(f"remote adapter conformance: {sum(len(row['attempts']) for row in observations)} attempts passed")


if __name__ == "__main__":
    main()

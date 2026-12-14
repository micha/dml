"""Live public M6 workflow observations; Quint, not this runner, owns verdicts.

Races use a separate process and a test-only Python line tracer at the explicit
post-clean-ACK/pre-local-writer or pre-import boundary. No client method is
patched; the existing deterministic SSH fixture has its server-side lost-reply
fault seam. All publications/imports/sessions/native writers are real.
"""
import argparse
from contextlib import contextmanager
from concurrent.futures import ThreadPoolExecutor
import inspect
import json
import os
from pathlib import Path
import shutil
import subprocess
import struct
import sys
from tempfile import TemporaryDirectory
import time

import daggerml as dml
from daggerml import core
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command
from run_adapter_tags import executable
from sync_test_helpers import seed, repo
from native_stream_helpers import import_expected
from process_watchdog import supervised_run

MODES = ("head", "tag", "same-tag", "paused", "resume", "lost", "close", "tracking-race", "definition-race",
         "fetch", "fetch-tracking-race", "fetch-definition-race", "bulk", "delete", "stale-delete")


def wait(path):
    deadline = time.monotonic() + 10
    while not path.exists():
        if time.monotonic() >= deadline:
            raise TimeoutError(f"test-only ordering barrier: {path}")
        time.sleep(.005)


def state(repo):
    with repo._transaction() as tx:
        norm = lambda rows: [name.decode() + "=" + identifier.hex() for name, identifier in rows]
        tracked = lambda rows: [remote.decode() + "/" + name.decode() + "=" + identifier.hex()
                               for remote, name, identifier in rows]
        report = core.txn_check_integrity(tx)
        return {"heads": norm(core.txn_ref_list(tx)), "tags": norm(core.txn_tag_list(tx)),
                "trackingHeads": tracked(core.txn_tracking_ref_list(tx)),
                "trackingTags": tracked(core.txn_tracking_tag_list(tx)),
                "objects": sum(core.txn_stats(tx)[key] for key in ("datums", "nodes", "dags", "trees", "commits")),
                "damage": sum(report[key] for key in ("broken_refs", "invalid_entries", "invalid_objects",
                    "broken_reachable_edges", "broken_unreachable_edges", "broken_unreachable_objects"))}


def worker(config):
    mode = config["mode"]
    with dml.open(config["local"]) as local:
        remote = local.remotes["origin"].with_options(**config["options"])
        operation = None
        if "race" in mode:
            import daggerml._sync_driver as driver
            selected = driver
            packed_fetch = mode.startswith("fetch") and config["backend"] == "testcas"
            needle = "importer(repo, stream," if mode.startswith("fetch") and not packed_fetch else "tx = core.txn_begin(repo, core.TXN_WRITE)"
            lines, start = inspect.getsourcelines(selected)
            matches = [index + max(start, 1) for index, line in enumerate(lines) if line.strip().startswith(needle)]
            # Pause before acquiring the receiving writer, not inside it: the
            # rival must commit before the single guard-before-import writer.
            line_number = matches[-1] if packed_fetch else matches[0]
            assert Path(selected.__file__).read_text().splitlines()[line_number - 1].strip().startswith(needle)
            fired = False
            def trace(frame, event, arg):
                nonlocal fired
                if not fired and event == "line" and frame.f_code.co_filename == selected.__file__ and frame.f_lineno == line_number:
                    fired = True
                    Path(config["barrier"]).touch()
                    wait(Path(config["release"]))
                return trace
            sys.settrace(trace)
        result = None
        try:
            if mode.startswith("fetch"):
                result = remote.refs.heads["same"].fetch(state=config["state"], operation_id="fetch-operation")
                operation = dml.SyncOperation.load(config["state"], repository=local)
            elif mode == "bulk":
                result = remote.fetch()
            elif mode in ("delete", "stale-delete"):
                del remote.refs.heads["same"]
            elif mode == "resume":
                operation = dml.SyncOperation.load(config["state"], repository=local, **config["options"])
                result = operation.resume()
            else:
                source = local.refs.tags["same"] if mode in ("tag", "same-tag") else local.refs.heads["same"]
                preparing = remote.with_options(runtime_options=None) if mode == "close" else remote
                operation = preparing.prepare(source, state=config["state"], operation_id="operation")
                result = operation.resume(piece_budget=0 if mode == "paused" else None, **config["options"])
            status = "ok"
        except dml.DmlError as error:
            status = error.status
            operation = getattr(error, "operation", operation)
        finally:
            sys.settrace(None)
        bulk = []
        if type(result) is dict:
            bulk = [kind + "/" + name + "=" + values[name].id.hex()
                    for kind, values in result.items() for name in sorted(values)]
        report = {"status": status, "ack": bool(operation and operation.remote_acknowledged),
                  "state": Path(config["state"]).exists(), "operationId": operation.operation_id if operation else "",
                  "bulk": bulk, "local": state(local),
                  "resultId": result.id.hex() if isinstance(result, dml.Commit) else "",
                  "resultTag": result.tag_name or "" if isinstance(result, dml.Commit) else ""}
        print(json.dumps(report, sort_keys=True))


def stream_rows(data):
    _, _, root_count, _, count = struct.unpack_from("<4sIIIQ", data)
    offset, rows = 24 + 16 * root_count, []
    names = {2: "datums", 3: "nodes", 4: "dags", 5: "trees", 6: "commits"}
    for _ in range(count):
        kind, reserved, length, identifier = struct.unpack_from("<HHI16s", data, offset)
        assert reserved == 0
        offset += 24
        key = f"objects/{names[kind]}/{identifier.hex()}".encode().hex()
        rows.append([key, data[offset:offset + length].hex()])
        offset += length
    assert offset == len(data)
    return rows


def definition_bytes(descriptor):
    backend = descriptor.backend.encode("ascii")
    target = json.dumps(descriptor.target, sort_keys=True, separators=(",", ":")).encode("ascii")
    return (b"DMLR" + bytes((1, len(backend))) + len(target).to_bytes(2, "little") + backend + target).hex()


def raw(scanner, path):
    child = subprocess.run([scanner, path], check=True, capture_output=True, text=True)
    return [line.split() for line in child.stdout.splitlines()]


@contextmanager
def environment(changes):
    previous = dict(os.environ)
    os.environ.update(changes)
    try:
        yield
    finally:
        os.environ.clear()
        os.environ.update(previous)


def observe(work, args, backend, mode):
    source, remote_path = work / "source", work / "remote"
    ids, base = seed(source)
    with repo(remote_path, True):
        pass
    target = (dml.FilesystemRemote(str(remote_path)) if backend == "filesystem" else
              dml.SshRemote(host="m6-fixture") if backend == "ssh" else
              dml.PluginRemote(backend, {"directory": str(remote_path)}))
    options = {"timeout": 10}
    with dml.open(source) as local:
        local.refs.heads["same"] = dml.Commit(local, ids["merge"])
        local.refs.tags["same"] = dml.Commit(local, ids["side"])
        local.remotes["origin"] = target
    changes = {}
    if backend == "ssh":
        binaries = work / "bin"; binaries.mkdir()
        shutil.copy2(args.ssh_exe, binaries / ("ssh.exe" if os.name == "nt" else "ssh"))
        changes.update(PATH=str(binaries) + os.pathsep + os.environ["PATH"], DML_TEST_PYTHON=sys.executable,
            DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("tag_ssh_fixture.py")),
            DML_TEST_CLI_SSH_REPO=str(remote_path), DML_TEST_CLI_SSH_LOG=str(work / "ssh.jsonl"),
            DML_TAG_MAP_SIZE=str(64 << 20))
    fixture_objects = [row for row in raw(args.scanner, source) if bytes.fromhex(row[0]).startswith(b"objects/")]
    golden = [row for row in fixture_objects if not bytes.fromhex(row[0]).endswith(ids["next"].hex().encode())]
    state_path = work / "operation"
    # Establish remote content through the public API, then use a separate local
    # receiving repository so fetch's whole-object inventory is independently visible.
    with environment(changes):
        if mode in ("same-tag", "fetch", "fetch-tracking-race", "fetch-definition-race", "bulk", "delete", "stale-delete"):
            with dml.open(source) as local:
                origin = local.remotes["origin"].with_options(**options)
                origin.push(local.refs.heads["same"])
                origin.push(local.refs.tags["same"])
        if mode.startswith("fetch") or mode == "bulk":
            source = work / "receiver"
            with repo(source, True) as handle:
                import_expected(handle, base, b"main", None)
            with dml.open(source) as local:
                local.remotes["origin"] = target
        if mode == "resume":
            with dml.open(source) as local:
                op = local.remotes["origin"].with_options(**options).prepare(local.refs.heads["same"], state=state_path,
                                                                 operation_id="operation")
                try:
                    op.resume(piece_budget=0)
                except dml.PausedError:
                    pass
        if mode == "stale-delete":
            with dml.open(source) as local:
                with local._transaction(write=True) as tx:
                    core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", ids["base"], ids["merge"])
        if mode in ("lost", "close"):
            if backend == "ssh":
                changes["DML_TAG_SSH_FAULT"] = "lost-reply" if mode == "lost" else "close-nonzero"
            elif backend != "filesystem":
                options["runtime_options"] = {"fault": "crash-after-publish" if mode == "lost" else "close-nonzero"}
        before = raw(args.scanner, source)
        config = {"mode": mode, "backend": backend, "local": str(source), "state": str(state_path), "options": options,
                  "barrier": str(work / "barrier"), "release": str(work / "release")}
        command = [sys.executable, "-B", str(Path(__file__).resolve()), "--worker", json.dumps(config)]
        env = {**os.environ, **changes}
        with ThreadPoolExecutor(max_workers=1) as executor:
            future = executor.submit(supervised_run, command, timeout=30, progress_limit=0,
                                     launcher=args.process_launcher, env=env)
            try:
                if "race" in mode:
                    wait(work / "barrier")
                    with dml.open(source) as local:
                        if "definition" in mode:
                            # No prior tracking at this label: prune nothing and retain
                            # the old immutable target in the in-flight child.
                            local.remotes["origin"].retarget(dml.FilesystemRemote(str(work / "replacement")))
                        else:
                            with local._transaction(write=True) as tx:
                                core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", ids["base"], None)
            finally:
                (work / "release").touch()
                completed = future.result()
        if completed.returncode:
            raise RuntimeError(f"{backend}/{mode}: worker {completed.returncode}: {completed.stderr.decode()}")
        row = json.loads(completed.stdout)
        after = raw(args.scanner, source)
        if backend == "testcas":
            metadata_path = remote_path / "objects" / "metadata.json"
            metadata = json.loads(metadata_path.read_bytes()) if metadata_path.exists() else {"heads": {}, "tags": {}, "receipts": {}}
            remote_state = {kind: [name + "=" + pointer for name, pointer in sorted(metadata[kind].items())]
                            for kind in ("heads", "tags")}
            remote_state["receipts"] = len(metadata["receipts"])
            trace_path = remote_path / "trace.jsonl"
        else:
            with dml.open(remote_path) as opened:
                with opened._transaction() as tx:
                    remote_state = {kind: [name.decode() + "=" + tip.hex() for name, tip in getter(tx)]
                                    for kind, getter in (("heads", core.txn_ref_list), ("tags", core.txn_tag_list))}
                    remote_state["receipts"] = len(core.txn_push_receipt_list(tx))
            trace_path = work.parent / "native-trace.jsonl" if backend == "testnative" else work / "ssh.jsonl.requests"
        operations = [json.loads(line)["op"] for line in trace_path.read_bytes().splitlines()] if trace_path.exists() else []
        replacement = definition_bytes(dml.FilesystemRemote(str(work / "replacement")))
        row.update(label=mode, backend=backend, beforeRaw=before, afterRaw=after, goldenObjects=golden,
                   fixtureObjects=fixture_objects, baseObjects=stream_rows(base), definition=definition_bytes(target),
                   remote=remote_state, operations=operations, replacement=replacement)
        # Normalize known fixture IDs without deriving expected states from results.
        text = json.dumps(row)
        for label, identifier in ids.items():
            text = text.replace(identifier.hex(), label)
        return json.loads(text)


def main():
    if len(sys.argv) > 1 and sys.argv[1] == "--worker":
        worker(json.loads(sys.argv[2])); return
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--ssh-exe", type=Path, required=True)
    parser.add_argument("--testnative-exe", type=Path, required=True)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--process-launcher", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner, args.ssh_exe = args.scanner.absolute(), args.ssh_exe.absolute()
    args.process_launcher = args.process_launcher.absolute()
    observations = []
    with TemporaryDirectory(prefix="dml-m6-workflow-") as temporary:
        root = Path(temporary).resolve()
        for backend in ("filesystem", "ssh", "testnative", "testcas"):
            work = root / backend; work.mkdir()
            @contextmanager
            def adapter():
                if backend in ("filesystem", "ssh"):
                    yield
                else:
                    launcher = args.testnative_exe if backend == "testnative" else args.testcas_exe
                    with executable(work, backend, launcher.absolute()):
                        yield
            with adapter():
                modes = [mode for mode in MODES if not (backend == "filesystem" and mode in ("lost", "close"))]
                rows = []
                for index, mode in enumerate(modes):
                    case = work / str(index); case.mkdir()
                    rows.append(observe(case, args, backend, mode))
                observations.append({"backend": backend, "attempts": rows})
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), root, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observation["attempts"]]
                       for observation in observations], observations, verdicts)
    print(f"{sum(len(row['attempts']) for row in observations)} real public M6 workflows accepted by Quint")


if __name__ == "__main__":
    main()

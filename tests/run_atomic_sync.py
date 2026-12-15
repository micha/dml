"""Observe atomic multi-ref workflows; independent Quint rules decide verdicts."""

import argparse
from contextlib import ExitStack
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time
from tempfile import TemporaryDirectory
from types import SimpleNamespace

import daggerml as dml
from daggerml import _incremental_sync as sync
from daggerml._sync_files import encoded, read_json
from run_histories import add_quint_arguments, check_verdicts, quint_command
from atomic_sync_evidence import evaluate, REF_FIELDS, UPDATE_FIELDS
from process_watchdog import CLEANUP_TIMEOUT, _cleanup_tree, _group_exists

MAP_SIZE = 32 << 20
BACKENDS = ("filesystem", "ssh", "testnative", "testcas")
# Includes setup and queued backends; leave cleanup margin inside the unchanged
# shortest Meson deadline (420s) and installed-consumer deadline (600s).
BACKEND_TIMEOUT = 360
REF_LIST_FIELDS = ("beforeRefs", "afterRefs", "beforeTracking", "afterTracking")
ATTEMPT_FIELDS = {"backend", "label", "status", "updates", *REF_LIST_FIELDS,
                  "beforeReceipts", "afterReceipts", "acknowledged"}


def workflow(directory, backend, args):
    work = directory / backend
    work.mkdir()
    destination = work / "remote"
    if backend in ("filesystem", "ssh"):
        with dml.open(destination, create=True, default_branch=None, map_size=MAP_SIZE):
            pass
    descriptor = (dml.FilesystemRemote(str(destination)) if backend == "filesystem" else
                  dml.SshRemote(host="cli-fixture") if backend == "ssh" else
                  dml.PluginRemote(backend, {"directory": str(destination)}))
    os.environ["DML_TEST_ADAPTER_FIXTURE"] = str(Path(__file__).with_name(
        "remote_adapter_native_fixture.py" if backend == "testnative" else "remote_adapter_fixture.py").absolute())
    os.environ["DML_TEST_CLI_SSH_REPO"] = str(destination)
    os.environ["DML_TEST_CLI_SSH_LOG"] = str(work / "ssh.jsonl")
    os.environ["DML_M4_ADAPTER_TRACE"] = str(work / "native.jsonl")
    base_options = {"map_size": MAP_SIZE} if backend == "testnative" else {}
    endpoint_args = SimpleNamespace(map_size=MAP_SIZE, timeout=30, ssh_config=None,
        pack_cache=None, piece_budget=None, runtime_options=base_options)
    target = {"backend": backend, **({"repository": str(destination)} if backend == "filesystem" else
                                   {"host": "cli-fixture"} if backend == "ssh" else {"directory": str(destination)})}
    rows = []
    def ref_rows(refs):
        return [{"kind": kind, "name": name, "id": identifier}
                for namespace, kind in (("heads", "head"), ("tags", "tag"))
                for name, identifier in sorted(refs[namespace].items())]
    def remote_snapshot():
        with sync.endpoint(target, endpoint_args) as endpoint:
            endpoint.capabilities()
            refs = endpoint.list_refs()
            receipts = endpoint.list_receipts()
        return ref_rows(refs), len(receipts)
    def tracking(repo):
        values = repo.refs.remotes["origin"]
        return ref_rows({kind: {name: getattr(values, kind)[name].id.hex() for name in getattr(values, kind)}
                         for kind in ("heads", "tags")})
    def observe(label, repo, operation, *, op=None, push=(), delete=(), updates=(), fetch=False):
        before_refs, before_receipts = remote_snapshot()
        before_tracking = tracking(repo)
        guards = {(row["kind"], row["name"]): row["id"] for row in before_tracking}
        submitted = [dict(row) for row in updates]
        tracking_guards = dict(guards)
        if op is not None:
            # Sealed input is an observation of the caller's original request,
            # never a verdict or an inferred result of the attempted operation.
            saved = sync.load_state(op.state_path)
            submitted = saved["updates"]
            tracking_guards = {(row["kind"], row["name"]): row["expected"] for row in saved["local"]["tracking_expected"]}
        elif fetch:
            submitted = [{"kind": row["kind"], "name": row["name"], "op": "put",
                "expected": guards.get((row["kind"], row["name"])), "target": row["id"]} for row in before_refs]
        else:
            for source in push:
                kind, name = ("head", source.name) if isinstance(source, dml.Head) else ("tag", source.tag_name)
                submitted.append({"kind": kind, "name": name, "op": "put",
                    "expected": None if kind == "tag" else guards.get((kind, name)), "target": source.id.hex()})
            for selector in delete:
                submitted.append({"kind": selector.kind, "name": selector.name, "op": "delete",
                    "expected": guards.get((selector.kind, selector.name)), "target": None})
        plan = [{**row, "expected": row["expected"] or "", "target": row["target"] or "",
                 "trackingExpected": tracking_guards.get((row["kind"], row["name"])) or ""} for row in submitted]
        status = "ok"
        try:
            operation()
        except dml.DmlError as error:
            status = error.status
        after_refs, after_receipts = remote_snapshot()
        rows.append({"backend": backend, "label": label, "status": status, "updates": plan,
                     "beforeRefs": before_refs, "afterRefs": after_refs,
                     "beforeTracking": before_tracking, "afterTracking": tracking(repo),
                     "beforeReceipts": before_receipts, "afterReceipts": after_receipts,
                     "acknowledged": op.remote_acknowledged if op is not None else False})
        print(f"atomic {backend} {label}: {status}", flush=True)
    with dml.open(work / "source", create=True, map_size=MAP_SIZE) as repo:
        repo.remotes["origin"] = descriptor
        origin = repo.remotes["origin"].with_options(runtime_options=base_options)
        main = repo.refs.heads["main"]
        repo.refs.heads["side"] = main
        side = repo.refs.heads["side"]
        repo.refs.tags["main"] = main
        def author(head, value):
            with head.dag("value") as dag:
                dag.commit(value)
        initial_state = work / "initial"
        observe("initial", repo, lambda: origin.push([main, side, repo.refs.tags["main"]], state=initial_state, operation_id="initial"), push=[main, side, repo.refs.tags["main"]])
        author(main, 1)
        author(side, 2)
        observe("conflict", repo, lambda: origin.push([main, repo.refs.tags["main"]], operation_id="conflict"), push=[main, repo.refs.tags["main"]])
        observe("advance", repo, lambda: origin.push([main, side], operation_id="advance"), push=[main, side])
        observe("delete", repo, lambda: origin.update(delete=[origin.refs.heads["side"], origin.refs.tags["main"]], operation_id="delete"), delete=[origin.refs.heads["side"], origin.refs.tags["main"]])
        historical = dml.SyncOperation.load(initial_state, repository=repo)
        shutil.rmtree(initial_state / "data")
        def historical_lookup():
            result = historical.lookup()
            # Raw callers may supply any descriptor/pointer/guard order. The
            # native identity normalizes arrays; order is not a collision.
            original = sync.load_state(initial_state)
            unordered = json.loads(encoded(original))
            for key in ("updates", "roots", "pointers"):
                unordered[key].reverse()
            unordered["local"]["tracking_expected"].reverse()
            with sync.endpoint(target, endpoint_args) as endpoint:
                endpoint.capabilities()
                expected = {namespace: {row["name"]: row["target"] for row in original["updates"]
                                       if row["kind"] == kind and row["op"] != "delete"}
                            for namespace, kind in (("heads", "head"), ("tags", "tag"))}
                if endpoint.lookup_batch(unordered) != expected:
                    raise AssertionError("normalized historical identity changed")
            return result
        observe("historical", repo, historical_lookup, op=historical)
        with dml.open(work / "consumer", create=True, map_size=MAP_SIZE) as consumer:
            consumer.remotes["origin"] = descriptor
            receiver = consumer.remotes["origin"].with_options(runtime_options=base_options)
            observe("fetch", consumer, lambda: receiver.fetch(state=work / "fetch"), fetch=True)
        author(main, 3)
        paused = origin.prepare([main], state=work / "paused", operation_id="paused")
        observe("paused", repo, lambda: paused.resume(piece_budget=0), op=paused)
        observe("resumed", repo, lambda: dml.SyncOperation.load(work / "paused", repository=repo,
            runtime_options=base_options).resume(), op=paused)
        if backend != "filesystem":
            for label, fault in (("unknown", "crash-after-publish"), ("close-unknown", "close-nonzero")):
                author(main, 4 if label == "unknown" else 5)
                operation = origin.prepare([main], state=work / label, operation_id=label)
                def uncertain():
                    if backend == "ssh":
                        os.environ["DML_TEST_CLI_SSH_FAULT"] = fault
                        try:
                            operation.resume()
                        finally:
                            os.environ.pop("DML_TEST_CLI_SSH_FAULT", None)
                    else:
                        operation.resume(runtime_options={**base_options, "fault": fault})
                observe(label, repo, uncertain, op=operation)
                observe(label + "-recover", repo, lambda: operation.resume(runtime_options=base_options), op=operation)
        author(main, 99)
        plan = work / "plan.json"
        plan_rows = [{"kind": "head", "name": "main", "op": "put",
            "expected": repo.refs.remotes["origin"].heads["main"].id.hex(), "target": main.id.hex()},
            {"kind": "head", "name": "cli-extra", "op": "put", "expected": None, "target": main.id.hex()}]
        plan.write_bytes(encoded(plan_rows))
        def cli(operands):
            command = [sys.executable, "-B", "-m", "daggerml", "-R", str(repo._path), "--json", "--map-size", str(MAP_SIZE)]
            if backend == "testnative":
                command += ["--runtime-option", f"map_size={MAP_SIZE}"]
            result = subprocess.run([*command, *map(str, operands)], capture_output=True, text=True, timeout=60)
            if result.returncode:
                raise AssertionError(f"atomic CLI failed: {result.stderr}")
            return json.loads(result.stdout)
        plan_options = ([item for row in plan_rows for item in ("--update", encoded(row).decode("ascii"))]
                        if backend == "testnative" else ["--plan", plan])
        observe("cli-push", repo, lambda: cli(["push-batch", "origin", *plan_options,
            "--operation-id", "cli-batch", "--state", work / "cli-push"]), updates=plan_rows)
        shutil.rmtree(work / "cli-push" / "data")
        observe("cli-lookup", repo, lambda: cli(["lookup", "--state", work / "cli-push"]), updates=plan_rows)
        observe("cli-resume", repo, lambda: cli(["resume", "--state", work / "cli-push"]), updates=plan_rows)
        observe("cli-fetch", repo, lambda: cli(["fetch", "origin", "--all", "--state", work / "cli-fetch"]), fetch=True)
        if backend == "testnative":
            observe("unsupported", repo, lambda: origin.prepare([main], state=work / "unsupported",
                runtime_options={**base_options, "atomic_batch": False}), push=[main])
            if (work / "unsupported").exists():
                raise AssertionError("unsupported batch created state")
        if backend == "testcas":
            author(main, 6)
            conflict = origin.prepare([main], state=work / "etag", operation_id="etag")
            observe("etag", repo, lambda: conflict.resume(runtime_options={"fault": "cas-conflict"}), op=conflict)
            # Mixed batch receipts retain every root after live refs disappear.
            observe("delete-last", repo, lambda: origin.update(delete=[origin.refs.heads["main"], origin.refs.heads["cli-extra"]], operation_id="delete-last"), delete=[origin.refs.heads["main"], origin.refs.heads["cli-extra"]])
            with sync.endpoint(target, endpoint_args) as endpoint:
                endpoint.capabilities()
                report = endpoint.gc_inspect()
                if not report["collectible"] or report["live"]["count"] == 0 or report["receipts"] == 0:
                    raise AssertionError("batch receipt-only closure was not retained")
        wide = []
        for index in range(256):
            name = f"wide{index:03}" + "x" * 120
            repo.refs.heads[name] = main
            wide.append(repo.refs.heads[name])
        observe("wide", repo, lambda: origin.push(wide, state=work / "wide", operation_id="wide"), push=wide)
        info = origin.receipts.inspect("wide")
        if len(info.updates) != 256:
            raise AssertionError("256-descriptor receipt lost operations")
        if backend == "testcas" and len(info.token) <= 64 << 10:
            raise AssertionError("large CAS receipt did not exercise enlarged administration framing")
        if backend == "testcas":
            observe("wide-fetch", repo, origin.fetch, fetch=True)
        else:
            observe("overflow-fetch", repo, origin.fetch, fetch=True)
        observe("wide-prune", repo, lambda: origin.receipts.prune("wide", expected=info.token))
    return rows


def effective_jobs(jobs):
    if type(jobs) is not int or jobs not in (1, 2):
        raise ValueError("jobs must be 1 or 2")
    return 1 if os.name == "nt" else min(jobs, os.cpu_count() or 1)


def worker_command(backend, directory, args):
    # Installed consumers use -EB. Preserve their interpreter and -E boundary;
    # source consumers still need Meson's binding PYTHONPATH.
    command = [sys.executable, "-EB" if sys.flags.ignore_environment else "-B",
               str(Path(__file__).resolve()), str(args.quint.absolute()),
               str(args.rules.absolute()), "--worker", backend,
               "--worker-directory", str(directory)]
    if args.quint_script is not None:
        command += ["--quint-script", str(args.quint_script.absolute())]
    for name in ("testnative", "testcas", "ssh"):
        command += ["--" + name + "-exe", str(getattr(args, name + "_exe").absolute())]
    return command


def worker_environment(directory):
    private = {"DML_TEST_ADAPTER_FIXTURE", "DML_TEST_ADAPTER_PYTHON", "DML_TEST_PYTHON",
               "DML_TEST_CLI_RECEIPT_TTL", "DML_TEST_CLI_ALLOW_GC", "DML_TEST_CLI_ALLOW_STAGING",
               "DML_M4_ADAPTER_TRACE", "DML_M4_MAINTENANCE_FAULT_TRACE"}
    env = {key: value for key, value in os.environ.items()
           if key not in private and not key.startswith("DML_TEST_CLI_SSH_")}
    if sys.flags.ignore_environment:
        # The unchanged workflow also launches -B CLI/fixture grandchildren.
        # Do not let an installed -E caller reintroduce source import overrides.
        for key in ("PYTHONPATH", "PYTHONHOME", "VIRTUAL_ENV"):
            env.pop(key, None)
    env.update(TMPDIR=str(directory / "tmp"), TEMP=str(directory / "tmp"), TMP=str(directory / "tmp"))
    return env


def read_worker_rows(directory, backend):
    def unique_object(pairs):
        result = {}
        for key, value in pairs:
            if key in result:
                raise ValueError("duplicate JSON key: " + key)
            result[key] = value
        return result
    try:
        report = json.loads((directory / backend / "observations.json").read_text(encoding="utf-8"),
                            object_pairs_hook=unique_object)
        if (type(report) is not dict or report.keys() != {"backend", "attempts"}
                or report["backend"] != backend or type(report["attempts"]) is not list
                or not report["attempts"]):
            raise ValueError("expected one nonempty backend report")
        labels = set()
        for row in report["attempts"]:
            if type(row) is not dict or row.keys() != ATTEMPT_FIELDS:
                raise ValueError("attempt fields changed")
            if (row["backend"] != backend or any(type(row[key]) is not str or not row[key]
                    for key in ("backend", "label", "status")) or row["label"] in labels):
                raise ValueError("foreign backend, invalid string or duplicate label")
            labels.add(row["label"])
            for field, fields in (("updates", UPDATE_FIELDS), *((key, REF_FIELDS) for key in REF_LIST_FIELDS)):
                if type(row[field]) is not list or any(type(item) is not dict or item.keys() != set(fields)
                        or any(type(item[key]) is not str for key in fields) for item in row[field]):
                    raise ValueError("invalid typed facts: " + field)
            if (any(type(row[key]) is not int or row[key] < 0 for key in ("beforeReceipts", "afterReceipts"))
                    or type(row["acknowledged"]) is not bool):
                raise ValueError("invalid receipt count or acknowledgement")
        # Expected labels, statuses, effects and complete coverage remain Quint's
        # responsibility; this boundary validates only transported observations.
        return report["attempts"]
    except (OSError, ValueError, TypeError, KeyError) as error:
        raise ValueError(f"atomic {backend}: invalid worker report: {error}") from error


def run_backends(directory, args, *, jobs=2, timeout=BACKEND_TIMEOUT):
    jobs = effective_jobs(jobs)
    if type(timeout) not in (int, float) or not math.isfinite(timeout) or timeout <= 0:
        raise ValueError("positive finite backend orchestration timeout required")
    deadline = time.monotonic() + timeout
    directory = Path(directory).resolve()
    active, records, results = {}, {}, {}
    captures, previous_handlers, cancelled = ExitStack(), [], []

    def cancel(signum, frame):
        # Never raise between Popen returning and ownership registration.
        cancelled.append(signum)

    def check_limits():
        if cancelled:
            raise RuntimeError(f"atomic backends interrupted by signal {cancelled[0]}")
        if time.monotonic() >= deadline:
            raise subprocess.TimeoutExpired("atomic backend workflows (including queue wait)", timeout)

    try:
        for signum in (signal.SIGINT, signal.SIGTERM):
            previous = signal.signal(signum, cancel)
            previous_handlers.append((signum, previous))
        directory.mkdir(parents=True, exist_ok=True)
        next_backend = 0
        while next_backend < len(BACKENDS) or active:
            check_limits()
            while next_backend < len(BACKENDS) and len(active) < jobs:
                check_limits()
                backend = BACKENDS[next_backend]
                work = directory / backend
                work.mkdir()
                (work / "tmp").mkdir()
                records[backend] = work
                stdout = captures.enter_context((work / "stdout").open("wb"))
                stderr = captures.enter_context((work / "stderr").open("wb"))
                command, env = worker_command(backend, work, args), worker_environment(work)
                check_limits()
                process = subprocess.Popen(command, cwd=work, env=env, stdin=subprocess.DEVNULL,
                    stdout=stdout, stderr=stderr, start_new_session=os.name != "nt")
                active[backend] = process
                next_backend += 1
                check_limits()
            for backend, process in list(active.items()):
                check_limits()
                if process.poll() is None:
                    continue
                if process.returncode:
                    raise RuntimeError(f"atomic {backend}: worker exited {process.returncode}")
                if os.name != "nt":
                    if _group_exists(process.pid):
                        raise RuntimeError(f"atomic {backend}: worker leaked a descendant")
                    clean, detail = _cleanup_tree(process, None, None)
                    if not clean:
                        raise RuntimeError(f"atomic {backend}: subtree cleanup failed: {detail}")
                results[backend] = read_worker_rows(directory, backend)
                del active[backend]
            if active:
                check_limits()
                time.sleep(min(.01, max(0, deadline - time.monotonic())))
        check_limits()
    finally:
        cleanup_errors = []
        # Signal every owned tree before waiting for any one of them. Completed
        # workers remain owned until exit, tree cleanup and report validation.
        for backend, process in active.items():
            try:
                if os.name == "nt":
                    if process.poll() is None:
                        process.kill()
                else:
                    os.killpg(process.pid, signal.SIGKILL)
            except (ProcessLookupError, PermissionError):
                # The existing helper independently verifies Darwin zombie-only
                # EPERM; a denied live tree still fails its cleanup.
                pass
            except OSError as error:
                cleanup_errors.append(f"{backend}: signal failed: {error}")
        for backend, process in active.items():
            try:
                if os.name != "nt":
                    clean, detail = _cleanup_tree(process, None, None)
                    if not clean:
                        cleanup_errors.append(f"{backend}: {detail}")
                else:
                    process.wait(timeout=CLEANUP_TIMEOUT)
            except Exception as error:
                # Still drain siblings, close captures and restore handlers if a
                # cleanup operation itself fails unexpectedly.
                cleanup_errors.append(f"{backend}: {type(error).__name__}: {error}")
        try:
            captures.close()
            for backend in BACKENDS:
                if backend in records:
                    for filename, stream in (("stdout", sys.stdout), ("stderr", sys.stderr)):
                        path = records[backend] / filename
                        if path.is_file():
                            print(path.read_text(encoding="utf-8", errors="replace"), end="", file=stream, flush=True)
        finally:
            for signum, previous in reversed(previous_handlers):
                signal.signal(signum, previous)
        if cleanup_errors:
            raise RuntimeError("atomic backend cleanup failed: " + "; ".join(cleanup_errors))
    # Also catch a latched signal during successful cleanup/log printing. Signals
    # after handler restoration have their original behavior, not a lost latch.
    check_limits()
    if results.keys() != set(BACKENDS):
        raise ValueError("atomic backend reports incomplete")
    return [row for backend in BACKENDS for row in results[backend]]


def run_worker(directory, backend, args):
    binpath = directory / "bin"
    binpath.mkdir()
    for name in ("testnative", "testcas", "ssh"):
        shutil.copy2(getattr(args, name + "_exe"), binpath / ("ssh" if name == "ssh" else "dml-remote-" + name))
    os.environ.update(PATH=str(binpath) + os.pathsep + os.environ["PATH"], DML_TEST_ADAPTER_PYTHON=sys.executable,
        DML_TEST_PYTHON=sys.executable, DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
    rows = workflow(directory, backend, args)
    (directory / "observations.json").write_text(json.dumps({"backend": backend, "attempts": rows}) + "\n", encoding="utf-8")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    for name in ("testnative", "testcas", "ssh"):
        parser.add_argument("--" + name + "-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    parser.add_argument("--jobs", type=int, choices=(1, 2), default=2,
                        help="backend subprocesses (default: 2; always 1 on Windows)")
    parser.add_argument("--worker", choices=BACKENDS, help=argparse.SUPPRESS)
    parser.add_argument("--worker-directory", type=Path, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    if bool(args.worker) != bool(args.worker_directory):
        parser.error("--worker and --worker-directory must be used together")
    if args.worker:
        run_worker(args.worker_directory.resolve(), args.worker, args)
        return
    with TemporaryDirectory(prefix="dml-atomic-workflow-") as temporary:
        directory = Path(temporary).resolve()
        rows = run_backends(directory, args, jobs=args.jobs)
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], observations, verdicts)
    print(f"Atomic sync: {len(rows)} workflow observations accepted by Quint")


if __name__ == "__main__":
    main()

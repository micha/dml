"""Observe atomic multi-ref workflows; independent Quint rules decide verdicts."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace

import daggerml as dml
from daggerml import _incremental_sync as sync
from daggerml._sync_files import encoded, read_json
from run_histories import add_quint_arguments, check_verdicts, quint_command
from atomic_sync_evidence import evaluate

MAP_SIZE = 32 << 20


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
        manifest_cache=None, piece_budget=None, runtime_options=base_options)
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    for name in ("testnative", "testcas", "ssh"):
        parser.add_argument("--" + name + "-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-atomic-workflow-") as temporary:
        directory = Path(temporary).resolve()
        binpath = directory / "bin"
        binpath.mkdir()
        for name in ("testnative", "testcas", "ssh"):
            shutil.copy2(getattr(args, name + "_exe"), binpath / ("ssh" if name == "ssh" else "dml-remote-" + name))
        os.environ.update(PATH=str(binpath) + os.pathsep + os.environ["PATH"], DML_TEST_ADAPTER_PYTHON=sys.executable,
            DML_TEST_PYTHON=sys.executable, DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
        rows = []
        for backend in ("filesystem", "ssh", "testnative", "testcas"):
            rows.extend(workflow(directory, backend, args))
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], observations, verdicts)
    print(f"Atomic sync: {len(rows)} workflow observations accepted by Quint")


if __name__ == "__main__":
    main()

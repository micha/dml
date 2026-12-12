"""Observe caller-state and read-only workflows; Quint decides the contract."""

import argparse
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

import daggerml as dml
from daggerml import _incremental_sync as sync
from daggerml._sync_files import SyncError
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def workflow(work):
    rows = []
    local, remote = work / "local", work / "remote"
    with dml.open(remote, create=True, default_branch=None):
        pass
    owner = dml.open(local, create=True)
    owner.remotes["origin"] = dml.FilesystemRemote(str(remote))
    head = owner.refs.heads["main"]
    with head.dag("value") as dag:
        dag.commit(7)
    origin = owner.remotes["origin"]
    foreign = work / "outside"
    foreign.write_bytes(b"preserve")

    def prepare(label, batch=False):
        return origin.prepare([head] if batch else head, state=work / label, operation_id=label)

    def observe(label, state, call, classification=None):
        before = (local / "data.mdb").read_bytes(), (remote / "data.mdb").read_bytes()
        foreign_before = foreign.read_bytes()
        status, calls = "", 0
        def endpoint(*args, **kwargs):
            nonlocal calls
            calls += 1
            raise AssertionError("offline admin opened transport")
        with patch.object(sync, "endpoint", endpoint):
            if classification is None:
                classification = dml.inspect_state(state).entries[0].classification
            try:
                call()
            except dml.DmlError as error:
                status = error.status
        after = (local / "data.mdb").read_bytes(), (remote / "data.mdb").read_bytes()
        rows.append({"label": label, "status": status, "classification": classification,
                     "gone": state is not None and not state.exists(), "nativeSame": before == after,
                     "foreignSame": foreign_before == foreign.read_bytes(), "endpointCalls": calls})

    for batch, prefix in ((False, "single"), (True, "batch")):
        operation = prepare(prefix, batch)
        observe(prefix + "-prepared", operation.state_path, lambda: dml.inspect_state(operation.state_path))
        observe(prefix + "-no-ack", operation.state_path, operation.discard)
        observe(prefix + "-discard", operation.state_path, lambda: operation.discard(allow_unresolved=True))
    for batch, prefix in ((False, "single"), (True, "batch")):
        operation = prepare(prefix + "-done", batch)
        operation.resume()
        observe(prefix + "-completed", operation.state_path, lambda: dml.inspect_state(operation.state_path))
        observe(prefix + "-cleanup", operation.state_path, operation.discard)
    operation = prepare("failed")
    with patch.object(sync, "endpoint", side_effect=SyncError("unsupported_profile")):
        try:
            operation.resume()
        except dml.DmlError:
            pass
    observe("pre-mutation-failed", operation.state_path, lambda: dml.inspect_state(operation.state_path))
    observe("failed-cleanup", operation.state_path, operation.discard)
    operation = prepare("unknown")
    original = sync.LocalEndpoint.publish
    def lost(endpoint, intent):
        original(endpoint, intent)
        raise SyncError("outcome_unknown")
    with patch.object(sync.LocalEndpoint, "publish", lost):
        try:
            operation.resume()
        except dml.DmlError:
            pass
    observe("unknown-inspect", operation.state_path, lambda: dml.inspect_state(operation.state_path))
    observe("unknown-no-ack", operation.state_path, operation.discard)
    observe("unknown-discard", operation.state_path, lambda: operation.discard(allow_unresolved=True))
    operation = prepare("stale")
    token = dml.inspect_state(operation.state_path).token
    seal = operation.state_path / "seal.json"
    # Change inspected file identity without invalidating strict canonical JSON.
    info = seal.stat()
    os.utime(seal, ns=(info.st_atime_ns, info.st_mtime_ns + 1_000_000_000))
    observe("stale-token", operation.state_path, lambda: dml.cleanup_state(operation.state_path, expected=token, include_unresolved=True))
    token = dml.inspect_state(operation.state_path).token
    observe("fresh-token", operation.state_path, lambda: dml.cleanup_state(operation.state_path, expected=token, include_unresolved=True))
    operation = prepare("foreign")
    (operation.state_path / "unknown").write_bytes(b"opaque")
    observe("foreign-inspect", operation.state_path, lambda: dml.inspect_state(operation.state_path))
    observe("foreign-cleanup", operation.state_path, lambda: dml.cleanup_state(operation.state_path, expected="0" * 64, include_unresolved=True))
    operation = prepare("corrupt")
    (operation.state_path / "seal.json").write_text("{}")
    observe("corrupt-inspect", operation.state_path, lambda: dml.inspect_state(operation.state_path))
    owner.close()
    with dml.open(local, read_only=True) as readonly:
        head = readonly.refs.heads["main"]
        origin = readonly.remotes["origin"]
        for label, call in (("readonly-dag", lambda: head.dag("new")),
                            ("readonly-merge", lambda: head.merge(head)),
                            ("readonly-gc", readonly.gc),
                            ("readonly-push", lambda: origin.push(head)),
                            ("readonly-fetch", origin.fetch),
                            ("readonly-receipt", lambda: readonly.receipts.prune_older_than("1s"))):
            observe(label, None, call, "")
    return [{"attempts": rows}]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.rules = args.rules.absolute()
    with TemporaryDirectory(prefix="dml-m5-state-") as directory:
        work = Path(directory).resolve()
        observations = workflow(work)
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules, work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]], observations, verdicts)
    print("M5 caller-state/read-only: 26 observations accepted by Quint")


if __name__ == "__main__":
    main()

"""Observe one-shot CAS tag deletion with absent immutable content."""
import argparse
import json
import os
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import remote_adapter as transport
from daggerml._incremental_sync import ref_fields
from daggerml._sync_files import SyncError, encoded
from run_remote_head_delete_cas import OLD, NEW, OTHER, immutable_snapshot, snapshot_controls
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command, read_histories

SCENARIOS = ("missing", "mismatch", "success", "last", "cas-concurrent-receipt", "cas-concurrent-prune",
             "cas-concurrent-tag", "cas-concurrent-delete-tag", "cas-conflict", "crash-before-publish",
             "crash-after-publish", "bad-publish-reply", "publish-transport-error", "publish-protocol-error",
             "write-rejected", "publish-rejected-close-nonzero", "close-noise", "close-nonzero", "close-error",
             "conflict-close-nonzero", "invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short")


def observe(directory, scenario):
    directory.mkdir()
    objects = directory / "objects"
    objects.mkdir()
    metadata = objects / "metadata.json"
    (objects / "sentinel").write_bytes(b"must survive remote tag deletion\n")
    target = {"backend": "testcas", "directory": str(directory)}
    pointer = {"root": OLD, "stream_sha256": "a" * 64, "manifest_sha256": "b" * 64}
    intent = {**ref_fields("tag"), "action": "push", "target": target, "ref": "review", "expected": None,
              **pointer, "operation_id": "first", "created_at": 100}
    state = {"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256", "version": 2,
             "heads": {"review": {"ref_kind": "head", **pointer, "root": OTHER}},
             "tags": {"review": {"ref_kind": "tag", **pointer},
                      "other": {"ref_kind": "tag", **pointer, "root": OTHER}},
             "receipts": {"first": intent, "neighbor": {**intent, "operation_id": "neighbor"}}}
    if scenario == "missing":
        del state["tags"]["review"]
    if scenario == "last":
        del state["tags"]["other"]
    metadata.write_bytes(encoded(state))
    before = immutable_snapshot(objects, metadata)
    guards = {"mismatch": NEW, "invalid-null": None, "invalid-absent": "absent",
              "invalid-uppercase": "A" * 32, "invalid-short": "1" * 31}
    fault = {} if scenario in ("missing", "mismatch", "success", "last") or scenario.startswith("invalid-") else {"fault": scenario}
    children = []
    original = transport.subprocess.Popen
    def spawn(*args, **kwargs):
        child = original(*args, **kwargs)
        children.append(child)
        return child
    status = "ok"
    with patch.object(transport.subprocess, "Popen", spawn):
        try:
            with transport.open_adapter("testcas", {"directory": str(directory)}, fault, timeout=10) as endpoint:
                endpoint.delete_tag("review", guards.get(scenario, OLD))
        except SyncError as error:
            status = error.status
    reaped = all(child.poll() is not None for child in children)
    if os.name == "nt":
        for child in children:
            if child.returncode is not None:
                child._handle.Close()
    after = json.loads(metadata.read_bytes())
    requests = [json.loads(line) for line in (directory / "trace.jsonl").read_bytes().splitlines()]
    aliases = {OLD: "old", NEW: "new", OTHER: "other"}
    immutable_after = immutable_snapshot(objects, metadata)
    return {"label": scenario, "status": status,
            "tags": [name + ":" + aliases.get(value["root"], value["root"])
                     for name, value in sorted(after["tags"].items())],
            "headsPreserved": after["heads"] == state["heads"], "receipts": sorted(after["receipts"]),
            "receiptValuesChanged": [name for name in sorted(state["receipts"].keys() & after["receipts"].keys())
                                     if encoded(state["receipts"][name]) != encoded(after["receipts"][name])],
            "profilePreserved": ({key: value for key, value in after.items() if key not in ("tags", "receipts")}
                                 == {key: value for key, value in state.items() if key not in ("tags", "receipts")}),
            "immutableBefore": [name + ":" + digest for name, digest in sorted(before.items())],
            "immutableAfter": [name + ":" + digest for name, digest in sorted(immutable_after.items())],
            "operations": [row["op"] for row in requests], "reaped": reaped}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-tag-delete-cas-") as tmp:
        directory = Path(tmp)
        snapshot_controls(directory)
        executables = directory / "bin"
        executables.mkdir()
        shutil.copy2(args.testcas_exe, executables / ("dml-remote-testcas.exe" if os.name == "nt" else "dml-remote-testcas"))
        with patch.dict(os.environ, PATH=str(executables) + os.pathsep + os.environ["PATH"],
                        DML_TEST_ADAPTER_PYTHON=sys.executable,
                        DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute())):
            rows = [observe(directory / scenario, scenario) for scenario in SCENARIOS]
        histories = read_histories(quint_command(args), args.rules.absolute().with_name("remote_tag_delete_histories.qnt"),
                                   directory / "histories.itf.json", ["initCas"])
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts(histories, observations, verdicts)
    print(f"guarded remote tag deletion CAS: {len(rows)} observations accepted by Quint")


if __name__ == "__main__":
    main()

"""Observe real one-shot CAS head deletion; Quint owns behavioral verdicts.

All selected packed bodies are deliberately unavailable: deletion is bounded
metadata work, not closure validation or remote garbage collection.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import core, remote_adapter as transport
from operation_fixtures import scalar, receipt, alter_scalar
from daggerml._sync_files import SyncError, encoded
from daggerml._incremental_files import native_manifest as native
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

OLD, NEW, OTHER = (char * 32 for char in "123")
SCENARIOS = (
    "missing", "mismatch", "success", "last", "deleted-receipt-pin", "deleted-released-pin",
    "surviving-head-pin", "cas-concurrent-receipt",
    "cas-concurrent-prune", "cas-concurrent-head", "cas-concurrent-delete-head",
    "cas-conflict", "crash-before-publish", "crash-after-publish", "bad-publish-reply",
    "publish-transport-error", "publish-protocol-error", "write-rejected",
    "publish-rejected-close-nonzero", "close-noise", "close-nonzero", "close-error",
    "conflict-close-nonzero", "invalid-null", "invalid-absent", "invalid-uppercase", "invalid-short",
)


def immutable_snapshot(objects, metadata):
    # This fixture namespace is flat. Compare the selected metadata basename,
    # not Path spellings: MSYS2/scandir may return a differently spelled parent.
    # Every other sibling remains part of the exact immutable inventory.
    return {path.name: sha256(path.read_bytes()).hexdigest()
            for path in objects.iterdir() if path.name != metadata.name}


def snapshot_controls(directory):
    objects = directory / "snapshot-controls"
    objects.mkdir()
    metadata = objects / "metadata.json"
    metadata.write_bytes(b"old metadata")
    sentinel = objects / "sentinel"
    sentinel.write_bytes(b"immutable")
    # A deterministic analogue of equivalent Windows/MSYS2 parent spellings.
    alias = objects / ".." / objects.name / metadata.name
    assert alias != metadata and alias.samefile(metadata)
    before = immutable_snapshot(objects, alias)
    metadata.write_bytes(b"replacement metadata")
    assert immutable_snapshot(objects, alias) == before
    sentinel.write_bytes(b"changed immutable")
    assert immutable_snapshot(objects, alias) != before
    sentinel.write_bytes(b"immutable")
    extra = objects / "unexpected"
    extra.write_bytes(b"extra immutable")
    assert immutable_snapshot(objects, alias) != before
    extra.unlink()
    sentinel.unlink()
    assert immutable_snapshot(objects, alias) != before
    shutil.rmtree(objects)


def observe(directory, scenario):
    directory.mkdir()
    objects = directory / "objects"
    objects.mkdir()
    metadata = objects / "metadata.json"
    (objects / "sentinel").write_bytes(b"must survive remote head deletion\n")
    target = {"backend": "testcas", "directory": str(directory)}
    pointer = {"root": OLD, "stream_sha256": None, "manifest_sha256": None}
    intent = scalar("push", target, "head", "review", None, pointer, operation_id="first")
    state = {"profile": "dml-cas-packed-v1", "version": 1, "packs": {},
             "heads": {"review": OLD, "other": OTHER}, "tags": {},
             "receipts": {"first": receipt(intent, 100), "neighbor": receipt({**intent, "operation_id": "neighbor"}, 100)}}
    if scenario == "missing":
        del state["heads"]["review"]
    if scenario in ("last", "deleted-receipt-pin", "deleted-released-pin"):
        del state["heads"]["other"]
    if scenario in ("deleted-released-pin", "surviving-head-pin"):
        state["receipts"] = {}
    metadata.write_bytes(encoded(state))
    immutable = immutable_snapshot(objects, metadata)
    guards = {"mismatch": NEW, "invalid-null": None, "invalid-absent": "absent",
              "invalid-uppercase": "A" * 32, "invalid-short": "1" * 31}
    fault = {} if scenario in ("missing", "mismatch", "success", "last", "deleted-receipt-pin",
                               "deleted-released-pin", "surviving-head-pin") or scenario.startswith("invalid-") else {"fault": scenario}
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
                endpoint.delete_head("review", guards.get(scenario, OLD))
                if scenario in ("deleted-receipt-pin", "deleted-released-pin", "surviving-head-pin"):
                    etag, data = endpoint._driver_snapshot()
                    with endpoint._native_snapshot(data, etag) as snapshot:
                        native(core.cas_snapshot_validate, snapshot, False, endpoint.fetch, directory, 8 << 20)
        except SyncError as error:
            status = error.status
    reaped = all(child.poll() is not None for child in children)
    if os.name == "nt":
        # Sessions retain timer callback cycles; release waited process HANDLEs
        # before TemporaryDirectory removes our private executable copy.
        for child in children:
            if child.returncode is not None:
                child._handle.Close()
    after = json.loads(metadata.read_bytes())
    requests = [json.loads(line) for line in (directory / "trace.jsonl").read_bytes().splitlines()]
    aliases = {OLD: "old", NEW: "new", OTHER: "other"}
    immutable_after = immutable_snapshot(objects, metadata)
    return {"label": scenario, "status": status,
            "heads": [name + ":" + aliases.get(value, value)
                      for name, value in sorted(after["heads"].items())],
            "receipts": sorted(after["receipts"]),
            "receiptValuesChanged": [name for name in sorted(state["receipts"].keys() & after["receipts"].keys())
                                     if encoded(state["receipts"][name]) != encoded(after["receipts"][name])],
            "profilePreserved": ({key: value for key, value in after.items() if key not in ("heads", "receipts")}
                                 == {key: value for key, value in state.items() if key not in ("heads", "receipts")}),
            "immutablePreserved": immutable == immutable_after,
            "immutableBefore": [name + ":" + digest for name, digest in sorted(immutable.items())],
            "immutableAfter": [name + ":" + digest for name, digest in sorted(immutable_after.items())],
            "operations": [row["op"] for row in requests],
            "reaped": reaped}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-head-delete-cas-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        snapshot_controls(directory)
        executables = directory / "bin"
        executables.mkdir()
        shutil.copy2(args.testcas_exe, executables / ("dml-remote-testcas.exe" if os.name == "nt" else "dml-remote-testcas"))
        with patch.dict(os.environ, PATH=str(executables) + os.pathsep + os.environ["PATH"],
                        DML_TEST_ADAPTER_PYTHON=sys.executable,
                        DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute())):
            rows = [observe(directory / scenario, scenario) for scenario in SCENARIOS]
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), directory, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], observations, verdicts)
    print(f"guarded remote head deletion CAS: {len(rows)} observations accepted by Quint")


if __name__ == "__main__":
    main()

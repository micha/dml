"""Observe public online repack workflows; Quint, not this runner, decides verdicts."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core, remotes
from daggerml._sync_files import encoded
from pack_vectors import encode, inspect, FOOTER
from run_cas_gc_workflow import seed
from run_cli_workflow import repo
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def workflow(work, args):
    source, remote = work / "source", work / "remote"
    ids, live = seed(source)
    target = {"backend": "testcas", "directory": str(remote)}
    with repo(source) as handle:
        remotes.add_remote(handle, b"origin", b"testcas", {"directory": str(remote)})
        remotes.add_remote(handle, b"repository", b"testrepo", {"directory": str(work / "repository")})
        txn = core.txn_begin(handle, core.TXN_WRITE)
        dead = []
        try:
            def put(kind, *values):
                record = core.object_encode(kind, *values)
                identifier = core.txn_put_object(txn, kind, record)
                dead.append((kind, identifier, struct.pack("<HHI16s", kind, 0, len(record), identifier) + record))
                return identifier
            tree = put(core.REC_TREE)
            retired = put(core.REC_COMMIT, tree)
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    objects = remote / "objects"
    objects.mkdir(parents=True)
    trace = remote / "trace.jsonl"
    metadata_path = objects / "metadata.json"
    catalog, physical = {}, {}
    for selected in (live[:5], [*live[5:10], live[0]], live[10:], dead):
        body = encode(selected, compressed=True, chunk_rows=2)
        digest = sha256(body).hexdigest()
        _, _, offset, _, count, _ = FOOTER.unpack_from(body, len(body) - 32)
        catalog[digest] = dict(size=len(body), index_offset=offset,
                               index_sha256=sha256(body[offset:]).hexdigest(), records=count)
        path = objects / "packs" / digest
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(body)
        physical[path.name] = body
    receipt_intent = dict(profile="dml-sync-operation-v1", version=1, action="push", target=target,
        operation_id="retired", updates=[dict(kind="head", name="retired", op="put", expected=None, target=retired.hex())],
        roots=[retired.hex()], pointers=[], stream_sha256=None, manifest_sha256=None, local=None)
    initial = dict(profile="dml-cas-packed-v1", version=1, heads={"main": ids["merge"].hex()},
                   tags={"release": ids["side"].hex()}, receipts={"retired": dict(created_at=1, intent=receipt_intent)},
                   receipt_ttl_seconds=2, packs=catalog)
    metadata_path.write_bytes(encoded(initial))
    command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]
    rows = []

    def payloads():
        return {path.name: path.read_bytes() for path in (objects / "packs").iterdir() if path.is_file()}

    def observe(label, operands=None, fault=None, options=(), old_reader=False):
        before_metadata = metadata_path.read_bytes()
        before = payloads()
        local = (source / "data.mdb").read_bytes()
        trace_count = len(trace.read_bytes().splitlines()) if trace.exists() else 0
        snapshot = None
        if old_reader:
            snapshot = core.cas_snapshot_open(before_metadata, b'"reader"', encoded(target))
        if fault is not None:
            options = [*options, "--runtime-option", "fault=" + json.dumps(fault)]
        result = subprocess.run([*command, "-R", str(source), "--json", *options,
                                 *(operands if operands is not None else ["repack", "--remote", "origin"])],
                                capture_output=True, text=True, timeout=60)
        output = json.loads(result.stdout) if result.stdout else None
        after_metadata = metadata_path.read_bytes()
        after = payloads()
        old = json.loads(before_metadata)
        new = json.loads(after_metadata)
        old.pop("packs")
        new.pop("packs")
        operations = [json.loads(line)["op"] for line in trace.read_bytes().splitlines()[trace_count:]] if trace.exists() else []
        reader_status = "not_run"
        if snapshot is not None:
            def fetch(digest, size, ranged, start, end, destination):
                body = (objects / "packs" / digest).read_bytes()
                Path(destination).write_bytes(body[start:end + 1] if ranged else body)
            try:
                core.cas_snapshot_validate(snapshot, True, fetch, str(work), 32 << 20)
                reader_status = "ok"
            except core.Error as error:
                reader_status = error.args[0]
            finally:
                core.cas_snapshot_close(snapshot)
        final_catalog = json.loads(after_metadata)["packs"]
        exact_live = False
        if len(final_catalog) == 1:
            try:
                inspect(after[next(iter(final_catalog))], live)
                exact_live = True
            except (AssertionError, KeyError, ValueError, struct.error):
                pass
        info = output if isinstance(output, dict) else {}
        rows.append(dict(label=label, code=result.returncode,
            status="ok" if result.returncode == 0 else "usage" if result.returncode == 2 else result.stderr.strip().split(": ")[-1],
            canonical=not result.stdout or result.stdout == encoded(output).decode() + "\n",
            output=output is not None, resultKeys=sorted(info),
            kept=info.get("kept_packs", -1), replaced=info.get("replaced_packs", -1), new=info.get("new_packs", -1),
            attempted=info.get("attempted", False), published=info.get("published", False),
            unknown=info.get("unknown", False), terminal=info.get("terminal", False), closed=info.get("closed", False),
            puts=operations.count("put_immutable"), cas=operations.count("cas_metadata"), heads=operations.count("head_batch"),
            deletes=operations.count("delete_object"), lists=operations.count("list_page"), operations=operations,
            originalPacksPreserved=all(after.get(digest) == body for digest, body in before.items()),
            metadataPreserved=old == new, metadataChanged=after_metadata != before_metadata,
            localPreserved=local == (source / "data.mdb").read_bytes(),
            catalogCount=len(final_catalog), exactLive=exact_live, readerStatus=reader_status))
        return rows[-1]

    observe("coalesce", old_reader=True)
    observe("noop")
    for label, fault in (("cas-conflict", "cas-conflict"), ("close-loss", "close-nonzero"),
                         ("false-cas-close-loss", "conflict-close-nonzero")):
        metadata_path.write_bytes(encoded(initial))
        observe(label, fault=fault)
    metadata_path.write_bytes(encoded(initial))
    victim = next(iter(catalog))
    (objects / "packs" / victim).unlink()
    observe("missing-live-pack")
    (objects / "packs" / victim).write_bytes(physical[victim][:-1] + bytes([physical[victim][-1] ^ 1]))
    observe("damaged-live-pack")
    (objects / "packs" / victim).write_bytes(physical[victim])
    observe("budget-rejected", options=["--piece-budget", "1"])
    observe("quiescence-rejected", operands=["repack", "--remote", "origin", "--quiescent"])
    observe("remote-required", operands=["repack"])
    observe("repository-rejected", operands=["repack", "--remote", "repository"])
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--testrepo-exe", type=Path, required=True)
    parser.add_argument("--dml", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix="dml-packed-repack-") as temporary:
        work = Path(temporary).resolve(strict=True)
        executables = work / "bin"
        executables.mkdir()
        for name in ("testcas", "testrepo"):
            shutil.copy2(getattr(args, name + "_exe"), executables / ("dml-remote-" + name + (".exe" if os.name == "nt" else "")))
        env = dict(os.environ)
        os.environ.update(PATH=str(executables) + os.pathsep + env["PATH"],
            DML_TEST_ADAPTER_PYTHON=sys.executable,
            DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()))
        try:
            observations = [{"attempts": workflow(work, args)}]
        finally:
            os.environ.clear()
            os.environ.update(env)
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]], observations, verdicts)
    print(f"Online packed repack: {len(observations[0]['attempts'])} CLI/workflow observations accepted by Quint")


if __name__ == "__main__":
    main()

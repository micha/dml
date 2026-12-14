"""Observe packed CAS GC via real CLI/executable sessions; Quint owns verdicts."""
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
from pack_vectors import encode as encode_pack, FOOTER
from run_cli_workflow import repo
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def seed(source):
    """Independent tiny dependency-ordered source fixture, with both merge parents."""
    ids, frames = {}, []
    with repo(source, True) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            def put(kind, *args):
                packed = core.object_encode(kind, *args)
                identifier = core.txn_put_object(txn, kind, packed)
                frames.append((kind, identifier, struct.pack("<HHI16s", kind, 0, len(packed), identifier) + packed))
                return identifier
            for label, value, parents in (("base", 1, ()), ("side", 2, ()), ("merge", 3, ("side", "base"))):
                packed = core.datum_encode(core.DATUM_I64, value)
                datum = core.txn_put_datum(txn, packed)
                frames.append((core.REC_DATUM, datum, struct.pack("<HHI16s", core.REC_DATUM, 0, len(packed), datum) + packed))
                node = put(core.REC_NODE, core.NODE_LITERAL, datum)
                dag = put(core.REC_DAG, node)
                tree = put(core.REC_TREE, b"snapshot", dag)
                ids[label] = put(core.REC_COMMIT, tree, *(ids[parent] for parent in parents))
                core.txn_ref_create(txn, label.encode(), ids[label])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    return ids, frames


def workflow(work, args):
    producer, remote = work / "producer", work / "remote"
    ids, frames = seed(producer)
    with repo(producer) as handle:
        remotes.add_remote(handle, b"origin", b"testcas", {"directory": str(remote)})
        remotes.add_remote(handle, b"local", b"filesystem", {"repository": str(producer)})
        remotes.add_remote(handle, b"repository", b"testrepo", {"directory": str(work / "repository")})
    command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]
    objects, trace = remote / "objects", remote / "trace.jsonl"
    metadata = objects / "metadata.json"
    aliases, rows, phase = {}, [], "initial"

    def files():
        return {path.relative_to(objects).as_posix(): path.read_bytes()
                for path in objects.rglob("*") if path.is_file()}

    def invoke(operands, options=()):
        child = subprocess.run([*command, "-R", str(producer), "--json", *options, *map(str, operands)],
                               capture_output=True, text=True, encoding="utf-8", timeout=45)
        output = json.loads(child.stdout) if child.stdout else None
        return child, output

    def setup(operands):
        child, output = invoke(operands)
        if child.returncode:
            raise RuntimeError(f"GC fixture setup: {child.stderr}")
        return output

    def publish(root, ref, operation, expected="absent"):
        before = set(json.loads(metadata.read_bytes())["packs"]) if metadata.exists() else set()
        state = work / operation
        setup(["push", "origin", ref, "--source-id", ids[root].hex(), "--expected", expected,
               "--operation-id", operation, "--state", state])
        created = sorted(set(json.loads(metadata.read_bytes())["packs"]) - before)
        for index, digest in enumerate(created):
            aliases["packs/" + digest] = root + ":pack" + ("" if not index else ":extra-" + str(index))
        return state

    def observe(label, operands, fault=None, options=()):
        before = files()
        local_before = (producer / "data.mdb").read_bytes()
        count = len(trace.read_bytes().splitlines()) if trace.exists() else 0
        if fault:
            options = [*options, "--runtime-option", "fault=" + json.dumps(fault)]
        child, output = invoke(operands, options)
        after = files()
        operations = [json.loads(line)["op"] for line in trace.read_bytes().splitlines()[count:]] if trace.exists() else []
        status = child.stderr.strip().split(": ")[-1] if child.returncode == 1 else "usage" if child.returncode == 2 else "ok"
        result = output if isinstance(output, dict) else {}
        rows.append({"label": label, "phase": phase, "code": child.returncode, "status": status,
                     "canonical": not child.stdout or child.stdout == encoded(output).decode() + "\n",
                     "output": output is not None, "resultKeys": sorted(result),
                     "before": [{"key": aliases.get(key, key), "size": len(data)} for key, data in sorted(before.items()) if key != "metadata.json"],
                     "after": sorted(aliases.get(key, key) for key in after if key != "metadata.json"),
                     "removedKeys": sorted(aliases.get(key, key) for key in before.keys() - after.keys() if key != "metadata.json"),
                     "changedKeys": sorted(aliases.get(key, key) for key in before.keys() & after.keys() if key != "metadata.json" and before[key] != after[key]),
                     "addedKeys": sorted(aliases.get(key, key) for key in after.keys() - before.keys() if key != "metadata.json"),
                     "metadataPreserved": before.get("metadata.json") == after.get("metadata.json"),
                     "localPreserved": local_before == (producer / "data.mdb").read_bytes(), "operations": operations,
                     "deep": result.get("deep", False),
                     "targetMatches": result.get("target") == {"backend": "testcas", "directory": str(remote)},
                     "liveCount": result.get("live", {}).get("count", -1), "liveBytes": result.get("live", {}).get("bytes", -1),
                     "unreachableCount": result.get("unreachable", {}).get("count", -1), "unreachableBytes": result.get("unreachable", {}).get("bytes", -1),
                     "profile": result.get("profile", ""), "token": result.get("token") or "",
                     "etag": result.get("metadata_etag", "").encode("utf-8").hex(), "collectible": result.get("collectible", False),
                     "foreignKeys": result.get("foreign_keys", []), "foreignCount": result.get("foreign_count", -1),
                     "foreignTruncated": result.get("foreign_keys_truncated", False),
                     "heads": result.get("heads", -1), "tags": result.get("tags", -1), "receipts": result.get("receipts", -1),
                     "removed": result.get("removed", -1), "removedBytes": result.get("removed_bytes", -1)})
        return output

    inspect = ["gc", "--remote", "origin", "--inspect"]
    def collect(token, *, label, deep=False, **kwargs):
        return observe(label, ["gc", "--remote", "origin", "--expected", token, "--quiescent", *(["--deep"] if deep else [])], **kwargs)

    observe("missing-metadata", inspect)
    observe("filesystem-self-target", ["gc", "--remote", "local", "--inspect"])
    observe("unsupported-repository", ["gc", "--remote", "repository", "--inspect"])
    first = publish("base", "review", "first")
    publish("side", "retired", "historical")
    def orphans(count=3):
        for index in range(count):
            label = chr(ord("a") + index)
            data = ("unpublished packed GC object " + label).encode()
            key = "packs/" + sha256(data).hexdigest()
            (objects / key).write_bytes(data)
            aliases[key] = "orphan:" + label
    orphans()
    report = observe("inspect-initial", inspect)
    token = report["token"]
    deep_report = observe("inspect-deep", [*inspect, "--deep"])
    collect(token, label="depth-token-mismatch", deep=True)
    collect("0" * 64, label="stale-token")
    observe("missing-selection", ["gc", "--remote", "origin"])
    observe("missing-quiescence", ["gc", "--remote", "origin", "--expected", token])
    observe("missing-guard", ["gc", "--remote", "origin", "--quiescent"])
    observe("bad-token", ["gc", "--remote", "origin", "--expected", "ABC", "--quiescent"])
    observe("mixed-inspection", [*inspect, "--expected", token, "--quiescent"])
    observe("local-remote-flags", ["gc", "--inspect"])
    observe("local-deep-rejected", ["gc", "--deep"])
    observe("cache-rejected", inspect, options=["--pack-cache", str(work / "unused-cache")])
    observe("unsupported-old-adapter", inspect, options=["--runtime-option", "gc=false"])
    observe("unsupported-range", inspect, options=["--runtime-option", "get_range=false"])
    observe("timeout-before-inspection", inspect, fault="timeout", options=["--timeout", "0.1"])
    foreign = [objects / "notes.txt", objects / "pieces" / "old", objects / "manifests" / "old"]
    for path in foreign:
        path.parent.mkdir(exist_ok=True)
        path.write_bytes(b"foreign")
    observe("foreign-inspect", inspect)
    collect(token, label="foreign-refused")
    for path in foreign:
        path.unlink()
    side_key = next(key for key, alias in aliases.items() if alias == "side:pack")
    side = objects / side_key
    body = side.read_bytes()
    side.write_bytes(body[:-1] + bytes([body[-1] ^ 1]))
    collect(token, label="damaged-live-pack")
    side.write_bytes(body)
    side.unlink()
    collect(token, label="missing-live-pack")
    side.write_bytes(body)
    original_metadata = metadata.read_bytes()
    for scenario in ("index-sha", "index-offset", "missing-root"):
        broken = json.loads(original_metadata)
        digest = side_key.split("/")[1]
        descriptor = broken["packs"][digest]
        if scenario == "index-sha":
            descriptor["index_sha256"] = "0" * 64
        elif scenario == "index-offset":
            descriptor["index_offset"] -= 1
            descriptor["index_sha256"] = sha256(body[descriptor["index_offset"]:]).hexdigest()
        else:
            broken["heads"]["retired"] = "0" * 32
        metadata.write_bytes(encoded(broken))
        collect(token, label="bound-" + scenario)
        metadata.write_bytes(original_metadata)
    # Independent valid DMLK retains selected roots but omits one external parent.
    bad_rows = [row for row in frames if row[1] != ids["side"]]
    bad_body = encode_pack(bad_rows)
    digest = sha256(bad_body).hexdigest()
    _, _, offset, _, count, _ = FOOTER.unpack_from(bad_body, len(bad_body) - FOOTER.size)
    bad_key = "packs/" + digest
    (objects / bad_key).write_bytes(bad_body)
    aliases[bad_key] = "invalid:pack"
    broken = json.loads(original_metadata)
    del broken["packs"][side_key.split("/")[1]]
    broken["packs"][digest] = {"size": len(bad_body), "index_offset": offset,
                                "index_sha256": sha256(bad_body[offset:]).hexdigest(), "records": count}
    broken["heads"]["retired"] = ids["merge"].hex()
    metadata.write_bytes(encoded(broken))
    phase = "broken"
    observe("shallow-not-closure", inspect)
    collect(token, label="deep-missing-parent", deep=True)
    phase = "initial"
    metadata.write_bytes(original_metadata)
    (objects / bad_key).unlink()
    for scenario in ("duplicate", "reversed", "empty-truncated", "repeated-cursor", "bad-size", "cross-page-duplicate"):
        collect(token, label="pagination-" + scenario, fault="gc-list-" + scenario)
    observe("escaping-inspect", inspect, fault="gc-list-escaping")
    collect(token, label="escaping-refused", fault="gc-list-escaping")
    original = metadata.read_bytes()
    drifted = json.loads(original)
    drifted["receipt_ttl_seconds"] = (1 << 64) - 1
    metadata.write_bytes(encoded(drifted))
    collect(token, label="metadata-drift")
    metadata.write_bytes(original)
    metadata.unlink()
    collect(token, label="metadata-disappeared")
    metadata.write_bytes(original)
    collect(token, label="drift-during-scan", fault="gc-etag-drift")
    metadata.write_bytes(original)
    collect(token, label="disappear-during-scan", fault="gc-metadata-disappear")
    metadata.write_bytes(original)
    setup(["ref", "delete", "--remote", "origin", "retired", "--expected", ids["side"].hex()])
    phase = "catalogued"
    observe("catalog-retains-deleted-head", inspect)
    collect(token, label="head-change-stale-token")
    receipt = setup(["receipt", "inspect", "historical", "--remote", "origin"])
    setup(["receipt", "prune", "historical", "--remote", "origin", "--expected", receipt["token"]])
    phase = "pruned"
    observe("receipt-prune-keeps-catalog", inspect)
    # Fixture simulates a later catalog replacement, not an M05 implementation.
    value = json.loads(metadata.read_bytes())
    del value["packs"][side_key.split("/")[1]]
    metadata.write_bytes(encoded(value))
    phase = "released"
    report = observe("catalog-release", inspect)
    collect(report["token"], label="delete-denied", fault="gc-delete-denied")
    collect(report["token"], label="drift-after-first-delete", fault="gc-delete-drift")
    report = observe("drift-reinspection", inspect)
    collect(report["token"], label="partial-sweep", fault="gc-delete-partial")
    report = observe("partial-reinspection", inspect)
    collect(report["token"], label="collect-remainder")
    phase = "collected"
    report = observe("post-collection", inspect)
    collect(report["token"], label="empty-noop")
    observe("historical-lookup", ["lookup", "--state", first])
    publish("merge", "review", "advance", ids["base"].hex())
    phase = "updated"
    observe("updated-shared-history", inspect)
    receipt = setup(["receipt", "inspect", "first", "--remote", "origin"])
    setup(["receipt", "prune", "first", "--remote", "origin", "--expected", receipt["token"]])
    phase = "pruned-base"
    report = observe("catalog-survives-prune", inspect)
    collect(report["token"], label="collect-keeps-catalog")
    phase = "finished"
    orphans(2)
    report = observe("inspect-before-unknown", inspect)
    collect(report["token"], label="ambiguous-sweep", fault="gc-delete-unknown")
    report = observe("ambiguous-reinspection", inspect)
    collect(report["token"], label="empty-after-unknown")
    orphans(2)
    report = observe("inspect-before-close-loss", inspect)
    collect(report["token"], label="close-loss", fault="close-nonzero")
    observe("close-loss-reinspection", inspect)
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
    with TemporaryDirectory(prefix="dml-cas-gc-workflow-") as temporary:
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
            rows = workflow(work, args)
        finally:
            os.environ.clear()
            os.environ.update(env)
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], observations, verdicts)
    print(f"Explicit packed CAS GC: {len(rows)} CLI observations accepted by Quint")


if __name__ == "__main__":
    main()

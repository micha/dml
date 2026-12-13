"""Observe explicit CAS GC through real CLI/executable sessions; Quint judges it."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import remotes
from daggerml._incremental_files import Manifest, capture
from daggerml._sync_files import Files, MAP_SIZE, SyncError, encoded
from fixture_streams import HEADER
from run_cli_workflow import repo, seed
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


def selected_manifest(state):
    # Preflight caches other published manifests too. Directory order is never
    # selection authority (and differs across operating systems/filesystems).
    intent = json.loads((state / "intent.json").read_bytes())
    digest = intent["manifest_sha256"]
    manifest = Manifest(state / "data" / "manifests" / digest, digest)
    manifest.check_intent(intent)
    return manifest


def manifest_selection_controls(work):
    """Observer regression using two real, native-captured valid manifests."""
    with TemporaryDirectory(prefix="manifest-selection-", dir=work) as temporary:
        directory = Path(temporary).resolve(strict=True)
        producer, state = directory / "producer", directory / "state"
        ids, _ = seed(producer)
        files = Files(state / "data")
        historical = capture(producer, ids["base"], files, MAP_SIZE)
        selected = capture(producer, ids["side"], files, MAP_SIZE)
        from operation_fixtures import scalar, selection, alter_scalar
        intent = scalar("push", {"backend": "plugin", "label": "observer"}, "head", "review",
                        None, selection(selected), operation_id="observer")
        (state / "intent.json").write_bytes(encoded(intent))
        assert historical.digest != selected.digest and historical.root != selected.root
        # Both orderings are explicit, including the historical-first ordering
        # that exposed the original observer bug in Linux and Windows CI.
        for ordering in ((historical.path, selected.path), (selected.path, historical.path)):
            with patch.object(Path, "iterdir", lambda _path, rows=ordering: iter(rows)):
                actual = selected_manifest(state)
                assert (actual.digest, actual.root) == (selected.digest, selected.root)
        original = selected.path.read_bytes()
        selected.path.write_bytes(historical.path.read_bytes())
        try:
            selected_manifest(state)
        except SyncError as error:
            assert error.status == "integrity_error", error
        else:
            raise AssertionError("observer accepted wrong bytes under the selected manifest digest")
        selected.path.write_bytes(original)
        (state / "intent.json").write_bytes(encoded(alter_scalar(intent, root=historical.root)))
        try:
            selected_manifest(state)
        except SyncError as error:
            assert error.status == "integrity_error", error
        else:
            raise AssertionError("observer accepted a manifest with the wrong sealed root")
    print("observer manifest selection: historical-first/reversed cache and wrong-byte/root controls passed")


def workflow(work, args):
    producer, remote = work / "producer", work / "remote"
    ids, _ = seed(producer)
    target = {"directory": str(remote)}
    with repo(producer) as handle:
        remotes.add_remote(handle, b"origin", b"testcas", target)
        remotes.add_remote(handle, b"local", b"filesystem", {"repository": str(producer)})
        remotes.add_remote(handle, b"repository", b"testrepo", {"directory": str(work / "repository")})
    command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]
    objects, trace = remote / "objects", remote / "trace.jsonl"
    metadata = objects / "metadata.json"
    aliases = {"metadata.json": "metadata"}
    rows = []
    phase = "initial"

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
        state = work / operation
        setup(["push", "origin", ref, "--source-id", ids[root].hex(), "--expected", expected,
               "--operation-id", operation, "--state", state])
        manifest = selected_manifest(state)
        aliases[f"manifests/{manifest.digest}"] = root + ":manifest"
        for kind, _identifier, digest, _size in manifest.records():
            aliases.setdefault("pieces/" + digest, root + ":" + str(kind))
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
        row = {"label": label, "phase": phase, "code": child.returncode, "status": status,
               "canonical": not child.stdout or child.stdout == encoded(output).decode() + "\n",
               "output": output is not None, "resultKeys": sorted(result),
               "before": [{"key": aliases.get(key, key), "size": len(data)} for key, data in sorted(before.items()) if key != "metadata.json"],
               "after": sorted(aliases.get(key, key) for key in after if key != "metadata.json"),
               "removedKeys": sorted(aliases.get(key, key) for key in before.keys() - after.keys() if key != "metadata.json"),
               "changedKeys": sorted(aliases.get(key, key) for key in before.keys() & after.keys() if key != "metadata.json" and before[key] != after[key]),
               "addedKeys": sorted(aliases.get(key, key) for key in after.keys() - before.keys() if key != "metadata.json"),
               "metadataPreserved": before.get("metadata.json") == after.get("metadata.json"),
               "localPreserved": local_before == (producer / "data.mdb").read_bytes(),
               "operations": operations,
               "liveCount": result.get("live", {}).get("count", -1), "liveBytes": result.get("live", {}).get("bytes", -1),
               "unreachableCount": result.get("unreachable", {}).get("count", -1), "unreachableBytes": result.get("unreachable", {}).get("bytes", -1),
               "profile": result.get("profile", ""), "token": result.get("token") or "",
               "etag": result.get("metadata_etag", "").encode("utf-8").hex(), "collectible": result.get("collectible", False),
               "foreignKeys": result.get("foreign_keys", []), "foreignCount": result.get("foreign_count", -1),
               "foreignTruncated": result.get("foreign_keys_truncated", False),
               "heads": result.get("heads", -1), "tags": result.get("tags", -1),
               "receipts": result.get("receipts", -1),
               "removed": result.get("removed", -1), "removedBytes": result.get("removed_bytes", -1)}
        rows.append(row)
        return output

    inspect = ["gc", "--remote", "origin", "--inspect"]
    def collect(token, **kwargs):
        return observe(kwargs.pop("label"), ["gc", "--remote", "origin", "--expected", token, "--quiescent"], **kwargs)

    observe("missing-metadata", inspect)
    # Native filesystem maintenance is supported, but this definition points at
    # the caller's own physical repository and must reject before inspection.
    observe("filesystem-self-target", ["gc", "--remote", "local", "--inspect"])
    observe("unsupported-repository", ["gc", "--remote", "repository", "--inspect"])
    first = publish("base", "review", "first")
    publish("side", "retired", "historical")
    def orphans():
        for kind, label in (("manifests", "manifest"), ("pieces", "piece")):
            data = ("unpublished orphan " + label).encode()
            key = kind + "/" + sha256(data).hexdigest()
            (objects / key).write_bytes(data)
            aliases[key] = "orphan:" + label
    orphans()
    report = observe("inspect-initial", inspect)
    token = report["token"]
    collect("0" * 64, label="stale-token")
    observe("missing-selection", ["gc", "--remote", "origin"])
    observe("missing-quiescence", ["gc", "--remote", "origin", "--expected", token])
    observe("missing-guard", ["gc", "--remote", "origin", "--quiescent"])
    observe("bad-token", ["gc", "--remote", "origin", "--expected", "ABC", "--quiescent"])
    observe("mixed-inspection", [*inspect, "--expected", token, "--quiescent"])
    observe("local-remote-flags", ["gc", "--inspect"])
    observe("cache-rejected", inspect, options=["--manifest-cache", str(work / "unused-cache")])
    observe("unsupported-old-adapter", inspect, options=["--runtime-option", "gc=false"])
    foreign = [objects / "notes.txt", objects / "pieces" / "ABC"]
    for path in foreign:
        path.write_bytes(b"foreign")
    observe("foreign-inspect", inspect)
    collect(token, label="foreign-refused")
    for path in foreign:
        path.unlink()
    piece = next(path for path in (objects / "pieces").iterdir() if aliases[path.relative_to(objects).as_posix()] == "side:2")
    data = piece.read_bytes()
    piece.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    collect(token, label="damaged-live-piece")
    piece.write_bytes(data)
    piece.unlink()
    collect(token, label="missing-live-piece")
    piece.write_bytes(data)
    manifest = next(path for path in (objects / "manifests").iterdir() if aliases[path.relative_to(objects).as_posix()] == "side:manifest")
    data = manifest.read_bytes()
    manifest.write_bytes(data[:-1] + b"X")
    collect(token, label="damaged-live-manifest")
    manifest.write_bytes(data)
    original_metadata = metadata.read_bytes()
    original_manifest = data
    for scenario in ("wrong-stream", "wrong-root", "missing-dependency"):
        lines = original_manifest.splitlines()
        header, root, entries = lines[0].split(), lines[1], lines[2:]
        if scenario == "wrong-root":
            root = b"root " + ids["base"].hex().encode()
        if scenario == "missing-dependency":
            entries = [line for line in entries if not line.startswith(b"2 ")]
        total = HEADER.size + 16 + sum(int(line.split()[3]) for line in entries)
        header[3:5] = [str(len(entries)).encode(), str(total).encode()]
        stream_hash = sha256(HEADER.pack(b"DMLL", 1, 1, 0, len(entries)) + bytes.fromhex(root[5:].decode()))
        for line in entries:
            stream_hash.update((objects / "pieces" / line.split()[2].decode()).read_bytes())
        header[5] = b"0" * 64 if scenario == "wrong-stream" else stream_hash.hexdigest().encode()
        damaged = b" ".join(header) + b"\n" + root + b"\n" + b"\n".join(entries) + b"\n"
        digest = sha256(damaged).hexdigest()
        path = objects / "manifests" / digest
        path.write_bytes(damaged)
        aliases["manifests/" + digest] = "invalid:manifest"
        state = json.loads(original_metadata)
        state["heads"]["retired"] = {"ref_kind": "head", "root": root[5:].decode(),
                                     "stream_sha256": header[5].decode(), "manifest_sha256": digest}
        metadata.write_bytes(encoded(state))
        collect(token, label="digest-valid-" + scenario)
        metadata.write_bytes(original_metadata)
        path.unlink()
    for scenario in ("duplicate", "reversed", "empty-truncated", "repeated-cursor", "bad-size", "cross-page-duplicate"):
        collect(token, label="pagination-" + scenario, fault="gc-list-" + scenario)
    observe("escaping-inspect", inspect, fault="gc-list-escaping")
    collect(token, label="escaping-refused", fault="gc-list-escaping")
    data = metadata.read_bytes()
    # Independently encode valid changed metadata: whitespace drift would now
    # test canonical-JSON damage, not the original metadata/ETag guard. This
    # allowed policy is beyond every fixture epoch and cannot expire receipts.
    drifted = json.loads(data)
    drifted["receipt_ttl_seconds"] = (1 << 64) - 1
    metadata.write_bytes(json.dumps(drifted, sort_keys=True, separators=(",", ":"),
                                   ensure_ascii=True, allow_nan=False).encode("ascii"))
    collect(token, label="metadata-drift")
    metadata.write_bytes(data)
    metadata.unlink()
    collect(token, label="metadata-disappeared")
    metadata.write_bytes(data)
    collect(token, label="drift-during-scan", fault="gc-etag-drift")
    metadata.write_bytes(data)
    collect(token, label="disappear-during-scan", fault="gc-metadata-disappear")
    metadata.write_bytes(data)
    setup(["ref", "delete", "--remote", "origin", "retired", "--expected", ids["side"].hex()])
    phase = "pinned"
    report = observe("receipt-pins-deleted-head", inspect)
    # The old inspection is invalidated even though its live set is unchanged.
    collect(token, label="head-change-stale-token")
    receipt = setup(["receipt", "inspect", "historical", "--remote", "origin"])
    setup(["receipt", "prune", "historical", "--remote", "origin", "--expected", receipt["token"]])
    phase = "released"
    report = observe("receipt-prune-releases", inspect)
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
    report = observe("live-shared-pieces-survive-prune", inspect)
    collect(report["token"], label="collect-old-manifest")
    phase = "finished"
    orphans()
    report = observe("inspect-before-unknown", inspect)
    collect(report["token"], label="ambiguous-sweep", fault="gc-delete-unknown")
    report = observe("ambiguous-reinspection", inspect)
    collect(report["token"], label="empty-after-unknown")
    orphans()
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
    with TemporaryDirectory(prefix="dml-cas-gc-workflow-") as tmp:
        work = Path(tmp).resolve(strict=True)
        executables = work / "bin"
        executables.mkdir()
        for name in ("testcas", "testrepo"):
            shutil.copy2(getattr(args, name + "_exe"), executables / ("dml-remote-" + name + (".exe" if os.name == "nt" else "")))
        env = dict(os.environ)
        os.environ.update(PATH=str(executables) + os.pathsep + env["PATH"],
                          DML_TEST_ADAPTER_PYTHON=sys.executable,
                          DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()))
        try:
            manifest_selection_controls(work)
            rows = workflow(work, args)
        finally:
            os.environ.clear()
            os.environ.update(env)
        observations = [{"attempts": rows}]
        if args.evidence:
            args.evidence.write_text(json.dumps(observations, indent=2) + "\n")
        verdicts = evaluate(quint_command(args), args.rules.absolute(), work, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in rows]], observations, verdicts)
    print(f"explicit CAS GC: {len(rows)} CLI observations accepted by Quint")


if __name__ == "__main__":
    main()

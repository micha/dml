"""Installed S3 black-box adapter conformance against test-only loopback HTTP.

Run with a daggerml consumer interpreter; --s3-adapter selects a separately
installed S3 adapter (and its own interpreter). Both package installations stay
unmodified. An optional external loopback service must already contain the
fixture bucket. This supplements, not replaces, real AWS/IAM/TLS validation.
"""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from uuid import uuid4

from s3_loopback_support import (BUCKET, REGION, s3_adapter_environment, s3_server,
                                 wire_snapshot)
from operation_fixtures import scalar, receipt


def head_delete_faults(work, server, environment, runner):
    """Real installed client+SDK: one original conditional PUT, never DELETE.

    Fixture-owned metadata intentionally references unavailable payload. The
    adapter is unmodified and the HTTP service's existing fault hooks are used.
    """
    def encoded(value):
        return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")
    observations = []
    for fault in (None, "conflict", "unrelated", "lost_ack"):
        target = {"bucket": BUCKET, "region": REGION, "prefix": "head-delete/" + uuid4().hex}
        root = "1" * 32
        pointer = {"root": root, "manifest_sha256": "a" * 64, "stream_sha256": "b" * 64}
        intent = scalar("push", {"backend": "s3", **target}, "head", "review", None, pointer, operation_id="retained")
        state = {"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256", "version": 1,
                 "heads": {"review": {"ref_kind": "head", **pointer}, "other": {"ref_kind": "head", **pointer}},
                 "tags": {}, "receipts": {"retained": receipt(intent, 100)}}
        path = server.objects / target["prefix"] / "metadata.json"
        path.parent.mkdir(parents=True)
        original = encoded(state)
        path.write_bytes(original)
        start = len(wire_snapshot(server))
        with server.lock:
            server.fault = fault
        request = {"operation": "delete_head", "backend": "s3", "target": target,
                   "runtime_options": {}, "timeout": 60, "ref": "review", "expected": root,
                   "metadata_only": True}
        completed = subprocess.run([sys.executable, "-EB", str(runner), "--_worker", encoded(request).decode()],
                                   env=environment, capture_output=True, text=True, timeout=90)
        if completed.returncode:
            raise RuntimeError("S3 head-delete worker failed: " + completed.stderr)
        observed = json.loads(completed.stdout)
        expected_status = ("outcome_unknown" if fault == "lost_ack" else "conflict" if fault else "ok")
        assert observed["status"] == expected_status and observed["reaped"], observed
        expected = json.loads(original)
        if fault in (None, "lost_ack"):
            del expected["heads"]["review"]
        elif fault == "unrelated":
            expected["heads"]["unrelated"] = expected["heads"]["review"]
        assert encoded(json.loads(path.read_bytes())) == encoded(expected), (fault, observed)
        wire = wire_snapshot(server, start)
        puts = [row for row in wire if row["method"] == "PUT"]
        assert len(puts) == 1 and puts[0]["if_match"] == '"' + sha256(original).hexdigest() + '"', wire
        assert puts[0]["if_none"] is None, wire
        assert all(row["method"] in ("GET", "PUT") and row["key"] == target["prefix"] + "/metadata.json"
                   and row.get("sigv4_valid") for row in wire), wire
        assert sorted(child.name for child in path.parent.iterdir()) == ["metadata.json"]
        observations.append({"fault": fault, **observed, "wire": wire})
    (work / "head-delete-faults.json").write_text(json.dumps(observations, indent=2) + "\n")
    print("S3 guarded head deletion: success/conflict/concurrent unrelated writer/lost ACK passed", flush=True)


def gc_faults(work, server, environment, runner):
    """Real installed client+SDK listing and one-key DELETE failure boundaries."""
    def encoded(value):
        return json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii")
    observations = []
    for fault in (None, "gc-list-denied", "gc-delete-denied", "gc-delete-lost-ack", "foreign-percent"):
        target = {"bucket": BUCKET, "region": REGION, "prefix": "gc-faults/" + uuid4().hex}
        directory = server.objects / target["prefix"]
        directory.mkdir(parents=True)
        metadata = {"profile": "dml-cas-typed-refs-v1", "inventory_scope": "typed-sha256", "version": 1,
                    "heads": {}, "tags": {}, "receipts": {}}
        original = encoded(metadata)
        (directory / "metadata.json").write_bytes(original)
        orphan = "pieces/" + sha256(b"orphan").hexdigest()
        (directory / "pieces").mkdir()
        (directory / orphan).write_bytes(b"orphan")
        foreign = ["pieces%2F" + "a" * 64, "foreign%252Fname"]
        if fault == "foreign-percent":
            for key in foreign:
                (directory / key).write_bytes(b"foreign")
            neighbor = server.objects / (target["prefix"] + "-neighbor") / "keep"
            neighbor.parent.mkdir()
            neighbor.write_bytes(b"adjacent prefix")
        def worker(operation, **fields):
            request = {"operation": operation, "backend": "s3", "target": target,
                       "runtime_options": {}, "timeout": 60, **fields}
            completed = subprocess.run([sys.executable, "-EB", str(runner), "--_worker", encoded(request).decode()],
                                       env=environment, capture_output=True, text=True, timeout=90)
            if completed.returncode:
                raise RuntimeError("S3 GC worker failed: " + completed.stderr)
            row = json.loads(completed.stdout)
            assert row["reaped"], row
            return row
        initial = worker("gc_inspect")
        assert initial["status"] == "ok" and initial["value"]["unreachable"] == {"count": 1, "bytes": 6}, initial
        if fault == "foreign-percent":
            assert initial["value"]["foreign_keys"] == sorted(foreign), initial
            assert initial["value"]["collectible"] is False and initial["value"]["token"] is None, initial
        start = len(wire_snapshot(server))
        with server.lock:
            server.fault = None if fault == "foreign-percent" else fault
        observed = (worker("gc_inspect") if fault == "gc-list-denied" else
                    worker("gc_collect", expected=initial["value"]["token"] or "0" * 64, quiescent=True))
        expected_status = {None: "ok", "gc-list-denied": "transport_error", "gc-delete-denied": "write_rejected",
                           "gc-delete-lost-ack": "outcome_unknown", "foreign-percent": "invalid_state"}[fault]
        assert observed["status"] == expected_status, observed
        assert (directory / "metadata.json").read_bytes() == original
        assert (directory / orphan).exists() == (fault in ("gc-list-denied", "gc-delete-denied", "foreign-percent"))
        if fault == "foreign-percent":
            assert all((directory / key).read_bytes() == b"foreign" for key in foreign)
            assert neighbor.read_bytes() == b"adjacent prefix"
        wire = wire_snapshot(server, start)
        deletes = [row for row in wire if row["method"] == "DELETE"]
        assert len(deletes) == (0 if fault in ("gc-list-denied", "foreign-percent") else 1), wire
        assert all(row["key"] == target["prefix"] + "/" + orphan for row in deletes), wire
        assert all(row["method"] in ("GET", "DELETE") and row.get("sigv4_valid") for row in wire), wire
        assert worker("gc_inspect")["status"] == "ok"
        observations.append({"fault": fault, **observed, "wire": wire})
    (work / "gc-faults.json").write_text(json.dumps(observations, indent=2) + "\n")
    print("S3 explicit GC: success/list denied/delete denied/lost DELETE ACK/literal-percent foreign keys passed", flush=True)


def exercise(work, adapter, *, server=None, endpoint_url=None):
    runner = Path(__file__).with_name("check_remote_adapter.py").resolve()
    with s3_adapter_environment(work, server, adapter=adapter, endpoint_url=endpoint_url) as environment:
        failures = []
        for separate in (True, False):
            label = "two-target" if separate else "single-target"
            target = {"bucket": BUCKET, "region": REGION,
                      "prefix": "black-box/" + uuid4().hex + "/" + label}
            command = [sys.executable, "-EB", str(runner), "--backend", "s3", "--mode", "cas-store",
                       "--target-json", json.dumps(target),
                       "--runtime-option", "head_workers=4", "--alt-runtime-option", "head_workers=2",
                       "--timeout", "60", "--json", "--report", str(work / (label + ".json"))]
            if separate:
                command += ["--wire-target-json", json.dumps({**target, "prefix": target["prefix"] + "-wire"})]
            env = {**os.environ, **environment}
            env.pop("PYTHONPATH", None)
            completed = subprocess.run(command, env=env, capture_output=True, text=True, timeout=300)
            (work / (label + ".stdout")).write_text(completed.stdout)
            (work / (label + ".stderr")).write_text(completed.stderr)
            print(f"S3 {label}: exit {completed.returncode}\n{completed.stdout}", flush=True)
            if completed.returncode:
                failures.append(f"S3 {label}: {completed.stderr or completed.stdout}")
                continue
            report = json.loads((work / (label + ".json")).read_text())
            if not report["ok"]:
                failures.append(f"S3 {label}: report rejected")
            checks = {row["name"]: row["status"] for row in report["checks"]}
            if checks.get("client.guarded-head-delete") != "passed":
                failures.append(f"S3 {label}: guarded head deletion not exercised")
            if checks.get("client.guarded-cas-gc") != "passed" or checks.get("wire.cas.explicit-gc-io") != "passed":
                failures.append(f"S3 {label}: guarded GC not exercised")
        if server is not None:
            public = Path(__file__).with_name("public_sync_driver_smoke.py").resolve()
            target = {"bucket": BUCKET, "region": REGION, "prefix": "m23-public/" + uuid4().hex}
            start = len(wire_snapshot(server))
            checked = subprocess.run([sys.executable, "-EB", str(public), str(work / "public-sync"),
                                      "--backend", "s3", "--target-json", json.dumps(target)],
                                     env=env, capture_output=True, text=True, timeout=300)
            (work / "public-sync.stdout").write_text(checked.stdout)
            (work / "public-sync.stderr").write_text(checked.stderr)
            if checked.returncode:
                raise RuntimeError("installed public SDK synchronization failed: " + checked.stderr)
            report = json.loads((work / "public-sync/result.json").read_text())
            assert report["ok"] and len(report["checks"]) == 10, report
            wire = wire_snapshot(server, start)
            assert wire and all(row["method"] in ("GET", "HEAD", "PUT") and row.get("sigv4_valid")
                                and "list-type" not in row.get("query", {}) for row in wire), wire
            (work / "public-sync-wire.json").write_text(json.dumps(wire, indent=2) + "\n")
            print("Installed public Python SDK synchronization: 10 single/batch/recovery checks passed", flush=True)
            head_delete_faults(work, server, env, runner)
            gc_faults(work, server, env, runner)
            wire = wire_snapshot(server)
            if not wire or not all(row.get("sigv4_valid") for row in wire):
                raise RuntimeError("loopback did not observe only authenticated SDK requests")
            if not all(row["method"] in ("GET", "HEAD", "PUT", "DELETE") for row in wire):
                raise RuntimeError("unexpected S3 operation")
            if not all(re.search(r"/(?:pieces|manifests)/[0-9a-f]{64}$", row["key"])
                       for row in wire if row["method"] == "DELETE"):
                raise RuntimeError("GC deleted metadata/foreign object")
            if not all(row["if_none"] == "*" and row["if_match"] is None
                       for row in wire if row["method"] == "PUT" and not row["key"].endswith("/metadata.json")):
                raise RuntimeError("immutable S3 object was not create-only")
            print(json.dumps({"loopback_requests": len(wire),
                              "request_body_bytes": sum(row["request_body_bytes"] for row in wire),
                              "response_body_bytes": sum(row["response_body_bytes"] for row in wire)}), flush=True)
        if failures:
            raise RuntimeError("\n".join(failures))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--s3-adapter", type=Path, help="installed dml-remote-s3 console script")
    parser.add_argument("--s3-endpoint-url", help="also check external loopback HTTP service (e.g. Floci)")
    parser.add_argument("--work", type=Path, help="retain reports and loopback wire evidence in a new directory")
    args = parser.parse_args()
    if args.s3_adapter:
        args.s3_adapter = args.s3_adapter.absolute()

    def run(work):
        loopback = work / "loopback"
        loopback.mkdir()
        with s3_server(loopback) as server:
            exercise(loopback, args.s3_adapter, server=server)
        if args.s3_endpoint_url:
            external = work / "external"
            external.mkdir()
            exercise(external, args.s3_adapter, endpoint_url=args.s3_endpoint_url)
        else:
            print("External S3 service/Floci: not run (pass --s3-endpoint-url)", flush=True)

    if args.work:
        args.work = args.work.absolute()
        args.work.mkdir(parents=True, exist_ok=False)
        run(args.work)
    else:
        with TemporaryDirectory(prefix="dml-s3-black-box-") as temporary:
            run(Path(temporary).resolve(strict=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

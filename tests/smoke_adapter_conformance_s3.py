"""Installed S3 black-box adapter conformance against test-only loopback HTTP.

Run with a daggerml consumer interpreter; --s3-adapter selects a separately
installed S3 adapter (and its own interpreter). Both package installations stay
unmodified. An optional external loopback service must already contain the
fixture bucket. This supplements, not replaces, real AWS/IAM/TLS validation.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from uuid import uuid4

from s3_loopback_support import (BUCKET, REGION, s3_adapter_environment, s3_server,
                                 wire_snapshot)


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
        if server is not None:
            wire = wire_snapshot(server)
            if not wire or not all(row.get("sigv4_valid") for row in wire):
                raise RuntimeError("loopback did not observe only authenticated SDK requests")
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
            run(Path(temporary))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

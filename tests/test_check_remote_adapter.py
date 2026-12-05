"""Negative controls: the public black-box runner must reject broken adapters."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import patch

from check_remote_adapter import Wire


def cleanup_order():
    """Portable regression for Windows HANDLE release before staging cleanup."""
    events = []
    fake = Wire.__new__(Wire)
    fake.closed = False
    fake.process = SimpleNamespace(
        poll=lambda: None, kill=lambda: events.append("kill"),
        wait=lambda: events.append("wait"),
        _handle=SimpleNamespace(Close=lambda: events.append("handle")),
        stdin=SimpleNamespace(close=lambda: events.append("stdin")),
        stdout=SimpleNamespace(close=lambda: events.append("stdout")))
    fake.timer = SimpleNamespace(cancel=lambda: events.append("cancel"),
                                 join=lambda: events.append("join"))
    with patch("check_remote_adapter.os.name", "nt"):
        fake.cleanup()
        fake.cleanup()  # Idempotent, including HANDLE release.
    assert events == ["cancel", "kill", "wait", "join", "handle", "stdin", "stdout"], events
    print("cleanup HANDLE release order: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    args = parser.parse_args()
    cleanup_order()
    failures = {"noncanonical": "noncanonical reply", "noise": "JSONDecodeError",
                "duplicate": "duplicate JSON member", "lying-head": "head checksum",
                "immutable-overwrite": "immutable existing key", "reversed-batch": "head_batch order/length",
                "short-batch": "head_batch order/length", "close-eof": "truncated/oversized reply",
                "close-noise": "stdout noise after close",
                "close-nonzero": "nonzero close exit", "runtime-identity": "runtime-dependent identity",
                "broken-cas": "absent nonnull expectation"}
    with TemporaryDirectory(prefix="dml-conformance-controls-") as temporary:
        env = dict(os.environ, DML_TEST_ADAPTER_PYTHON=sys.executable,
                   DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()))
        for fault, diagnostic in failures.items():
            target = Path(temporary) / fault
            child = subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("check_remote_adapter.py")),
                                    "--executable", str(args.testcas_exe.absolute()), "--backend", "testcas",
                                    "--target-json", json.dumps({"directory": str(target)}),
                                    "--runtime-option", "fault=" + json.dumps(fault),
                                    "--runtime-option", 'session_secret="first"',
                                    "--alt-runtime-option", "fault=" + json.dumps(fault),
                                    "--alt-runtime-option", 'session_secret="second"', "--timeout", "10", "--json"],
                                   env=env, capture_output=True, timeout=30)
            assert child.returncode != 0, (fault, "runner accepted broken adapter", child.stdout)
            report = json.loads(child.stdout)
            assert report["ok"] is False and diagnostic in report.get("error", ""), (fault, report, child.stderr)
            print("rejected:", fault)
    print(f"black-box runner negative controls: {len(failures)} passed")


if __name__ == "__main__":
    main()

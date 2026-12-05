"""Negative controls: the public black-box runner must reject broken adapters."""
import argparse
from contextlib import contextmanager, redirect_stdout
from io import StringIO
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import Mock, patch

from check_remote_adapter import Wire, remove_staged_executable
import check_remote_adapter as checker


def cleanup_order():
    """Portable regression for Windows HANDLE release before staging cleanup."""
    events = []
    fake = Wire.__new__(Wire)
    fake.closed, fake.timed_out = False, False
    fake.runner = SimpleNamespace(report={"wire_children": []})
    handle = SimpleNamespace(closed=False)
    def release():
        events.append("handle")
        handle.closed = True
    handle.Close = release
    fake.process = SimpleNamespace(
        pid=123, returncode=0, poll=lambda: None, kill=lambda: events.append("kill"),
        wait=lambda: events.append("wait"), _handle=handle,
        stdin=SimpleNamespace(close=lambda: events.append("stdin")),
        stdout=SimpleNamespace(close=lambda: events.append("stdout")))
    fake.timer = SimpleNamespace(cancel=lambda: events.append("cancel"),
                                 join=lambda: events.append("join"))
    with patch("check_remote_adapter.os.name", "nt"):
        fake.cleanup()
        fake.cleanup()  # Idempotent, including HANDLE release.
    assert events == ["cancel", "kill", "wait", "join", "handle", "stdin", "stdout"], events
    assert fake.runner.report["wire_children"] == [{"pid": 123, "returncode": 0,
                                                   "timed_out": False, "handle_released": True}]
    print("cleanup HANDLE release order: passed")


def staged_cleanup_retry():
    path = SimpleNamespace(unlink=Mock(side_effect=[PermissionError("sharing"), PermissionError("sharing"), None]))
    with patch("check_remote_adapter.time.monotonic", side_effect=[0, 0.1, 0.2]), \
            patch("check_remote_adapter.time.sleep") as sleep:
        remove_staged_executable(path)
    assert path.unlink.call_count == 3 and sleep.call_count == 2
    path.unlink = Mock(side_effect=PermissionError("persistent lock"))
    with patch("check_remote_adapter.time.monotonic", side_effect=[0, 2]):
        try:
            remove_staged_executable(path)
        except PermissionError as error:
            assert str(error) == "persistent lock"
        else:
            raise AssertionError("persistent executable lock was suppressed")
    path.unlink = Mock(side_effect=OSError("not a sharing violation"))
    with patch("check_remote_adapter.time.sleep") as sleep:
        try:
            remove_staged_executable(path)
        except OSError as error:
            assert str(error) == "not a sharing violation"
        else:
            raise AssertionError("non-PermissionError was suppressed")
        sleep.assert_not_called()
    print("bounded staged executable cleanup retry: passed")


def final_cleanup_failure():
    @contextmanager
    def failing_stage(*_args):
        yield dict(os.environ), "unused", {}
        raise PermissionError("persistent final cleanup lock")
    output = StringIO()
    with patch.object(checker, "staged", failing_stage), \
            patch.object(checker.Runner, "layer_a"), patch.object(checker.Runner, "layer_b"), \
            redirect_stdout(output):
        status = checker.main(["--backend", "testcas", "--target-json", "{}", "--json"])
    report = json.loads(output.getvalue())
    assert status == 1 and not report["ok"] and "persistent final cleanup lock" in report["error"], report
    print("final cleanup failure cannot report success: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    args = parser.parse_args()
    cleanup_order()
    staged_cleanup_retry()
    final_cleanup_failure()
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
            if os.name == "nt":
                children = report["wire_children"]
                assert children and all(row["returncode"] is not None and row["handle_released"]
                                        and not row["timed_out"] for row in children), report
                if fault == "close-eof":
                    assert len(children) == 1, report  # No session retry can hide the missing close reply.
                assert report["staging_cleanup"]["removed"], report
                print(json.dumps({"fault": fault, "original_error": report["error"],
                                  "all_reaped_handles_released": True, "deadline_expired": False,
                                  "wire_children": children, "staging_cleanup": report["staging_cleanup"]}, sort_keys=True))
            print("rejected:", fault)
    print(f"black-box runner negative controls: {len(failures)} passed")


if __name__ == "__main__":
    main()

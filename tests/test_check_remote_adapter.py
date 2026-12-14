"""Negative controls: the public black-box runner must reject broken adapters."""
import argparse
from contextlib import contextmanager, redirect_stdout
from io import BytesIO, StringIO
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from tempfile import TemporaryDirectory
from types import SimpleNamespace
from unittest.mock import Mock, patch

from check_remote_adapter import Wire, remove_staged_executable
import check_remote_adapter as checker
from process_watchdog import supervised_run


def capability_feature_controls():
    """Independent schemas require current declarations, not optional privileges."""
    mandatory = ["has_batch", "list_heads", "push_receipts", "atomic_batch"]
    repository = {"protocol": checker.PROTOCOL, "mode": "repository", "identity": "1" * 64,
                  "limits": {"piece_max": (16 << 20) + 24, "manifest_max": 2 << 30,
                             "count_max": 16777216, "total_max": 1 << 40, "batch_max": 256},
                  "features": mandatory, "ref_kinds": ["head", "tag"]}
    checker.capabilities(repository, "repository")
    checker.capabilities({**repository, "features": mandatory + ["head_delete", "tag_delete"]}, "repository")
    cas = {"protocol": checker.PROTOCOL, "mode": "cas-store", "identity": "1" * 64,
           "limits": {"object_max": 2 << 30, "metadata_max": 1 << 20, "batch_max": 256},
           "features": ["head_batch"], "checksum": "sha256"}
    checker.capabilities(cas, "cas-store")
    checker.capabilities({**cas, "features": ["head_batch", "list_page", "delete_object"]}, "cas-store")
    checker.capabilities({**cas, "features": ["head_batch", "get_range"]}, "cas-store")
    invalid = [{**repository, "features": mandatory + ["tag_delete", "tag_delete"]},
               {**repository, "features": mandatory + ["blind_tag_delete"]},
               {**repository, "features": "tag_delete"},
               {key: value for key, value in repository.items() if key != "ref_kinds"},
               {**repository, "ref_kinds": ["tag", "head"]},
               {**repository, "checksum": "sha256"},
               {**cas, "features": ["head_batch", "tag_delete"]},
               {**cas, "features": []},
               {**cas, "features": ["head_batch", "list_page"]},
               {**cas, "features": ["head_batch", "delete_object"]},
               {**cas, "features": ["head_batch", "get_range", "get_range"]},
               {**cas, "features": ["head_batch", "get_range", "list_page"]}]
    invalid += [{**repository, "features": [item for item in mandatory if item != missing]}
                for missing in mandatory]
    invalid += [{**caps, "limits": {**caps["limits"], "batch_max": value}}
                for caps in (repository, cas) for value in (0, 1, 255, 257, True)]
    invalid += [{**repository, "limits": {**repository["limits"], key: value + 1}}
                for key, value in repository["limits"].items() if key != "batch_max"]
    for caps in invalid:
        try:
            checker.capabilities(caps, caps["mode"])
        except AssertionError:
            pass
        else:
            raise AssertionError("accepted invalid current-v1 capability")
    print("independent strict current-v1 capability controls: passed")


def cleanup_order():
    """Portable regression for Windows HANDLE release before staging cleanup."""
    events = []
    fake = Wire.__new__(Wire)
    fake.closed, fake.timed_out = False, False
    fake.started = time.monotonic()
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
    row, = fake.runner.report["wire_children"]
    assert {key: row[key] for key in ("pid", "returncode", "timed_out", "handle_released")} == {
        "pid": 123, "returncode": 0, "timed_out": False, "handle_released": True}
    assert 0 <= row["cleanup_seconds"] <= row["elapsed_seconds"]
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


def wire_frame_bounds():
    """The independent checker must not share the client's old scalar limit."""
    maximum = 10 << 20
    class BoundedInput(BytesIO):
        def readline(self, size=-1):
            self.read_bound = size
            return super().readline(size)
    def wire(reply):
        result = Wire.__new__(Wire)
        result.process = SimpleNamespace(stdin=BytesIO(), stdout=BoundedInput(reply))
        return result
    heads = {f"head-{index:05}" + "x" * 118: "a" * 32 for index in range(8192)}
    frame = checker.encode({"ok": heads})
    assert (1 << 20) < len(frame) <= maximum
    session = wire(frame + b"\n")
    assert session.call("list_heads") == heads
    assert session.process.stdout.read_bound == maximum + 2
    # The frame limit excludes LF, including its exact upper boundary.
    frame = checker.encode({"ok": "x" * (maximum - len(checker.encode({"ok": ""})))})
    assert len(frame) == maximum
    assert len(wire(frame + b"\n").call("list_heads")) > (1 << 20)
    list_maximum = 1 << 20
    list_frame = checker.encode({"ok": "x" * (list_maximum - len(checker.encode({"ok": ""})))})
    assert len(list_frame) == list_maximum
    session = wire(list_frame + b"\n")
    assert len(session.call("list_page", continuation=None, limit=128)) > 65536
    assert session.process.stdout.read_bound == list_maximum + 2
    for operation, frame in (("list_heads", frame + b" "), ("list_page", list_frame + b" "),
                             ("capabilities", checker.encode({"ok": "x" * 4096})),
                             ("has_batch", checker.encode({"ok": "x" * 65536}))):
        session = wire(frame + b"\n")
        try:
            session.call(operation)
        except AssertionError as error:
            assert "truncated/oversized reply" in str(error), error
        else:
            raise AssertionError(f"accepted over-limit {operation} reply")
    session = wire(b'{"ok":null}\n')
    try:
        session.call("list_heads", padding="x" * 4096)
    except AssertionError as error:
        assert "request exceeds frame bound" in str(error), error
        assert not session.process.stdin.getvalue()
    else:
        raise AssertionError("list_heads request inherited its reply bound")
    print("independent list_heads reply/request bounds: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--testcas-exe", type=Path, required=True)
    parser.add_argument("--process-launcher", type=Path)
    args = parser.parse_args()
    capability_feature_controls()
    wire_frame_bounds()
    cleanup_order()
    staged_cleanup_retry()
    final_cleanup_failure()
    failures = {"noncanonical": "noncanonical reply", "noise": "JSONDecodeError",
                "duplicate": "duplicate JSON member", "lying-head": "head checksum",
                "immutable-overwrite": "immutable existing key", "reversed-batch": "head_batch order/length",
                "short-batch": "head_batch order/length", "close-eof": "truncated/oversized reply",
                "close-noise": "stdout noise after close",
                "close-nonzero": "nonzero close exit", "runtime-identity": "runtime-dependent identity",
                "broken-cas": "absent nonnull expectation",
                "delete-head-drop-receipts": "head deletion preserves exact receipts",
                "delete-head-lost-reply": "expected 'ok', got 'outcome_unknown'",
                "gc-list-duplicate": "listing page bound",
                "gc-list-empty-truncated": "listing continuation",
                "gc-list-cross-page-duplicate": "listing order/progress",
                "gc-delete-denied": "write_rejected",
                "range-ignored": "range slice checksum header",
                "range-sha": "range slice checksum header",
                "range-shift": "range slice checksum header",
                "range-truncate": "truncated payload",
                "range-extra": "JSONDecodeError",
                "range-zero": "range slice checksum header",
                "range-oversized": "range slice checksum header"}
    with TemporaryDirectory(prefix="dml-conformance-controls-") as temporary:
        env = dict(os.environ, DML_TEST_ADAPTER_PYTHON=sys.executable,
                   DML_TEST_ADAPTER_FIXTURE=str(Path(__file__).with_name("remote_adapter_fixture.py").absolute()))
        for fault, diagnostic in failures.items():
            target = Path(temporary) / fault
            script = "slow_checker_fixture.py" if fault == "delete-head-lost-reply" else "check_remote_adapter.py"
            try:
                child = supervised_run([sys.executable, "-B", str(Path(__file__).with_name(script)),
                                        "--executable", str(args.testcas_exe.absolute()), "--backend", "testcas",
                                        "--target-json", json.dumps({"directory": str(target)}),
                                        "--runtime-option", "fault=" + json.dumps(fault),
                                        "--runtime-option", 'session_secret="first"',
                                        "--alt-runtime-option", "fault=" + json.dumps(fault),
                                        "--alt-runtime-option", 'session_secret="second"', "--timeout", "10", "--json"],
                                       env=env, timeout=30, launcher=args.process_launcher)
            except subprocess.SubprocessError as error:
                print(json.dumps({"fault": fault, "watchdog": getattr(error, "audit", None),
                                  "error": str(error), "stdout_bytes": len(getattr(error, "output", None) or b""),
                                  "stderr_bytes": len(getattr(error, "stderr", None) or b"")}, sort_keys=True), flush=True)
                raise
            assert child.returncode == 1, (fault, "expected checker rejection, not success/lifecycle failure",
                                           child.returncode, child.stdout, child.stderr, child.audit)
            assert child.audit["tree_cleaned"], (fault, child.audit)
            report = json.loads(child.stdout)
            if fault == "delete-head-lost-reply":
                # Same late fault and assertions, deterministically healthy-slow:
                # the former aggregate 30-second watchdog would always fail.
                assert child.audit["elapsed_seconds"] > 30, child.audit
                assert all(not row["timed_out"] for row in report["wire_children"]), report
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
            print(json.dumps({"fault": fault, "watchdog": child.audit,
                              "synthetic_completed_case_delay_seconds": 1.25 if fault == "delete-head-lost-reply" else 0,
                              "case_total_elapsed_seconds": sum(row["elapsed_seconds"] for row in report["checks"]),
                              "wire_children": len(report["wire_children"]),
                              "wire_max_elapsed_seconds": max(row["elapsed_seconds"] for row in report["wire_children"]),
                              "wire_max_cleanup_seconds": max(row["cleanup_seconds"] for row in report["wire_children"]),
                              "workers": len(report["workers"]),
                              "worker_max_elapsed_seconds": max((row["elapsed_seconds"] for row in report["workers"]), default=0),
                              "last_worker": report["workers"][-1] if report["workers"] else None}, sort_keys=True))
            print("rejected:", fault)
    print(f"black-box runner negative controls: {len(failures)} passed")


if __name__ == "__main__":
    main()

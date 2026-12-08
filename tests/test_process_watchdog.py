"""Real subprocess regressions for the test-only semantic-progress watchdog."""
import argparse
import ctypes
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from types import SimpleNamespace
from unittest.mock import patch

import process_watchdog
from process_watchdog import checkpoint, PROGRESS_ENV, supervised_run, WatchdogError


def fixture(mode, arguments):
    sys.stdout.reconfigure(newline="\n")
    sys.stderr.reconfigure(newline="\n")
    if mode == "worker":
        Path(arguments[0]).write_text(str(os.getpid()), encoding="ascii")
        time.sleep(30)
        return 0
    if mode == "complete":
        print(json.dumps(arguments, ensure_ascii=True))
        print("diagnostic", file=sys.stderr)
        return 0
    if mode == "nonzero":
        return 7
    if mode == "progress":
        for _ in range(6):
            time.sleep(0.5)
            checkpoint("case.completed")
        print("all six completed")
        return 0
    if mode == "late":
        time.sleep(2.2)
        checkpoint("case.completed")
        print("late success", flush=True)
        return 0
    if mode in ("stall", "stall-after-progress"):
        sys.stdout.buffer.write(b"o" * (256 << 10))
        sys.stdout.buffer.flush()
        sys.stderr.buffer.write(b"e" * (256 << 10))
        sys.stderr.buffer.flush()
        if mode == "stall-after-progress":
            checkpoint("worker.completed")
        time.sleep(30)
        return 0
    if mode in ("orphan", "tree-stall"):
        pidfile = Path(arguments[0])
        subprocess.Popen([sys.executable, "-B", str(Path(__file__).resolve()),
                          "--fixture", "worker", str(pidfile)])
        while not pidfile.exists():
            time.sleep(0.01)
        print("worker ready", flush=True)
        if mode == "tree-stall":
            time.sleep(30)
        return 0
    destination = Path(os.environ[PROGRESS_ENV])
    if mode == "inventory":
        for _ in range(3):
            checkpoint("case.completed")
    elif mode == "bad-label":
        destination.write_text(json.dumps([time.monotonic(), "heartbeat"]) + "\n", encoding="ascii")
    elif mode == "stale":
        destination.write_text(json.dumps([time.monotonic() - 100, "case.completed"]) + "\n", encoding="ascii")
    elif mode == "future":
        destination.write_text(json.dumps([time.monotonic() + 100, "case.completed"]) + "\n", encoding="ascii")
    elif mode == "unterminated":
        destination.write_text("[", encoding="ascii")
    elif mode == "oversized":
        destination.write_text("x" * (300 << 10), encoding="ascii")
    else:
        raise AssertionError(mode)
    return 0


def alive(pid):
    if os.name == "nt":
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        kernel.OpenProcess.restype = wintypes.HANDLE
        kernel.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel.OpenProcess(0x1000, False, pid)
        if not handle:
            return False
        try:
            code = wintypes.DWORD()
            return bool(kernel.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == 259
        finally:
            kernel.CloseHandle(handle)
    # A terminated orphan can await the platform's init reaper briefly. It is
    # not a running descendant and cannot retain/open files or inherited IO.
    state = subprocess.run(["ps", "-p", str(pid), "-o", "stat="], capture_output=True,
                           text=True, timeout=5).stdout.strip()
    return bool(state) and not state.startswith("Z")


def stopped(pid):
    until = time.monotonic() + 2
    while alive(pid):
        assert time.monotonic() < until, ("surviving descendant", pid)
        time.sleep(0.01)


def late_checkpoint_boundary(launcher):
    """A queued checkpoint after expiry cannot rescue an already-exited child."""
    def spawn(_command, **kwargs):
        Path(kwargs["env"][PROGRESS_ENV]).write_text('[2.5,"case.completed"]\n', encoding="ascii")
        kwargs["stdout"].write(b"late success\n")
        kwargs["stdout"].flush()
        return SimpleNamespace(pid=123, returncode=0, poll=lambda: 0, wait=lambda: 0,
                               _handle=SimpleNamespace(Close=lambda: None))
    clock = iter([0, 3, 4, 5, 6])
    with patch.object(process_watchdog, "time", SimpleNamespace(monotonic=lambda: next(clock))), \
            patch.object(process_watchdog.subprocess, "Popen", side_effect=spawn), \
            patch.object(process_watchdog, "_group_exists", return_value=False), \
            patch.object(process_watchdog, "_cleanup_tree", return_value=(True, "")):
        try:
            supervised_run(["unused"], timeout=2, launcher=launcher)
        except subprocess.TimeoutExpired as error:
            assert error.output == b"late success\n" and error.audit["progress_count"] == 0, error.audit
        else:
            raise AssertionError("late checkpoint rescued expired watchdog")
    print("queued late checkpoint cannot rescue successful child exit: passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--process-launcher", type=Path, required=True)
    args = parser.parse_args()
    launcher = args.process_launcher.resolve()
    def run(mode, *arguments, timeout=3, progress_limit=256):
        return supervised_run([sys.executable, "-B", str(Path(__file__).resolve()),
                               "--fixture", mode, *map(str, arguments)],
                              launcher=launcher, timeout=timeout, progress_limit=progress_limit)
    arguments = ["argument with spaces", 'embedded"quote', "Unicode-\u03bb", "trailing\\", ""]
    result = run("complete", *arguments)
    assert result.returncode == 0 and json.loads(result.stdout) == arguments, result
    assert result.stderr == b"diagnostic\n", result.stderr
    assert result.audit["progress_count"] == 0 and result.audit["tree_cleaned"], result.audit
    assert run("nonzero").returncode == 7
    original_cleanup = process_watchdog._cleanup_tree
    def failed_cleanup(*arguments):
        original_cleanup(*arguments)
        return False, "injected verification failure"
    with patch.object(process_watchdog, "_cleanup_tree", side_effect=failed_cleanup):
        try:
            run("complete")
        except WatchdogError as error:
            assert not error.audit["tree_cleaned"] and "verification failure" in str(error), error.audit
        else:
            raise AssertionError("cleanup verification failure became success")
    print("exact argv, separate captures, nonzero exit and cleanup failure: passed")

    baseline_env = dict(os.environ)
    baseline_env.pop(PROGRESS_ENV, None)
    try:
        subprocess.run([sys.executable, "-B", str(Path(__file__).resolve()), "--fixture", "progress"],
                       env=baseline_env, capture_output=True, timeout=2)
    except subprocess.TimeoutExpired:
        pass
    else:
        raise AssertionError("original aggregate watchdog counterexample did not fail")
    result = run("progress", timeout=2, progress_limit=6)
    assert result.returncode == 0 and result.audit["progress_count"] == 6, result
    assert result.audit["elapsed_seconds"] > 2 and result.stdout == b"all six completed\n", result.audit
    print("original aggregate watchdog fails; finite completed work passes same interval: passed")
    late_checkpoint_boundary(launcher)
    try:
        run("late", timeout=2)
    except subprocess.TimeoutExpired as error:
        assert error.audit["progress_count"] == 0, error.audit
    else:
        raise AssertionError("accepted late child completion")
    print("late real child completion remains rejected: passed")

    for mode in ("stall", "stall-after-progress"):
        try:
            run(mode, timeout=2)
        except subprocess.TimeoutExpired as error:
            assert error.timeout == 2 and error.output == b"o" * (256 << 10)
            assert error.stderr == b"e" * (256 << 10) and error.audit["tree_cleaned"]
            assert error.audit["progress_count"] == (mode == "stall-after-progress"), error.audit
        else:
            raise AssertionError("watchdog accepted " + mode)
    print("unchanged inactivity bound, retained output beyond pipe capacity: passed")

    for mode, diagnostic in (("inventory", "inventory exceeded"), ("bad-label", "invalid semantic"),
                             ("stale", "invalid semantic"), ("future", "invalid semantic"),
                             ("unterminated", "unterminated semantic"), ("oversized", "oversized semantic")):
        try:
            run(mode, progress_limit=2)
        except WatchdogError as error:
            assert diagnostic in str(error) and error.audit["tree_cleaned"], (mode, error)
        else:
            raise AssertionError("watchdog accepted " + mode)
    print("malformed/stale/future/unbounded progress cannot renew watchdog: passed")

    with TemporaryDirectory(prefix="dml-watchdog-pids-") as temporary:
        for mode in ("orphan", "tree-stall"):
            pidfile = Path(temporary) / (mode + ".pid")
            try:
                result = run(mode, pidfile, timeout=3)
            except subprocess.TimeoutExpired as error:
                assert mode == "tree-stall" and error.output == b"worker ready\n", error
            else:
                assert mode == "orphan" and result.returncode == 125, result
                assert b"leaked a descendant" in result.stderr, result.stderr
            assert pidfile.exists(), (mode, "worker never started")
            stopped(int(pidfile.read_text(encoding="ascii")))
    print("stalled subtree killed; orphaned descendant cannot become success: passed")
    print("process watchdog regressions: 16 real child configurations and late-boundary control passed")


if __name__ == "__main__":
    if len(sys.argv) >= 3 and sys.argv[1] == "--fixture":
        raise SystemExit(fixture(sys.argv[2], sys.argv[3:]))
    main()

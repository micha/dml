"""Test-only semantic-progress watchdog with private capture and tree cleanup.

This is not installed. A checkpoint is completed, validated finite work, never a
heartbeat. The caller owns its finite checkpoint inventory and aggregate gate.
"""
import json
import math
import os
from pathlib import Path
import signal
import subprocess
from tempfile import TemporaryDirectory
import time

PROGRESS_ENV = "DML_TEST_PROGRESS_FILE"
LABELS = {"wire.cleaned", "worker.completed", "case.completed"}
RECORD_MAX = 256
CANCEL_ENV = "DML_TEST_CANCEL_FILE"
TREE_AUDIT_ENV = "DML_TEST_TREE_AUDIT_FILE"
CLEANUP_TIMEOUT = 6


class WatchdogError(subprocess.SubprocessError):
    pass


def checkpoint(label):
    """Emit only after the named work has completed; disabled outside supervision."""
    if label not in LABELS:
        raise ValueError("unknown semantic checkpoint")
    destination = os.environ.get(PROGRESS_ENV)
    if destination:
        with open(destination, "a", encoding="ascii", newline="\n") as out:
            out.write(json.dumps([time.monotonic(), label], separators=(",", ":")) + "\n")


def _group_exists(pid):
    # Darwin can report EPERM for a group containing only an exited zombie.
    # A leak means a RUNNING member, not a kernel group/accounting remnant.
    return _tree_running(pid)


def _tree_running(group):
    # killpg(0) also reports dead orphan zombies awaiting init; ps is available
    # on the Unix gate hosts and distinguishes those from surviving processes.
    result = subprocess.run(["ps", "-axo", "pid=,pgid=,stat="], capture_output=True,
                            text=True, check=True, timeout=1)
    return any(int(fields[1]) == group and not fields[2].startswith("Z")
               for line in result.stdout.splitlines() if len(fields := line.split()) >= 3)


def _cleanup_tree(process, cancel, tree_audit):
    until = time.monotonic() + CLEANUP_TIMEOUT
    try:
        if os.name == "nt":
            # The live launcher owns the job. Let it terminate/wait for the
            # WHOLE job before exiting, rather than assuming asynchronous
            # kill-on-job-close has already released every inherited file.
            cancel.touch()
            process.wait(timeout=CLEANUP_TIMEOUT)
            job = json.loads(tree_audit.read_bytes()) if tree_audit.is_file() else None
            process._dml_windows_job = job
            clean = (isinstance(job, dict) and job.get("clean") is True
                     and job.get("root_reaped") is True
                     and type(job.get("active_after")) is int and job["active_after"] == 0
                     and type(job.get("query_error")) is int and job["query_error"] == 0)
            detail = "Windows launcher did not verify empty subtree" if not clean else ""
        else:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            except PermissionError:
                # XNU excludes zombies when delivering group signals, and can
                # return EPERM when the only member is our already-exited root.
                # Never ignore a real denied live target: independently prove
                # no running member, then still reap and recheck below.
                if _tree_running(process.pid):
                    raise
            process.wait(timeout=CLEANUP_TIMEOUT)
            while _tree_running(process.pid):
                if time.monotonic() >= until:
                    return False, "surviving Unix process-group member"
                time.sleep(0.01)
            clean, detail = True, ""
        return clean, detail
    except Exception as error:
        # A broken launcher/kernel cleanup is a failed check, never success.
        # Last-resort kill remains bounded and does not create a retry path.
        try:
            process.kill()
            process.wait(timeout=1)
        except Exception:
            pass
        return False, f"{type(error).__name__}: {error}"
    finally:
        if os.name == "nt" and process.returncode is not None:
            process._handle.Close()


def supervised_run(command, *, timeout=30, progress_limit=256, launcher=None, env=None, cwd=None):
    """Like run(capture_output=True), but bound each semantic-progress interval.

    stdout/stderr use private files, so a descendant holding inherited handles
    cannot keep communicate() blocked after the checker is killed. Windows MUST
    use the test-only JobObject launcher; POSIX owns a fresh process group.
    Success never hides a leaked descendant. Returned results and raised errors
    carry an ``audit`` dict; timeouts retain captured bytes in output/stderr.
    """
    if not isinstance(timeout, (int, float)) or isinstance(timeout, bool) or not math.isfinite(timeout) or timeout <= 0:
        raise ValueError("positive finite watchdog timeout required")
    if type(progress_limit) is not int or not 0 <= progress_limit <= 256:
        raise ValueError("finite checkpoint inventory required")
    command = [os.fspath(value) for value in command]
    if not command:
        raise ValueError("empty supervised command")
    if os.name == "nt" and launcher is None:
        raise ValueError("Windows process-tree launcher required")
    invocation = [os.fspath(launcher), *command] if os.name == "nt" else command
    started = time.monotonic()
    deadline, previous = started + timeout, started
    count, last, offset, pending = 0, None, 0, b""
    error, leaked = None, False
    with TemporaryDirectory(prefix="dml-watchdog-") as temporary:
        directory = Path(temporary)
        progress = directory / "progress.jsonl"
        cancel, tree_audit = directory / "cancel", directory / "tree-cleaned"
        progress.touch()
        child_env = dict(os.environ if env is None else env)
        child_env.update({PROGRESS_ENV: str(progress), CANCEL_ENV: str(cancel),
                          TREE_AUDIT_ENV: str(tree_audit)})
        with (directory / "stdout").open("w+b") as stdout, (directory / "stderr").open("w+b") as stderr:
            process = subprocess.Popen(invocation, env=child_env, cwd=cwd, stdin=subprocess.DEVNULL,
                                       stdout=stdout, stderr=stderr, start_new_session=os.name != "nt")
            try:
                while True:
                    # Read at most the finite record inventory plus one, even if
                    # a broken checker writes arbitrary/unterminated progress.
                    with progress.open("rb") as source:
                        source.seek(offset)
                        data = source.read((progress_limit + 1) * RECORD_MAX + 1)
                    now = time.monotonic()
                    offset += len(data)
                    if offset > (progress_limit + 1) * RECORD_MAX:
                        raise WatchdogError("oversized semantic progress")
                    pending += data
                    while b"\n" in pending:
                        record, pending = pending.split(b"\n", 1)
                        if len(record) > RECORD_MAX:
                            raise WatchdogError("oversized semantic checkpoint")
                        try:
                            stamp, label = json.loads(record)
                            valid = (type(stamp) in (int, float) and math.isfinite(stamp)
                                     and previous <= stamp <= now and label in LABELS)
                        except (ValueError, TypeError):
                            valid = False
                        if not valid:
                            raise WatchdogError("invalid semantic checkpoint")
                        if stamp >= deadline:
                            raise subprocess.TimeoutExpired(command, timeout)
                        count += 1
                        if count > progress_limit:
                            raise WatchdogError("semantic checkpoint inventory exceeded")
                        previous, last, deadline = stamp, label, stamp + timeout
                    if len(pending) > RECORD_MAX:
                        raise WatchdogError("oversized partial semantic checkpoint")
                    if now >= deadline:
                        raise subprocess.TimeoutExpired(command, timeout)
                    if process.poll() is not None:
                        if pending:
                            raise WatchdogError("unterminated semantic checkpoint")
                        break
                    time.sleep(min(0.01, max(0, deadline - now)))
            except BaseException as caught:
                error = caught
            finally:
                cleanup_started = time.monotonic()
                if os.name != "nt" and error is None:
                    try:
                        leaked = _group_exists(process.pid)
                    except Exception as inspection_error:
                        error = WatchdogError("subtree inspection failed: " + str(inspection_error))
                tree_cleaned, cleanup_detail = _cleanup_tree(process, cancel, tree_audit)
                if not tree_cleaned:
                    if error is None:
                        error = WatchdogError("subtree cleanup failed: " + cleanup_detail)
                    elif hasattr(error, "add_note"):
                        error.add_note("subtree cleanup failed: " + cleanup_detail)
                stdout.seek(0)
                stderr.seek(0)
                output, errors = stdout.read(), stderr.read()
                audit = {"elapsed_seconds": time.monotonic() - started,
                         "progress_count": count, "last_progress": last,
                         "stdout_bytes": len(output), "stderr_bytes": len(errors),
                         "cleanup_seconds": time.monotonic() - cleanup_started,
                         "tree_cleaned": tree_cleaned}
                if os.name == "nt":
                    audit["windows_job"] = getattr(process, "_dml_windows_job", None)
                if cleanup_detail:
                    audit["cleanup_error"] = cleanup_detail
            if error is not None:
                error.output, error.stderr, error.audit = output, errors, audit
                raise error
            result = subprocess.CompletedProcess(command, 125 if leaked else process.returncode, output, errors)
            result.audit = audit
            if leaked:
                result.stderr += b"\nsupervised checker leaked a descendant\n"
            return result

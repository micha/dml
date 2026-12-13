"""Observe real SSH/executable session outcomes; Quint owns verdicts."""
import argparse
import json
import os
from pathlib import Path
from shutil import copy2
import sys
from tempfile import TemporaryDirectory
import time
from unittest.mock import patch

from daggerml import _incremental_sync as app
from daggerml._incremental_ssh import SSHEndpoint
from daggerml._sync_files import SyncError, encoded
from daggerml.remote_adapter import AdapterSession, SubprocessRepoEndpoint

MODES = ("success", "reject", "terminal-reject", "success-close-eof", "success-close-noise",
         "success-close-exit", "success-close-partial", "reject-close-eof", "reject-close-noise",
         "reject-close-exit", "reject-close-partial", "partial-reply", "partial-request",
         "failed-write", "interrupted-write", "interrupted-wait", "failed-wait",
         "timeout-before", "timeout-after", "cancel-before", "cancel-after", "invalid-local",
         "allocation-before", "allocation-after", "allocation-after-ack", "close-pipe", "cleanup-interrupted-wait",
         "partial-reply-close-failure", "reject-close-pipe")


def child(transport, mode):
    source, output = sys.stdin.buffer, sys.stdout.buffer
    def reply(value):
        output.write(encoded(value) + b"\n")
        output.flush()
    request = json.loads(source.readline())
    if mode == "timeout-before":
        time.sleep(30)
        return 9
    if transport == "ssh":
        caps = app.capabilities("44" * 32, features=["has_batch", "list_heads", "push_receipts", "atomic_batch", "head_delete"])
    else:
        caps = {"protocol": "dml-remote-adapter-v1", "mode": "repository", "identity": "44" * 32,
                "features": ["has_batch", "list_heads", "push_receipts", "atomic_batch", "head_delete"],
                "ref_kinds": ["head", "tag"], "limits": {"piece_max": (16 << 20) + 24,
                "manifest_max": 2 << 30, "count_max": 16777216, "total_max": 1 << 40, "batch_max": 256}}
    reply({"ok": caps})
    line = source.readline()
    if not line:
        return 0
    request = json.loads(line)
    if request["op"] == "close":
        reply({"ok": None})
        return 0
    if mode == "timeout-after":
        time.sleep(30)
        return 9
    if mode.startswith("partial-reply"):
        output.write(b'{"ok":')
        output.flush()
        return 0
    rejected = mode.startswith("reject") or mode == "terminal-reject"
    if rejected:
        reply({"error": "invalid_state", **({"terminal": mode == "terminal-reject"} if transport == "ssh" else {})})
        if mode == "terminal-reject" and transport == "ssh":
            return 0
    else:
        reply({"ok": None})
    close = source.readline()
    if not close:
        return 0
    if mode.endswith("close-eof"):
        return 0
    if mode.endswith("close-partial"):
        output.write(b'{"ok":')
        output.flush()
        return 0
    reply({"ok": None})
    if mode.endswith("close-noise"):
        output.write(b"noise")
        output.flush()
    return 7 if mode.endswith("close-exit") else 0


class FailingWriter:
    def __init__(self, stream, mode):
        self.stream, self.mode = stream, mode
    def __getattr__(self, name):
        return getattr(self.stream, name)
    def write(self, data):
        if self.mode == "partial-request":
            self.stream.write(data[:5])
            self.stream.flush()
        if self.mode == "allocation-after":
            raise MemoryError("injected write allocation")
        if self.mode == "interrupted-write":
            raise InterruptedError("injected interrupted pipe")
        raise BrokenPipeError("injected request write")


class FailingClose:
    def __init__(self, stream):
        self.stream = stream
    def __getattr__(self, name):
        return getattr(self.stream, name)
    def close(self):
        self.stream.close()
        raise OSError("injected pipe close")


def observe(transport, mode, directory, adapter_exe):
    script = str(Path(__file__).absolute())
    status, peer = "ok", None
    attempts, partial, cleanup_recorded = 0, False, False
    started = time.monotonic()
    with patch.dict(os.environ):
        if transport == "adapter":
            launcher = directory / ("dml-remote-testrepo.exe" if os.name == "nt" else "dml-remote-testrepo")
            copy2(adapter_exe, launcher)
            fixture = directory / "driver.py"
            fixture.write_text(f"import runpy,sys\nsys.argv=[{script!r},'--child','adapter',{mode!r}]\nrunpy.run_path({script!r},run_name='__main__')\n")
            os.environ.update(DML_TEST_ADAPTER_PYTHON=sys.executable, DML_TEST_ADAPTER_FIXTURE=str(fixture))
            os.environ["PATH"] = str(directory) + os.pathsep + os.environ["PATH"]
        try:
            # Keep the actual constructor object observable even if its handshake
            # raises; the production constructor must own/reap its spawned child.
            peer = (SSHEndpoint if transport == "ssh" else AdapterSession).__new__(SSHEndpoint if transport == "ssh" else AdapterSession)
            timeout = 2.0 if mode.startswith("timeout") else 10
            if transport == "ssh":
                peer.__init__("fixture", None, timeout, ssh_command=(sys.executable, "-B", script, "--child", "ssh", mode))
            else:
                peer.__init__("testrepo", {"directory": str(directory)}, timeout=timeout)
            with peer:
                if transport == "ssh":
                    peer.capabilities()
                if mode == "cancel-before":
                    raise KeyboardInterrupt()
                if mode == "invalid-local":
                    peer.request("delete_head", ref="review", expected="not-an-id")
                elif mode == "allocation-before":
                    module = "daggerml._sync_ssh.encoded" if transport == "ssh" else "daggerml.remote_adapter.encoded"
                    with patch(module, side_effect=MemoryError("injected frame allocation")):
                        peer.request("delete_head", ref="review", expected="11" * 16)
                else:
                    if mode in ("partial-request", "failed-write", "interrupted-write", "allocation-after"):
                        peer.process.stdin = FailingWriter(peer.process.stdin, mode)
                        partial = mode == "partial-request"
                    if mode in ("close-pipe", "reject-close-pipe", "partial-reply-close-failure"):
                        peer.process.stdout = FailingClose(peer.process.stdout)
                    if mode in ("interrupted-wait", "failed-wait", "cleanup-interrupted-wait"):
                        original = peer.process.wait
                        def wait(*args, **kwargs):
                            nonlocal attempts
                            attempts += 1
                            if attempts == (2 if mode == "cleanup-interrupted-wait" else 1):
                                raise (OSError if mode == "failed-wait" else InterruptedError)("injected wait")
                            return original(*args, **kwargs)
                        peer.process.wait = wait
                    if transport == "adapter" and mode == "partial-reply-close-failure":
                        SubprocessRepoEndpoint(peer).delete_head("review", "11" * 16)
                    else:
                        peer.request("delete_head", ref="review", expected="11" * 16)
                    if mode == "cancel-after":
                        raise KeyboardInterrupt()
                    if mode == "allocation-after-ack":
                        raise MemoryError("injected result allocation")
        except SyncError as error:
            status = error.status
            cleanup_recorded = isinstance(getattr(error, "cleanup_error", None), OSError)
        info = peer.outcome.info()
        return {"transport": transport, "mode": mode, "status": status,
                "attempted": info["attempted"], "finalized": info["finalized"],
                "uncertain": info["uncertain"], "outcome": info["outcome"] or "pending",
                "failure": info["failure"], "reaped": peer.process.poll() is not None,
                "pipesClosed": peer.process.stdin.closed and peer.process.stdout.closed,
                "timerStopped": not peer.deadline.is_alive(), "waitCalls": attempts,
                "partialSent": partial, "cleanupRecorded": cleanup_recorded,
                "expired": peer.expired.is_set(),
                "elapsedMs": int((time.monotonic() - started) * 1000)}


def main():
    if len(sys.argv) > 3 and sys.argv[1] == "--child":
        raise SystemExit(child(sys.argv[2], sys.argv[3]))
    from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--adapter-exe", type=Path, required=True)
    args = parser.parse_args()
    # Keep normal development writes inside this worktree, including fixture
    # launchers and Quint evidence; installed orchestrators own their /tmp roots.
    build = Path(__file__).resolve().parents[1] / "build"
    build.mkdir(exist_ok=True)
    with TemporaryDirectory(prefix="m21-session-workflow-", dir=build) as temporary:
        root = Path(temporary).resolve(strict=True)
        rows = []
        for transport in ("ssh", "adapter"):
            for mode in MODES:
                directory = root / (transport + "-" + mode)
                directory.mkdir()
                rows.append(observe(transport, mode, directory, args.adapter_exe.absolute()))
        observations = [{"attempts": rows}]
        verdict_dir = root / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        check_verdicts([[{"op": row["transport"] + "-" + row["mode"], "args": []} for row in rows]], observations, verdicts)
    print(f"session outcome workflows: {len(rows)} real subprocess histories accepted by Quint")


if __name__ == "__main__":
    main()

"""Observe the SSH workflow across a test-only pipe relay and real repositories."""

import argparse
from contextlib import nullcontext
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core

from run_filesystem_sync import FilesystemHistory
from run_histories import (
    absolute_path,
    add_quint_arguments,
    check_verdicts,
    evaluate,
    quint_command,
    read_histories,
    replay_history,
)
from ssh_sync_transport import COMMAND, HOST
from workflow_python import evidence_text


class SshHistory(FilesystemHistory):
    def __init__(self, directory, scanner):
        super().__init__(directory, None, scanner)
        self.relay = Path(__file__).with_name("ssh_sync_transport.py")
        self.report = directory / "wire.jsonl"
        del self.operations["sync"]
        self.operations.update(ssh=self.ssh, raw=self.raw)

    @staticmethod
    def evidence(op, args, *, wire=(), **observed):
        return {"result": FilesystemHistory.evidence(op, args, **observed), "wire": list(wire)}

    def invoke(self, op, args, source, destination, command, *, env, data=None, committed=False):
        before_source = self.snapshot(source, committed=committed)
        before_dest = self.snapshot(destination, committed=committed)
        self.report.unlink(missing_ok=True)
        result = subprocess.run(command, env=env, input=data, capture_output=True, timeout=30)
        stderr = result.stderr.decode("utf-8", errors="backslashreplace")
        stdout = ([[result.stdout.hex()]] if result.stdout else []) if op == "raw" else [
            [evidence_text(line)] for line in result.stdout.decode("utf-8").splitlines()
        ]
        return self.evidence(
            op, args, code=result.returncode, stdout=stdout,
            stderr=[[evidence_text(field) for field in line.split(": ", 2)] for line in stderr.splitlines()],
            source=self.change(before_source, self.snapshot(source, committed=committed)),
            destination=self.change(before_dest, self.snapshot(destination, committed=committed)),
            wire=[json.loads(line) for line in self.report.read_text(encoding="utf-8").splitlines()]
            if self.report.exists() else [],
        )

    def ssh(self, direction, mode, ref, target, expected, selected=None):
        local, remote = self.repo("sender"), self.repo("receiver")
        expectation = self.argument(expected)
        if direction in ("push", "push-id"):
            cli = ["push", local]
            if direction == "push":
                cli.append(ref)
            cli.extend((HOST, target, expectation))
        elif direction == "fetch":
            cli = ["fetch", HOST, ref, local, target, expectation]
        elif direction == "tip":
            cli = ["tip", HOST, ref]
        else:
            raise ValueError(f"unknown SSH operation: {direction}")
        if direction == "fetch":
            source, destination = remote, local
        else:
            source, destination = local, remote
        args = (direction, mode, ref, target, expected)
        if selected is not None:
            cli.extend(("--source-id", self.argument(selected)))
            args += (selected,)
        return self.invoke("ssh", args, source, destination,
                           [sys.executable, "-B", self.relay, "client", *cli], env={
                               **os.environ, "DML_TEST_SSH_MODE": mode, "DML_TEST_SSH_REPO": str(remote),
                               "DML_TEST_SSH_REPORT": str(self.report),
                           }, committed=selected is not None or direction == "push-id")

    def export(self, ref):
        repo = core.repo_open(self.repo("sender"), False)
        try:
            return core.repo_export_ref(repo, ref.encode("ascii"))
        finally:
            core.repo_close(repo)

    def raw(self, fixture):
        def header(*, magic=b"DMLS", version=1, op=3, ref_len=4, bundle_len=0):
            return struct.pack("!4sBBHI", magic, version, op, ref_len, bundle_len)

        original = COMMAND
        if fixture == "wrong_command":
            original += " other"
            bundle = self.export("main")
            data = header(op=1, bundle_len=len(bundle)) + b"main\x00" + bundle
        else:
            data = {
                "wrong_magic": header(magic=b"0000"),
                "wrong_version": header(version=2),
                "wrong_op": header(op=255),
                "empty_ref": header(ref_len=0),
                "oversize_ref": header(ref_len=129),
                "fetch_has_bundle": header(op=2, bundle_len=28),
                "short_bundle": header(op=1, bundle_len=27),
                "oversize_bundle": header(op=1, bundle_len=64 * 1024 * 1024 + 1),
                "short_header": header()[:-1],
                "short_ref": header() + b"mai",
                "invalid_name": header() + b"a/bc",
                "short_expected": header(op=1, bundle_len=28) + b"main\x01" + b"\x01" * 15,
                "trailing_tip": header() + b"main!",
            }[fixture]
        remote = self.repo("receiver")
        return self.invoke("raw", (fixture,), self.repo("sender"), remote,
                           [sys.executable, "-B", "-m", "daggerml.ssh_transfer", "serve", remote],
                           env={**os.environ, "SSH_ORIGINAL_COMMAND": original}, data=data)


class Processes:
    def __init__(self, scanner):
        self.scanner = scanner

    def history(self, directory):
        return nullcontext(SshHistory(directory, self.scanner))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    for name in ("scanner", "histories", "rules"):
        parser.add_argument(name, type=absolute_path)
    for name in ("filesystem_histories", "filesystem_rules"):
        parser.add_argument(name, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)
    with TemporaryDirectory(prefix="dml-ssh-sync-") as tmp:
        directory = Path(tmp)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", ["init"])
        processes = Processes(args.scanner)
        evidence = [{**replay_history(processes, directory / f"history-{i}", history), "scenario": i}
                    for i, history in enumerate(histories)]
        state = evaluate(quint, args.rules, directory, evidence,
                         [args.histories, args.filesystem_histories, args.filesystem_rules])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"SSH sync replay failed: {error}") from error

"""Observe filesystem or SSH receipted push against real repositories."""

import argparse
from contextlib import nullcontext
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core

from recorded_call_fixtures import transaction
from run_filesystem_sync import FilesystemHistory
from run_histories import (
    absolute_path, add_quint_arguments, check_verdicts, evaluate, quint_command, read_histories, replay_history,
)
from ssh_sync_transport import HOST
from workflow_python import evidence_text


class ReceiptHistory(FilesystemHistory):
    def __init__(self, directory, example, scanner, transport):
        super().__init__(directory, example, scanner)
        self.transport = transport
        self.relay = Path(__file__).with_name("ssh_sync_transport.py")
        self.report = directory / "wire.jsonl"
        self.operations.update(receipt=self.receipt, object_status=self.object_status)

    @staticmethod
    def evidence(op, args, *, wire=(), **observed):
        return {"result": FilesystemHistory.evidence(op, args, **observed), "wire": list(wire)}

    @staticmethod
    def storage(repo):
        return (repo / "data.mdb").read_bytes()

    def receipt(self, mode, selected, target, expected, operation_id):
        source, dest = self.repo("sender"), self.repo("receiver")
        source_bytes, dest_bytes = self.storage(source), self.storage(dest)
        old_rows = self.inventory(dest)
        self.report.unlink(missing_ok=True)
        prefix = ("push-receipt", source, self.argument(selected))
        tail = (target, self.argument(expected), operation_id)
        if self.transport == "ssh":
            argv = [self.relay, "client", *prefix, HOST, *tail]
            env = {**os.environ, "DML_TEST_SSH_MODE": mode, "DML_TEST_SSH_REPO": str(dest),
                   "DML_TEST_SSH_REPORT": str(self.report), "DML_TEST_PUSH_RECEIPT": "1"}
        else:
            argv = [self.example, *prefix, dest, *tail]
            env = None
        child = subprocess.run([sys.executable, "-B", *argv], env=env, text=True, encoding="utf-8",
                               stderr=subprocess.PIPE, timeout=30,
                               stdout=subprocess.DEVNULL if mode == "discard_output" else subprocess.PIPE)
        new_rows = self.inventory(dest)
        if new_rows == old_rows:
            disposition = "same" if dest_bytes == self.storage(dest) else "file-only"
        else:
            changed = set(new_rows.splitlines()) ^ set(old_rows.splitlines())
            prefix = b"meta/push-receipts/".hex().encode("ascii")
            disposition = "receipt-only" if all(row.startswith(prefix) for row in changed) else "changed"
        return self.evidence(
            "receipt", (mode, selected, target, expected, operation_id), code=child.returncode,
            stdout=[[evidence_text(line)] for line in (child.stdout or "").splitlines()],
            stderr=[[evidence_text(field) for field in line.split(": ", 2)] for line in child.stderr.splitlines()],
            source="same" if source_bytes == self.storage(source) else "changed", destination=disposition,
            wire=[json.loads(line) for line in self.report.read_text(encoding="utf-8").splitlines()]
            if self.report.exists() else [],
        )

    def object_status(self, role, alias):
        with transaction(self.repo(role)) as txn:
            try:
                core.txn_get_object(txn, core.REC_COMMIT, self.ids[alias])
            except core.Error as error:
                status = error.args[0]
            else:
                status = "present"
        return self.evidence("object_status", (role, alias), stdout=[[status]])


class Processes:
    def __init__(self, args):
        self.args = args

    def history(self, directory):
        args = self.args
        return nullcontext(ReceiptHistory(directory, args.example, args.scanner, args.transport))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("transport", choices=("filesystem", "ssh"))
    for name in ("example", "scanner", "histories", "rules", "filesystem_histories", "filesystem_rules"):
        parser.add_argument(name, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)
    with TemporaryDirectory(prefix=f"dml-{args.transport}-push-receipt-") as tmp:
        directory = Path(tmp)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", [f"{args.transport}Init"])
        processes = Processes(args)
        observations = [replay_history(processes, directory / f"history-{i}", h) for i, h in enumerate(histories)]
        evidence = [{**row, "scenario": i, "ssh": args.transport == "ssh"} for i, row in enumerate(observations)]
        state = evaluate(quint, args.rules, directory, evidence,
                         [args.histories, args.filesystem_histories, args.filesystem_rules])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"receipted push replay failed: {error}") from error

"""Observe the recorded scale handoff over the test-only SSH pipe relay."""

import argparse
from contextlib import nullcontext
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core

from recorded_call_fixtures import transaction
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
from ssh_sync_transport import HOST
from workflow_python import evidence_text


def report_rows(line):
    report = json.loads(line)
    calls = report["calls"]
    return [[report["commit"], report["request_commit"], report["producer_commit"],
             report["expected_main"] or "absent"],
            *([call["implementation"], str(call["result"]["value"])] for call in calls)]


class RecordedScaleHistory(FilesystemHistory):
    def __init__(self, directory, example, scanner):
        super().__init__(directory, example, scanner)
        self.operations.update(cli=self.cli, ref=self.ref, commit=self.commit)
        self.relay = Path(__file__).with_name("ssh_sync_transport.py")

    def cli(self, role, command, capture, *args):
        local, worker = self.repo("sender"), self.repo("receiver")
        repo = self.repo(role)
        source, dest = ((local, worker) if role == "receiver" or command == "push-scale-request"
                        else (worker, local))
        before_src, before_dest = self.inventory(source), self.inventory(dest)
        env = os.environ.copy()
        operands = [self.argument(arg) for arg in args]
        if command == "push-scale-request":
            cli = [repo, *operands[:2], HOST, *operands[2:]]
        elif command == "fetch-scale-result":
            cli = [HOST, operands[0], repo, *operands[1:]]
        else:
            cli = [repo, *operands]
        if command in ("push-scale-request", "fetch-scale-result"):
            invocation = [self.relay, "recorded-client", self.example, command, *cli]
            env.update(DML_TEST_SSH_MODE="ok", DML_TEST_SSH_REPO=str(worker),
                       DML_TEST_SSH_REPORT=str(self.directory / "wire.jsonl"))
        else:
            invocation = [self.example, command, *cli]
        result = subprocess.run([sys.executable, "-B", *invocation], env=env, capture_output=True,
                                text=True, encoding="utf-8", timeout=30)
        rows = [report_rows(line) if command in ("inspect", "inspect-tracked-scale")
                else [[evidence_text(line)]] for line in result.stdout.splitlines()]
        stdout = [row for group in rows for row in group]
        if capture:
            # Subsequent operands use observed IDs; Quint checks their identities.
            observed = stdout[0][1 if command == "inspect" else 0] if stdout else ""
            if re.fullmatch(r"[0-9a-f]{32}", observed):
                self.ids[capture] = bytes.fromhex(observed)
        # Core.Error formats a tuple, unlike the example's domain diagnostics.
        # Preserve a usable status field without assuming an error is expected.
        stderr = []
        for line in result.stderr.splitlines():
            command_name, _, diagnostic = line.partition(": ")
            status = re.match(r"\('([a-z_]+)',", diagnostic)
            stderr.append([command_name, *([status[1]] if status else diagnostic.split(": ", 1))])
        return self.evidence(
            "cli", (role, command, capture, *args), code=result.returncode, stdout=stdout,
            stderr=[[evidence_text(field) for field in row] for row in stderr],
            source="same" if self.inventory(source) == before_src else "changed",
            destination="same" if self.inventory(dest) == before_dest else "changed",
        )

    def point(self, role, name, alias):
        try:
            return super().point(role, name, alias)
        except core.Error as error:
            status, _, _ = error.args
            return self.evidence("point", (role, name, alias), code=1, stderr=[["point", status]])

    def ref(self, role, name, remote):
        return self.read("ref", (role, name, remote), lambda txn:
                         (core.txn_tracking_ref_get(txn, remote.encode(), name.encode()) if remote
                          else core.txn_ref_get(txn, name.encode())).hex())

    def commit(self, role, alias):
        def observe(txn):
            core.txn_get_object(txn, core.REC_COMMIT, self.ids[alias])
            return self.ids[alias].hex()

        return self.read("commit", (role, alias), observe)

    def read(self, op, args, observe):
        try:
            with transaction(self.repo(args[0])) as txn:
                value = observe(txn)
        except core.Error as error:
            status, _, _ = error.args
            return self.evidence(op, args, code=1, stderr=[[op, status]])
        return self.evidence(op, args, stdout=[[value]])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    for name in ("example", "scanner", "histories", "rules", "filesystem_histories", "filesystem_rules"):
        parser.add_argument(name, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)

    class Processes:
        def history(self, directory):
            return nullcontext(RecordedScaleHistory(directory, args.example, args.scanner))

    with TemporaryDirectory(prefix="dml-recorded-scale-ssh-") as tmp:
        directory = Path(tmp)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", ["init"])
        evidence = [{**replay_history(Processes(), directory / f"history-{i}", history), "scenario": i}
                    for i, history in enumerate(histories)]
        state = evaluate(quint, args.rules, directory, evidence,
                         [args.histories, args.filesystem_histories, args.filesystem_rules])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"recorded scale SSH replay failed: {error}") from error

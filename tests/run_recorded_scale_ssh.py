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

from recorded_call_fixtures import put, transaction, view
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
    if "calls" not in report:
        return [[key, evidence_text(str(value))] for key, value in sorted(report.items())]
    return [[report["commit"], report["request_commit"], report["producer_commit"],
             report["expected_main"] or "absent"],
            *([call["implementation"], str(call["result"]["value"])] for call in report["calls"])]


class RecordedScaleHistory(FilesystemHistory):
    def __init__(self, directory, example, scanner):
        super().__init__(directory, example, scanner)
        self.operations.update(cli=self.cli, lost_cli=self.lost_cli, ref=self.ref, commit=self.commit,
                               pin=self.pin, track=self.track, receipt_graph=self.receipt_graph,
                               clone_receipt=self.clone_receipt)
        self.relay = Path(__file__).with_name("ssh_sync_transport.py")

    def cli(self, role, command, capture, *args):
        return self._cli(False, role, command, capture, *args)

    def lost_cli(self, role, command, capture, *args):
        return self._cli(True, role, command, capture, *args)

    def _cli(self, discard_reply, role, command, capture, *args):
        local, worker = self.repo("sender"), self.repo("receiver")
        repo = self.repo(role)
        source, dest = ((local, worker) if role == "receiver" or command == "push-scale-request"
                        else (worker, local))
        hidden_source = source.with_suffix(".hidden")
        before_src = (self.inventory(source), self.inventory(hidden_source))
        before_dest = self.inventory(dest)
        data = dest / "data.mdb"
        compare_bytes = command in ("publish-tracked-scale", "publish-requested-scale", "inspect") and data.exists()
        before_bytes = data.read_bytes() if compare_bytes else None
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
        # Wait for the real command even when its acknowledgment is deliberately lost.
        result = subprocess.run([sys.executable, "-B", *invocation], env=env, stderr=subprocess.PIPE,
                                stdout=subprocess.DEVNULL if discard_reply else subprocess.PIPE,
                                text=True, encoding="utf-8", timeout=30)
        rows = [report_rows(line) if command in ("inspect", "inspect-tracked-scale")
                else [[evidence_text(line)]] for line in (result.stdout or "").splitlines()]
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
        destination = "same" if self.inventory(dest) == before_dest else "changed"
        if destination == "same" and compare_bytes and data.read_bytes() != before_bytes:
            destination = "bytes_changed"
        return self.evidence(
            "lost_cli" if discard_reply else "cli", (role, command, capture, *args), code=result.returncode,
            stdout=stdout, stderr=[[evidence_text(field) for field in row] for row in stderr],
            source="same" if (self.inventory(source), self.inventory(hidden_source)) == before_src else "changed",
            destination=destination,
        )

    def pin(self, role, name, alias):
        with transaction(self.repo(role), core.TXN_WRITE) as txn:
            core.txn_ref_create(txn, name.encode(), self.ids[alias])
            core.txn_commit(txn)
        return self.evidence("pin", (role, name, alias))

    def track(self, role, remote, name, alias, old):
        # A local fixture edit after disconnect: create or replace tracking by
        # the same guarded public import the network client uses.
        repo = core.repo_open(self.repo(role), False)
        try:
            bundle = core.repo_export_commit(repo, self.ids[alias])
            expected = self.ids[old] if old else None
            root = core.repo_import_commit_tracking(repo, bundle, remote.encode(), name.encode(), expected)
        finally:
            core.repo_close(repo)
        return self.evidence("track", (role, remote, name, alias, old), stdout=[[root.hex()]])

    def receipt_graph(self, role, ref, capture, *names):
        with transaction(self.repo(role)) as txn:
            commit = core.txn_ref_get(txn, ref.encode())
            _, tree, parents = view(txn, core.REC_COMMIT, commit)
            tree_view, _, entries = view(txn, core.REC_TREE, tree)
            dag, entry = core.object_view_entry(tree_view, 0)
            _, root, count = view(txn, core.REC_DAG, dag)
            rows = [[commit.hex(), str(parents), str(entries), entry.decode("ascii"), str(count)]]
            for name in names:
                node = core.txn_lookup_node(txn, dag, name.encode())
                packed = core.txn_get_object(txn, core.REC_NODE, node)
                _, target, _ = core.object_decode(packed)
                value, kind = core.datum_decode(core.txn_get_datum(txn, target))
                edge = "literal" if packed == core.object_encode(core.REC_NODE, core.NODE_LITERAL, target) else "other"
                rows.append([name, "root" if node == root else "binding", edge, str(kind),
                             evidence_text(value.decode("ascii"))])
        if capture:
            self.ids[capture] = commit
        return self.evidence("receipt_graph", (role, ref, capture, *names), stdout=rows)

    def clone_receipt(self, role, source, output, root_name, parent_alias, *names):
        with transaction(self.repo(role), core.TXN_WRITE) as txn:
            original = core.txn_ref_get(txn, source.encode())
            _, tree, _ = view(txn, core.REC_COMMIT, original)
            tree_view, _, _ = view(txn, core.REC_TREE, tree)
            dag, entry = core.object_view_entry(tree_view, 0)
            root = core.txn_lookup_node(txn, dag, root_name.encode())
            fields = [field for name in names for field in (name.encode(), core.txn_lookup_node(txn, dag, name.encode()))]
            cloned = put(txn, core.REC_DAG, root, *fields)
            tree = put(txn, core.REC_TREE, entry, cloned)
            parents = (self.ids[parent_alias],) if parent_alias else ()
            commit = put(txn, core.REC_COMMIT, tree, *parents)
            core.txn_ref_create(txn, output.encode(), commit)
            core.txn_commit(txn)
        return self.evidence("clone_receipt", (role, source, output, root_name, parent_alias, *names))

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
    parser.add_argument("extra_modules", type=absolute_path, nargs="*")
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
                         [args.histories, args.filesystem_histories, args.filesystem_rules, *args.extra_modules])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"recorded scale SSH replay failed: {error}") from error

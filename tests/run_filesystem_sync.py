"""Observe filesystem sync and local apply using real repositories."""

import argparse
from collections import deque
from contextlib import nullcontext
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core

from recorded_call_fixtures import literal, put, transaction, view
from run_histories import (
    absolute_path,
    add_quint_arguments,
    check_verdicts,
    evaluate,
    quint_command,
    read_histories,
    replay_history,
)
from workflow_python import evidence_text


class FilesystemHistory:
    def __init__(self, directory, example, scanner):
        self.directory = directory
        self.example = example
        self.scanner = scanner
        self.ids = {}
        self.operations = {
            "init_repo": self.init_repo,
            "seed": self.seed,
            "point": self.point,
            "unpin": self.unpin,
            "sync": self.sync,
            "tip": self.tip,
            "inspect_tracking": self.inspect_tracking,
            "apply_tracking": self.apply_tracking,
            "hide": self.hide,
            "collect": self.collect,
            "inspect": self.inspect,
        }

    def repo(self, role):
        if role not in ("sender", "receiver"):
            raise ValueError(f"unknown repository role: {role}")
        return self.directory / role

    @staticmethod
    def evidence(op, args, *, code=0, stdout=(), stderr=(), source="unobserved", destination="unobserved"):
        return {"op": op, "args": list(args), "code": code, "stdout": list(stdout),
                "stderr": list(stderr), "source": source, "destination": destination}

    def inventory(self, repo):
        if not repo.exists():
            return None
        return subprocess.run([self.scanner, repo], check=True, capture_output=True, timeout=30).stdout

    def snapshot(self, *repos, committed=False):
        states = []
        for repo in repos:
            data = repo / "data.mdb"
            if not data.is_file():
                states.append(("missing data.mdb" if repo.exists() else None, None))
            else:
                states.append((self.inventory(repo), data.read_bytes() if committed else None))
        return states

    @staticmethod
    def change(before, after):
        if any(left[0] != right[0] for left, right in zip(before, after)):
            return "changed"
        return "same" if before == after else "bytes_changed"

    def init_repo(self, role):
        core.repo_close(core.repo_open(self.repo(role), True))
        return self.evidence("init_repo", (role,))

    def seed(self, role, ref, alias, value, *parents):
        with transaction(self.repo(role), core.TXN_WRITE, create=True) as txn:
            node = literal(txn, core.DATUM_I64, int(value))
            dag = put(txn, core.REC_DAG, node)
            tree = put(txn, core.REC_TREE, b"snapshot", dag)
            tip = put(txn, core.REC_COMMIT, tree, *(self.ids[parent] for parent in parents))
            core.txn_ref_create(txn, ref.encode(), tip)
            core.txn_commit(txn)
        # Expectation arguments come from independent seeds, never transfer receipts.
        self.ids[alias] = tip
        return self.evidence("seed", (role, ref, alias, value, *parents), stdout=[[tip.hex()]])

    def point(self, role, ref, alias):
        with transaction(self.repo(role), core.TXN_WRITE) as txn:
            core.txn_ref_update(txn, ref.encode(), self.ids[alias])
            core.txn_commit(txn)
        return self.evidence("point", (role, ref, alias))

    def unpin(self, role, ref, alias):
        with transaction(self.repo(role), core.TXN_WRITE) as txn:
            core.txn_ref_delete_expected(txn, ref.encode(), self.ids[alias])
            core.txn_commit(txn)
        return self.evidence("unpin", (role, ref, alias))

    def argument(self, name):
        return self.ids[name].hex() if name in self.ids else name

    def observed_command(self, op, args, command, src, dest, *, fields=False, committed=False):
        before_source = self.snapshot(src, committed=committed)
        before_dest = self.snapshot(dest, committed=committed)
        result = subprocess.run([sys.executable, "-B", self.example, *command], capture_output=True,
                                text=True, encoding="utf-8", timeout=30)
        return self.evidence(
            op, args, code=result.returncode,
            stdout=[[evidence_text(field) for field in (line.split(" ") if fields else [line])]
                    for line in result.stdout.splitlines()],
            stderr=[[evidence_text(field) for field in line.split(": ", 2)] for line in result.stderr.splitlines()],
            source=self.change(before_source, self.snapshot(src, committed=committed)),
            destination=self.change(before_dest, self.snapshot(dest, committed=committed)),
        )

    def sync(self, direction, source, ref, destination, target, expected, selected=None):
        src, dest = self.repo(source), self.repo(destination)
        cli = ["push" if direction == "push-id" else direction, src]
        if direction != "push-id":
            cli.append(ref)
        cli.extend((dest, target, self.argument(expected)))
        args = (direction, source, ref, destination, target, expected)
        if selected is not None:
            cli.extend(("--source-id", self.argument(selected)))
            args += (selected,)
        return self.observed_command("sync", args, cli, src, dest,
                                     committed=selected is not None or direction == "push-id")

    def tip(self, role, ref):
        repo = self.repo(role)
        other = self.repo("receiver" if role == "sender" else "sender")
        return self.observed_command("tip", (role, ref), ("tip", repo, ref), repo, other, committed=True)

    def inspect_tracking(self, remote, ref, head):
        src, dest = self.repo("sender"), self.repo("receiver")
        return self.observed_command("inspect_tracking", (remote, ref, head), ("inspect", dest, remote, ref, head),
                                     src, dest, fields=True)

    def apply_tracking(self, remote, ref, selected, head, expected):
        src, dest = self.repo("sender"), self.repo("receiver")
        return self.observed_command("apply_tracking", (remote, ref, selected, head, expected),
                                     ("apply", dest, remote, ref, self.argument(selected), head, self.argument(expected)),
                                     src, dest)

    def hide(self, role):
        path = self.repo(role)
        path.rename(path.with_suffix(".hidden"))
        return self.evidence("hide", (role,), stdout=[["present" if path.exists() else "absent"]])

    def collect(self, role):
        with transaction(self.repo(role), core.TXN_WRITE) as txn:
            removed = core.txn_collect_garbage(txn)
            core.txn_commit(txn)
        return self.evidence("collect", (role,), stdout=[[str(removed)]])

    def inspect(self, role, ref, remote):
        args = (role, ref, remote)
        try:
            with transaction(self.repo(role)) as txn:
                tip = (core.txn_tracking_ref_get(txn, remote.encode(), ref.encode()) if remote
                       else core.txn_ref_get(txn, ref.encode()))
                rows = [[tip.hex()]] + self.lineage(txn, tip)
        except core.Error as error:
            status, _, detail = error.args
            return self.evidence("inspect", args, code=1, stderr=[["inspect", status, evidence_text(detail)]])
        return self.evidence("inspect", args, stdout=rows)

    @staticmethod
    def lineage(txn, tip):
        pending = deque([tip])
        seen = set()
        rows = []
        while pending:
            commit = pending.popleft()
            if commit in seen:
                continue
            seen.add(commit)
            commit_view, tree, count = view(txn, core.REC_COMMIT, commit)
            parents = [core.object_view_parent(commit_view, i) for i in range(count)]
            pending.extend(parents)
            tree_view, _, entries = view(txn, core.REC_TREE, tree)
            dag, entry = core.object_view_entry(tree_view, 0)
            _, root, _ = view(txn, core.REC_DAG, dag)
            _, datum, _ = view(txn, core.REC_NODE, root)
            payload, kind = core.datum_decode(core.txn_get_datum(txn, datum))
            value = str(int.from_bytes(payload, "little", signed=True)) if kind == core.DATUM_I64 else "not I64"
            rows.append([commit.hex(), str(entries), entry.hex(), value, *(parent.hex() for parent in parents)])
        return rows


class Processes:
    def __init__(self, example, scanner):
        self.example = example
        self.scanner = scanner

    def history(self, directory):
        return nullcontext(FilesystemHistory(directory, self.example, self.scanner))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    for name in ("example", "scanner", "histories", "rules"):
        parser.add_argument(name, type=absolute_path)
    args = parser.parse_args()
    quint = quint_command(args)
    with TemporaryDirectory(prefix="dml-filesystem-sync-") as tmp:
        directory = Path(tmp)
        histories = read_histories(quint, args.histories, directory / "histories.itf.json", ["init"])
        processes = Processes(args.example, args.scanner)
        evidence = [{**replay_history(processes, directory / f"history-{i}", history), "scenario": i}
                    for i, history in enumerate(histories)]
        state = evaluate(quint, args.rules, directory, evidence, [args.histories])
        check_verdicts(histories, evidence, state)


if __name__ == "__main__":
    try:
        main()
    except (OSError, TypeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        raise SystemExit(f"filesystem sync replay failed: {error}") from error

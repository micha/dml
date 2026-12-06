"""Repository observations shared by recorded scale path/SSH workflows."""

from collections import deque
import subprocess

from daggerml import core
from recorded_call_fixtures import literal, put, transaction, view
from workflow_python import evidence_text


class RecordedTransportHistory:
    def __init__(self, directory, example, scanner):
        self.directory, self.example, self.scanner = directory, example, scanner
        self.ids = {}
        self.operations = {name: getattr(self, name) for name in
                           ("init_repo", "seed", "point", "unpin", "hide", "collect", "inspect")}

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
        pending, seen, rows = deque([tip]), set(), []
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

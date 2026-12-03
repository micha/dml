"""Observe new-process filesystem full-sync workflows; Quint owns verdicts."""
import argparse
import json
from contextlib import contextmanager
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

from daggerml import core
from daggerml._sync_files import MAP_SIZE
from recorded_call_fixtures import literal, put
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command


_open_repositories = set()


@contextmanager
def repo(path, create=False):
    physical = Path(path).resolve()
    if physical in _open_repositories:
        raise ValueError("fixture must not open one physical repository twice in this process")
    # Concurrent readers/writers use the same explicit map capacity. In
    # particular, Windows LMDB must not resize beneath an existing mapping.
    handle = core.repo_open(path, create, MAP_SIZE)
    _open_repositories.add(physical)
    try:
        yield handle
    finally:
        try:
            core.repo_close(handle)
        finally:
            _open_repositories.remove(physical)


def seed(source):
    with repo(source, True) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        ids = {}
        try:
            for label, value, parents in (("base", 1, ()), ("side", 2, ()), ("merge", 3, ("side", "base"))):
                node = literal(txn, core.DATUM_I64, value)
                dag = put(txn, core.REC_DAG, node)
                tree = put(txn, core.REC_TREE, b"snapshot", dag)
                ids[label] = put(txn, core.REC_COMMIT, tree, *(ids[parent] for parent in parents))
                core.txn_ref_create(txn, label.encode(), ids[label])
            # A different root adds only one commit. All fifteen original
            # frame hashes are shared, but its exact stream scope is different.
            ids["next"] = put(txn, core.REC_COMMIT, tree, ids["merge"])
            core.txn_ref_create(txn, b"next", ids["next"])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        base = core.repo_export_commit(handle, ids["base"])
    return ids, base


def run(directory, scanner, example):
    source, remote, local = (directory / role for role in ("source", "remote", "local"))
    state, fetched = directory / "push-state", directory / "fetch-state"
    next_state = directory / "next-state"
    ids, base = seed(source)
    aliases = {value.hex(): name for name, value in ids.items()}
    for path in (remote, local):
        with repo(path, True) as handle:
            core.repo_import_commit_expected(handle, base, b"main", None)
            txn = core.txn_begin(handle, core.TXN_WRITE)
            try:
                core.txn_ref_create(txn, b"other", ids["base"])
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def alias(value):
        text = value.hex() if isinstance(value, bytes) else value
        return aliases.get(text, text)

    def ref(path, name, tracking=False):
        with repo(path) as handle:
            txn = core.txn_begin(handle, core.TXN_READ)
            try:
                try:
                    value = (core.txn_tracking_ref_get(txn, b"upstream", name) if tracking
                             else core.txn_ref_get(txn, name))
                except core.Error as error:
                    return error.args[0]
                return alias(value)
            finally:
                core.txn_abort(txn)

    def inventory():
        return tuple(subprocess.run([scanner, path], check=True, capture_output=True).stdout for path in (remote, local))

    rows = []

    def scoped_pieces(saved):
        intent_path = saved / "intent.json"
        if not intent_path.exists():
            return {}
        stream = json.loads(intent_path.read_bytes())["stream_sha256"]
        path = remote / ".dml-full-sync-v1" / "snapshots" / stream / "pieces"
        return {piece.name: (piece.stat().st_ino, piece.stat().st_mtime_ns, piece.stat().st_size)
                for piece in path.glob("*") if piece.is_file() and not piece.name.startswith(".")}

    def observe(label, command, snapshot=False, completed=None):
        before = inventory()
        old_review = "unobserved"
        argv = [sys.executable, "-B", *map(str, command)]
        if snapshot:
            # Keep one old reader across the child's publication, then close
            # it before opening a current view in this process. Two MDB_envs
            # for one physical repository in one process are unsupported.
            with repo(remote) as reader:
                old = core.txn_begin(reader, core.TXN_READ)
                try:
                    child = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8", timeout=60)
                    try:
                        old_review = alias(core.txn_ref_get(old, b"review"))
                    except core.Error as error:
                        old_review = error.args[0]
                finally:
                    core.txn_abort(old)
        else:
            child = subprocess.run(argv, capture_output=True, text=True, encoding="utf-8", timeout=60)
        output = child.stdout.strip()
        for identifier, name in aliases.items():
            output = output.replace(identifier, name)
        fields = child.stderr.strip().split(": ")
        status = (fields[1] if fields[0] in ("apply", "inspect", "repository") and len(fields) > 1
                  else fields[-1]) if child.stderr.strip() else ""
        first_pieces, next_pieces = scoped_pieces(state), scoped_pieces(next_state)
        rows.append({"label": label, "code": child.returncode, "output": output.replace("\n", "|"),
                     "snapshotReview": old_review,
                     "status": status, "changed": before != inventory(),
                     "remoteMain": ref(remote, b"main"), "remoteOther": ref(remote, b"other"),
                     "review": ref(remote, b"review"), "nextReview": ref(remote, b"review-next"),
                     "localMain": ref(local, b"main"),
                     "localOther": ref(local, b"other"), "tracking": ref(local, b"review", True),
                     "pieces": len(first_pieces), "nextPieces": len(next_pieces),
                     "sharedPieces": len(first_pieces.keys() & next_pieces.keys()),
                     "reusedNext": sum(next_pieces.get(key) == value for key, value in (completed or {}).items())})

    full = ["-m", "daggerml.full_sync"]
    target = ["--backend", "filesystem", "--repository", remote]
    observe("prepare", [*full, "prepare", source, ids["merge"].hex(), state, "review", "absent", "operation-1", *target])
    observe("paused", [*full, "--piece-budget", "2", "push", state])
    source.rename(directory / "retired-source")
    observe("resumed", [*full, "resume", state], snapshot=True)
    observe("next-prepare", [*full, "prepare", directory / "retired-source", ids["next"].hex(),
                             next_state, "review-next", "absent", "operation-2", *target])
    observe("next-paused", [*full, "--piece-budget", "2", "push", next_state])
    completed_next = scoped_pieces(next_state)
    observe("next-resumed", [*full, "resume", next_state], completed=completed_next)
    observe("fetch", [*full, "fetch", fetched, ids["merge"].hex(), local, "upstream", "review", "absent", *target])
    observe("inspect", [example, "inspect", local, "upstream", "review", "main"])
    observe("stale-apply", [example, "apply", local, "upstream", "review", ids["merge"].hex(), "main", "absent"])
    observe("apply", [example, "apply", local, "upstream", "review", ids["merge"].hex(), "main", ids["base"].hex()])
    with repo(remote) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            core.txn_ref_update(txn, b"review", ids["base"])
            core.txn_ref_delete_expected(txn, b"review-next", ids["next"])
            core.txn_collect_garbage(txn)
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    shutil.rmtree(state / "data")
    observe("historical-lookup", [*full, "lookup", state])
    observe("historical-resume", [*full, "resume", state])
    # Preserve the seal: changed exact intent must reject before submission.
    from daggerml._sync_files import encoded, read_json
    intent = read_json(state / "intent.json")
    intent["root"] = ids["base"].hex()
    (state / "intent.json").write_bytes(encoded(intent))
    observe("changed-intent", [*full, "resume", state])
    return {"attempts": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("example", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-full-sync-replay-") as tmp:
        directory = Path(tmp)
        observations = [run(directory, args.scanner.absolute(), args.example.absolute())]
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        histories = [[{"op": row["label"], "args": []} for row in observations[0]["attempts"]]]
        check_verdicts(histories, observations, verdicts)
    print("new-process full-sync filesystem workflow accepted by Quint")


if __name__ == "__main__":
    main()

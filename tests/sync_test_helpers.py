"""Shared repository/history fixtures for current incremental workflow tests."""

from contextlib import contextmanager
from pathlib import Path

from daggerml import core
from daggerml._sync_files import MAP_SIZE
from native_stream_helpers import export_commit
from recorded_call_fixtures import literal, put

_open_repositories = set()


@contextmanager
def repo(path, create=False):
    physical = Path(path).resolve()
    if physical in _open_repositories:
        raise ValueError("fixture must not open one physical repository twice in this process")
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
            ids["next"] = put(txn, core.REC_COMMIT, tree, ids["merge"])
            core.txn_ref_create(txn, b"next", ids["next"])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
        base = export_commit(handle, ids["base"])
    return ids, base

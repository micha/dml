"""M1 installed consumer: bootstrap, native readback, pinned refs and close."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core


def main():
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "repo"
        with dml.open(path, create=True) as repo:
            main = repo.refs.heads["main"]
            assert list(repo.refs.heads) == ["main"]
            assert list(main) == [] and main.parents == ()
            repo.refs.heads["copy"] = main.commit
            assert repo.refs.heads.pop("copy") == main.commit
            tx = core.txn_begin(repo._handle, core.TXN_WRITE)
            try:
                datum = core.txn_put_datum(tx, core.datum_encode(core.DATUM_STRING, b"hello"))
                node = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, datum))
                dag = core.txn_put_object(tx, core.REC_DAG,
                                          core.object_encode(core.REC_DAG, node, b"a", node))
                tree = core.txn_put_object(tx, core.REC_TREE,
                                           core.object_encode(core.REC_TREE, b"greeting", dag))
                commit = core.txn_put_object(tx, core.REC_COMMIT,
                                             core.object_encode(core.REC_COMMIT, tree, main.id))
                core.txn_ref_update(tx, b"main", commit)
                core.txn_commit(tx)
            finally:
                core.txn_abort(tx)
            assert list(main) == []  # The original handle remains pinned.
            try:
                main.delete()
            except dml.ConflictError:
                pass
            else:
                raise AssertionError("stale head delete unexpectedly succeeded")
            current = repo.refs.heads["main"]
            assert current["greeting"].value == "hello"
            assert current["greeting"].dag["a"].value == "hello"
            assert current.parents == (main.commit,)
            assert not hasattr(current.commit, "dag") and not hasattr(current.commit, "merge")
            current.delete()
        with dml.open(path, create=True) as repo:
            assert list(repo.refs.heads) == []
    print("Installed porcelain M1 foundations smoke passed")


if __name__ == "__main__":
    main()

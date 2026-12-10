"""Exact original Spike 1 acceptance flow against an isolated installed wheel."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "repo"
    with dml.open(path, create=True) as repo:
        # Original handoff acceptance snippet, with only its repository path changed.
        assert list(repo.refs.heads) == ["main"]
        assert list(repo.refs.heads["main"]) == []
        repo.refs.heads["exp"] = repo.refs.heads["main"]
        branch = repo.refs.heads["exp"]
        with branch.dag("greeting") as dag:
            dag["a"] = "hello"
            b = dag.put("world")
            dag["c"] = [dag["a"], "dml", b]
            dag.commit([*dag["c"], "!"])
        g = branch["greeting"]
        assert g.value == ["hello", "dml", "world", "!"]
        h = branch["greeting"].dag
        assert h["a"].value == "hello"
        assert h["c"][0].value == "hello"
        assert list(h) == ["a", "c"]
        parent = branch.parents[0]
        assert not hasattr(parent, "dag")
        main = repo.refs.heads["main"]
        with main.dag("loud") as dag:
            dag.commit([*branch["greeting"], "!!"])
        assert main["loud"].value == ["hello", "dml", "world", "!", "!!"]
        merged = main.merge(branch)
        assert len(merged.parents) == 2
        assert set(main) == {"greeting", "loud"}
        del repo.refs.heads["exp"]

        # Extra boundary checks do not replace or abbreviate the exact flow above.
        assert not repo.refs.index
        repo.refs.heads["lifecycle"] = main
        lifecycle = repo.refs.heads["lifecycle"]
        active = lifecycle.dag("standalone")
        node = active.put("durable immediately")
        assert len(node._id) == 16
        assert repo.refs.index[active.index_name].parents == (main.commit,)
        active.abort()
        try:
            with lifecycle.dag("unfinished") as unfinished:
                unfinished["step"] = "completed"
        except dml.InvalidStateError:
            pass
        else:
            raise AssertionError("unsealed clean exit silently aborted")
        assert lifecycle["unfinished"].error.type.endswith(".InvalidStateError")
        assert lifecycle["unfinished"].dag["step"].value == "completed"
        assert not repo.refs.index
        del repo.refs.heads["lifecycle"]
        try:
            h.value
        except AttributeError:
            pass
        else:
            raise AssertionError("Dag unexpectedly exposes .value")
        assert merged.parents[1] == branch.commit
        assert merged.parents[0]["loud"].value[-1] == "!!"
        assert list(merged.parents[0]) == ["loud"]  # Composition stayed linear.
        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        assert main["greeting"].dag["c"][0].value == "hello"
        assert main["loud"].value[-1] == "!!"
        with repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
        for field in ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges"):
            assert report[field] == 0, report
    with dml.open(path) as repo:
        main = repo.refs.heads["main"]
        assert set(main) == {"greeting", "loud"}
        assert len(main.parents) == 2
        assert main["greeting"].value == ["hello", "dml", "world", "!"]
        assert main["loud"].value[-1] == "!!"
print("Installed full Spike 1 acceptance smoke passed")

"""M3 isolated installed-wheel acceptance flow; graph merge remains deferred."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "repo"
    with dml.open(path, create=True) as repo:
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
        h = g.dag
        assert h["a"].value == "hello"
        assert h["c"][0].value == "hello"
        assert h["c"].dag is None
        assert list(h) == ["a", "c"]
        assert not hasattr(h, "value")
        assert not hasattr(branch.parents[0], "dag")
        main = repo.refs.heads["main"]
        with main.dag("loud") as dag:
            dag["lossless"] = dml.Map([(True, "bool"), (1, "int"), ([1], "list")])
            dag["set"] = dml.Set([dag.put(True), 1, [1]])
            dag["wide"] = [dag.put(index) for index in range(55)]
            dag.commit([*g, "!!"])
        assert main["loud"].value == ["hello", "dml", "world", "!", "!!"]
        mapping = main["loud"].dag["lossless"]
        try:
            mapping.value
        except ValueError:
            pass
        else:
            raise AssertionError("lossy native MAP silently decoded")
        assert len(list(mapping.items())) == 3
        assert mapping[True].value == "bool"
        assert mapping[1].value == "int"
        assert mapping[[1]].value == "list"
        assert len(list(main["loud"].dag["set"])) == 3
        assert len(list(main["loud"].dag["wide"])) == 55
        # The retained source DAG is not a commit parent of main's new commit.
        del repo.refs.heads["exp"]
        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        assert g.dag["a"].value == "hello"
        assert main["loud"].value[-1] == "!!"
        with repo._transaction() as tx:
            report, unreachable = core.txn_check_integrity(tx, True)
            assert unreachable == [], unreachable
            for field in ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges"):
                assert report[field] == 0, report
        assert not hasattr(main, "merge")
    with dml.open(path) as repo:
        assert repo.refs.heads["main"]["loud"].value[-1] == "!!"
print("Installed porcelain M3 collections smoke passed")

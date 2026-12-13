"""Installed-consumer smoke for Spike 2 M1 local tags only (not full Spike 2)."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core


with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory).resolve(strict=True)
    source = directory / "source"
    compact = directory / "compact"
    with dml.open(source, create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("greeting") as dag:
            dag.commit("hello tags")
        repo.refs.tags["v0"] = main
        repo.refs.tags["alias"] = main.commit
        v0, alias = repo.refs.tags["v0"], repo.refs.tags["alias"]
        assert v0 == alias and (v0.tag_name, alias.tag_name) == ("v0", "alias")
        assert not hasattr(v0, "dag")
        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)  # Drop superseded WIP wrappers first.
        del repo.refs.heads["main"]
        with repo._transaction(write=True) as tx:
            assert core.txn_collect_garbage(tx) == 0
        assert v0["greeting"].value == "hello tags"
        core.repo_compact(repo._handle, compact)
    with dml.open(compact) as repo:
        assert list(repo.refs.heads) == []
        assert list(repo.refs.tags) == ["alias", "v0"]
        assert repo.refs.tags["v0"]["greeting"].value == "hello tags"
        assert repo.refs.tags.pop("v0").tag_name == "v0"
        del repo.refs.tags["alias"]
        with repo._transaction(write=True) as tx:
            assert core.txn_collect_garbage(tx) > 0
print("Spike 2 M1 installed local tags smoke passed")

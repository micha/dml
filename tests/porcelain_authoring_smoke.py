"""Installed write-through authoring, index inspection and terminal lifecycle."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core, builtin, calls, remotes, cli


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "repo"
    with dml.open(path, create=True) as repo:
        head = repo.refs.heads["main"]
        with head.dag("greeting") as dag:
            dag["a"] = "hello"
            b = dag.put("world")
            dag["alias"] = b
            dag.commit(["hello", "world", dml.Uri("HTTP://EXAMPLE.COM/a")])
        original = head["greeting"]
        assert original.value == ["hello", "world", dml.Uri("http://example.com/a")]
        assert original.dag["alias"].value == "world"
        with head.dag("copy") as dag:
            dag["source"] = original
            dag["map"] = dml.Map([([1], "unhashable")])
            dag["set"] = dml.Set([True, 1, 1.0])
            dag.commit(original)
        assert head["copy"].dag["source"].dag["a"].value == "hello"
        for name in ("map", "set"):
            try:
                head["copy"].dag[name].value
            except ValueError:
                pass
            else:
                raise AssertionError("lossy native collection silently decoded")
        base = head.commit
        standalone = head.dag("durable")
        initial = repo.refs.index[standalone.index_name]
        assert initial.parents == (base,) and list(initial) == ["copy", "durable", "greeting"]
        assert initial["greeting"].value == original.value
        assert initial["greeting"].dag._id == base["greeting"].dag._id
        standalone["a"] = "visible"
        assert len(standalone["a"]._id) == 16
        wip = repo.refs.index[standalone.index_name]
        assert wip.parents == (base,) and list(wip) == ["copy", "durable", "greeting"]
        for name in ("copy", "greeting"):
            assert wip[name].value == base[name].value
            assert wip[name].dag._id == base[name].dag._id
        assert wip["durable"].dag["a"].value == "visible"
        try:
            wip["durable"].value
        except dml.InvalidStateError:
            pass
        else:
            raise AssertionError("unfinished DAG exposes a value")
        standalone.commit(standalone["a"])
        assert standalone.index_name not in repo.refs.index
        replacement_base = head.commit
        replacement = head.dag("durable")
        replacement["step"] = "new value"
        replaced = repo.refs.index[replacement.index_name]
        assert replaced.parents == (replacement_base,)
        assert list(replaced) == ["copy", "durable", "greeting"]
        assert replaced["copy"].dag._id == replacement_base["copy"].dag._id
        assert replaced["copy"].value == replacement_base["copy"].value
        assert replaced["durable"].dag._id != replacement_base["durable"].dag._id
        replacement.abort()
        discarded = head.dag("discarded")
        discarded.put("persisted but discarded")
        before_abort = head.id
        discarded.abort()
        assert head.id == before_abort and discarded.index_name not in repo.refs.index
        try:
            with head.dag("failed") as failed:
                failed["step"] = "completed"
                raise KeyboardInterrupt("installed failure")
        except KeyboardInterrupt:
            pass
        assert head["failed"].error.type == "builtins.KeyboardInterrupt"
        assert head["failed"].dag["step"].value == "completed"
        assert not repo.refs.index
        old = head.commit
        del head["greeting"]
        assert head.parents == (old,)
        assert list(head) == ["copy", "durable", "failed"]
    with dml.open(path) as repo:
        head = repo.refs.heads["main"]
        assert head["copy"].value[0:2] == ["hello", "world"]
        assert head["durable"].value == "visible" and head["failed"].error.message == "installed failure"
        assert not repo.refs.index
print("Installed porcelain write-through authoring smoke passed")

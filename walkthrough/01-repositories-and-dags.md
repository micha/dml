# Lesson 1: Repositories, Branches, and DAGs

> Informative walkthrough. Authoritative spec: [Repository and snapshots](../docs/spec/python.md#repository-and-snapshots), [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring), and [Read-only graph values](../docs/spec/python.md#read-only-graph-values).

A repository stores immutable snapshots; a branch names a selected snapshot.
Publish a named DAG to advance its branch without replacing sibling DAGs.

## Open, publish, and reopen

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "repo"
    with dml.open(path, create=True, default_branch="main",
                  map_size=64 * 1024 * 1024) as repo:
        assert isinstance(repo, dml.Repository)
        main = repo.refs.heads["main"]
        assert isinstance(main, dml.Head)
        assert len(main) == 0 and main.parents == ()
        with main.dag("config") as dag:
            dag.commit({"batch_size": 32})
        with main.dag("train") as dag:
            dag["dataset"] = [1, 2, 3]
            published = dag.commit("trained")
        assert main.commit == published
        assert main["config"].value == {"batch_size": 32}
        assert main["train"].value == "trained"
        del main["train"]                       # publish a snapshot without this DAG
        assert list(main) == ["config"]
        saved_id = main.id
    with dml.open(path) as reopened:
        main = reopened.refs.heads["main"]
        assert main.id == saved_id
        assert main["config"].value == {"batch_size": 32}
```

`create=True` initializes a new repository; opening existing storage does not
recreate deleted branches. `default_branch=None` creates no initial branch.
Keep each physical repository open only once per process, and use its handles
on the thread that opened it.

## Bindings, anonymous Nodes, and DAG views

A binding gives a Node a name inside the DAG; `put` stores a Node without adding
a binding. Reassigning a binding does not mutate the Node it used to select.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("report") as dag:
            assert isinstance(dag, dml.DagBuilder)
            dag["input"] = [2, 3]
            old_input = dag["input"]
            dag["input"] = [5, 8]
            anonymous = dag.put("ready")
            assert isinstance(anonymous, dml.Node)
            assert list(dag) == ["input"]
            assert old_input.value == [2, 3]
            assert old_input.dag is None          # a literal has no named bindings
            dag.commit(anonymous)
        result = main["report"]
        assert result.value == "ready"           # follow the result root
        bindings = result.dag                     # inspect the selected DAG boundary
        assert isinstance(bindings, dml.Dag)
        assert list(bindings) == ["input"]
        assert bindings["input"].value == [5, 8]
        assert not hasattr(bindings, "value")     # Dag is a binding mapping, not a Node
        assert anonymous.value == "ready"         # sealing does not invalidate Nodes
```

## Discard a standalone builder

`head.dag(name)` is active immediately, even without `with`. Call `commit`,
`fail`, or `abort` exactly once to finish it; `abort` leaves the branch unchanged.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    repo = dml.open(Path(tmp) / "repo", create=True)
    main = repo.refs.heads["main"]
    before = main.commit
    draft = main.dag("draft")
    draft["note"] = "not published"
    note = draft["note"]
    draft.abort()
    assert main.commit == before and "draft" not in main
    assert note.value == "not published"          # stored until explicitly collected
    repo.close()
    repo.close()                                 # close is idempotent
    try:
        _ = note.value
    except dml.InvalidStateError:
        pass                                     # graph reads need an open repository
    else:
        raise AssertionError("closed repository accepted a read")
```

Previous: — · [Index](README.md) · [Next: Datums and Collections](02-datums-and-collections.md)

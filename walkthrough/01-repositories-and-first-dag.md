# Lesson 1: Opening a repository, authoring a DAG, and reading it back

> Status: Informative walkthrough. The [Local Python porcelain](../docs/spec/python.md#local-python-porcelain) contract is authoritative for implemented behavior.

## Core objects in this lesson

- **`Repository`** (`dml.open(...)`): owns the LMDB handle; always close it (prefer `with`).
- **`repo.refs.heads`**: mapping of local branch names (`str`) to **`Head`** handles.
- **`Head`**: a handle to a local branch, pinned to the commit it observed.
- **`DagBuilder`** (`head.dag(name)`): a single-use context manager for authoring one DAG.

## Example

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "my-repo"

    # 1. Create a new repository (gets a default "main" branch on an empty root commit)
    with dml.open(path, create=True) as repo:
        assert list(repo.refs.heads) == ["main"]
        main = repo.refs.heads["main"]
        assert list(main) == []             # empty Tree initially

        # 2. Author a DAG and publish it onto `main`
        with main.dag("greeting") as dag:
            c1 = dag.commit("hello, world")

        assert main.commit == c1            # `main` advanced in place
        assert main["greeting"].value == "hello, world"

        # 3. Other DAGs in the Tree are preserved; same name replaces it
        with main.dag("count") as dag:
            dag.commit(42)

        assert list(main) == ["count", "greeting"]
        assert main["count"].value == 42

        # 4. Exiting without commit() is a silent abort (nothing written)
        with main.dag("aborted") as dag:
            pass
        assert "aborted" not in main

        # 5. Delete a DAG entry (publishes a new child commit omitting "count")
        del main["count"]
        assert list(main) == ["greeting"]

    # 6. Reopen later without create=True
    with dml.open(path) as repo:
        main = repo.refs.heads["main"]
        assert main["greeting"].value == "hello, world"
```

## Details worth knowing

- **Bootstrap behavior**: `create=True` creates `default_branch="main"` only when the database did not exist yet. Pass `default_branch="trunk"` to customize the name, or `default_branch=None` for a ref-less repository. Reopening an existing repository with `create=True` never recreates a previously deleted `"main"`.
- **Name rules**: branch names and DAG names must follow the [native name profile](../docs/spec/objects.md#names-and-canonical-ordering) (1–128 ASCII characters matching `[A-Za-z0-9][A-Za-z0-9._-]*`). Invalid names raise `dml.InvalidArgumentError`.
- **Missing lookups**: `repo.refs.heads["nope"]`, `main["nope"]`, and `del main["nope"]` raise `dml.NotFoundError` (a subclass of `KeyError`, so `.get()` and `in` work like normal Python mappings).
- **Single-use builders**: once you exit `with main.dag(...)` or call `dag.commit(...)`, the builder is sealed. Calling `dag.commit(...)` again or re-entering it raises `dml.InvalidStateError`.
- **Closed lifetime**: `repo.close()` is idempotent; reading `main` or any `Node` after the repository closes raises `dml.InvalidStateError`.

---

Next: [Lesson 2: Named bindings, anonymous nodes, and `Node` vs. `Dag`](02-bindings-nodes-and-dags.md)

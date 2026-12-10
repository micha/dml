# Lesson 7: Optimistic concurrency (CAS), short transactions, typed errors, and scope

> Status: Informative walkthrough. The [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring) and [Typed errors](../docs/spec/python.md#typed-errors) sections are authoritative for implemented behavior.

Each builder operation uses a short transaction; no write transaction stays open while user Python runs. Completed writes are durable through a local `refs.index` pointer. Publishing checks both the original branch tip and the expected index pointer.

## Example 1: Pinned handles, CAS conflicts, and rollback

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        h1 = repo.refs.heads["main"]
        h2 = repo.refs.heads["main"]
        with h1.dag("work") as dag:
            dag.commit("from h1")
        assert h1.id != h2.id                 # h2 remains pinned

        stale = h2.dag("work")                # standalone, immediately active
        persisted = stale.put("from stale h2")
        try:
            stale.commit(persisted)
        except dml.ConflictError as err:
            assert err.status == "invalid_state"
            assert isinstance(err.native_code, int)
            assert err.detail
            assert persisted.value == "from stale h2"
            assert stale.index_name in repo.refs.index
            stale.abort()                     # release WIP without moving h2
        else:
            raise AssertionError("expected ConflictError")

        h2 = repo.refs.heads["main"]           # explicit fresh observation
        with h2.dag("outer") as outer:
            outer["a"] = 1
            with h2.dag("inner") as inner:
                inner.commit(2)
            try:
                outer.commit(3)                # base captured at construction
            except dml.ConflictError:
                outer.abort()
            else:
                raise AssertionError("expected interleaving conflict")

        # Invalid aliases reject on assignment, without changing the WIP snapshot.
        missing = dml.Node(repo, b"x" * 16)
        with h2.dag("recoverable") as dag:
            before = repo.refs.index[dag.index_name]
            try:
                dag["bad"] = missing
            except dml.NotFoundError:
                assert repo.refs.index[dag.index_name] == before
                dag["bad"] = "fixed"
                dag.commit("recovered")
            else:
                raise AssertionError("expected NotFoundError")
        assert h2["recoverable"].value == "recovered"
```

## Example 2: Live WIP inspection and automatic error DAGs

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        dag = main.dag("train")
        dag["dataset"] = [1, 2, 3]
        wip = repo.refs.index[dag.index_name]
        assert wip.parents == (main.commit,)
        assert wip["train"].dag["dataset"].value == [1, 2, 3]
        try:
            _ = wip["train"].value
        except dml.InvalidStateError:
            pass                              # no final result yet
        else:
            raise AssertionError("WIP root must not expose a value")
        dag.commit([*dag["dataset"], 4])       # lazy projections flush in one txn
        assert dag.index_name not in repo.refs.index

        try:
            with main.dag("failed") as dag:
                dag["step"] = "completed"
                raise ValueError("bad learning rate")
        except ValueError:
            pass                              # original exception propagates
        failed = main["failed"]
        assert failed.dag["step"].value == "completed"
        assert failed.error.type == "builtins.ValueError"
        try:
            _ = failed.value
        except dml.DagExecutionError as err:
            assert err.error == failed.error
        else:
            raise AssertionError("failed DAG must reject value access")

        # Error data is reusable; commit(failed) itself would reject.
        with main.dag("batch") as dag:
            dag["previous"] = failed
            dag.commit([main["train"], failed])
        assert isinstance(main["batch"].value[1], dml.Error)

        try:
            with main.dag("missing_terminal"):
                pass
        except dml.InvalidStateError:
            assert main["missing_terminal"].error is not None
        else:
            raise AssertionError("clean exit must call commit, fail or abort")
```

## Transaction and lifetime details

- `put` and assignment freeze input first, then persist the value and update the WIP snapshot atomically. Anonymous and overwritten Nodes stay pinned until a terminal method releases the index.
- `commit` and `fail` atomically publish a full Tree, advance the branch, and delete the expected index ref. A failed transaction leaves the previous durable snapshot unchanged; it does not undo earlier successful `put` calls.
- `abort` only deletes the expected index ref. Already-written Nodes remain readable until unreachable native objects are collected.
- An unhandled `BaseException`, including `KeyboardInterrupt` or `SystemExit`, calls `fail` on context exit. A post-terminal exception causes no extra write.
- If automatic error publication fails, the builder seals and preserves its index when still present. A writable stale-head failure updates the WIP envelope with the error. The publication failure propagates with the original exception as `__context__`.
- Hard crashes leave the index durable. Inspect completed bindings, then explicitly release abandoned work with `del repo.refs.index[name]` or `.pop(name)`; index refs are never synchronized remotely.
- CAS guards are value-based, not generation/ABA guards. Porcelain does not silently retry branch publication.

## Typed error hierarchy

Every porcelain and translated native error inherits from `dml.DmlError(RuntimeError)` and carries `.status`, `.native_code`, and `.detail`:

```text
DmlError (RuntimeError)
├── NotFoundError          (also KeyError)
├── InvalidArgumentError   (also ValueError)
├── InvalidStateError      (closed repo, sealed builder, WIP root access)
│   └── ConflictError      (stale/deleted Head/index/Remote; tracking CAS)
│       └── MergeConflictError (ff_only divergence; strict merge ambiguity)
├── DagExecutionError      (failed DAG value access; carries .error)
├── IntegrityError
├── MapFullError
├── StorageError
├── OutcomeUnknownError    (inspect err.operation — Lesson 11)
└── PausedError            (resume err.operation — Lesson 11)
```

`dml.Error` is a frozen value, not a Python exception. `dag.fail` accepts an `Error`, a `BaseException`, or a string; a string records a `builtins.RuntimeError` error value.

## Scope

Lessons 1–7 cover local authoring, values, and merge. Lessons 8–11 cover tags, descriptors, tracking, synchronization, and operation recovery. [Lesson 12](12-write-through-durability-and-index.md) explores durable WIP snapshots and GC; [Lesson 13](13-errors-and-error-dags.md) distinguishes successful `Error` data from failed DAG control flow. Native maintenance remains explicit through `daggerml.core`; porcelain `func`, closures, reuse, and maintenance helpers remain deferred.

---

Previous: [Lesson 6: Guarded local merging (`Head.merge`)](06-guarded-local-merge.md) | Next: [Lesson 8: Local tags (`repo.refs.tags`) and tag snapshot origin](08-local-tags-and-tag-origin.md)

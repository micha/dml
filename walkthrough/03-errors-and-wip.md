# Lesson 3: Error Values, Failed DAGs, and Durable WIP

> Informative walkthrough. Authoritative spec: [Exact literal datum input](../docs/spec/python.md#exact-literal-datum-input), [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring), and [Typed errors](../docs/spec/python.md#typed-errors).

An `Error` value is ordinary data; a failed DAG records abnormal completion.
Builders also retain durable work-in-progress (WIP) snapshots independently of branch publication.

## Error data and explicit failure

`Error.from_exception` captures qualified type, message, traceback, explicit cause,
and unsuppressed implicit context. The `cause` and `context` fields hold nested
`Error` values; for constructed errors, `.payload` returns a fresh field dictionary.
Native errors with arbitrary payloads preserve those payloads instead, as described
in [datum decoding](../docs/spec/python.md#exact-literal-datum-input).

```python
from pathlib import Path
import tempfile

import daggerml as dml

try:
    raise ValueError("bad input")
except ValueError as cause:
    try:
        raise RuntimeError("stopped") from cause
    except RuntimeError as exc:
        captured = dml.Error.from_exception(exc)
assert captured.type == "builtins.RuntimeError"
assert captured.cause.message == "bad input" and captured.context is None
assert "RuntimeError: stopped" in captured.traceback
contextual = dml.Error("example.Failure", "stopped", context=captured)
assert contextual.payload["context"] == captured
with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("data").commit(contextual)
        assert main["data"].error is None and main["data"].value == contextual
        for name, error in (("exception", ValueError("bad input")),
                            ("error", captured), ("string", "stopped")):
            main.dag(name).fail(error)            # BaseException, Error, or str
            assert isinstance(main[name].error, dml.Error)
        failed = main["error"]
        assert failed.error == captured
        try:
            _ = failed.value
        except dml.DagExecutionError as exc:
            assert exc.error == captured
        else:
            raise AssertionError("failed DAG accepted value access")
        assert main["string"].error.type == "builtins.RuntimeError"
```

## Failed members and context exit

A collection may successfully contain failed Nodes as `Error` data while retaining
their graph dependencies. Selecting a failed member restores its failure; passing
that Node to `commit` rejects rather than silently calling `fail`.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        try:
            with main.dag("failed") as dag:
                dag["step"] = "completed"
                raise ValueError("stopped")
        except ValueError:
            pass                                 # exit publishes failure, then propagates
        failed = main["failed"]
        assert failed.dag["step"].value == "completed"
        with main.dag("batch") as dag:
            collection = dag.put(["ok", failed])
            assert collection.value == ["ok", failed.error]
            for access in (lambda: collection[1].value,
                           lambda: dag.commit(failed),
                           lambda: dag.commit(collection[1])):
                try:
                    access()
                except dml.DagExecutionError as exc:
                    assert exc.error == failed.error
                else:
                    raise AssertionError("failed result accepted")
            dag.commit(collection)               # rejected commits leave builder active
        assert main["batch"].error is None
        assert main["batch"][1].error == failed.error
        try:
            with main.dag("unfinished") as dag:
                dag["step"] = "no terminal operation"
        except dml.InvalidStateError:
            assert main["unfinished"].error is not None
        else:
            raise AssertionError("missing terminal operation accepted")
```

Uncaught `BaseException`s, including `KeyboardInterrupt` and `SystemExit`, trigger
error publication on unsealed context exit. A clean exit without a terminal
operation publishes an `InvalidStateError` and raises it; use `abort` to discard.

## Inspect and release durable WIP

Every write updates the builder's local index ref in a short transaction. A fresh
lookup sees the latest snapshot; an earlier `Commit` remains pinned. Index refs
retain completed writes across process interruption, but are not published or synchronized.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "repo"
    with dml.open(path, create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("config").commit({"batch": 32})
        base = main.commit
        draft = main.dag("train")
        run = draft.index_name
        first = repo.refs.index[run]
        draft["done"] = [1, 2]
        latest = repo.refs.index[run]
        assert first.id != latest.id and latest.parents == (base,)
        assert list(first["train"].dag) == []
        assert latest["config"].value == {"batch": 32}
        assert latest["train"].dag["done"].value == [1, 2]
        try:
            _ = latest["train"].value
        except dml.InvalidStateError:
            pass                                 # completed bindings, unfinished root
        else:
            raise AssertionError("unfinished root accepted")
        main.dag("newer").commit("moves the head")
        try:
            draft.commit("stale")
        except dml.ConflictError:
            draft.abort()                        # abort needs no current head
        else:
            raise AssertionError("stale publication accepted")
        lost = main.dag("lost")
        lost["done"] = 7
        del repo.refs.index[lost.index_name]      # explicit release invalidates builder
        try:
            lost.put(8)
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("deleted index accepted")
        abandoned = main.dag("abandoned")
        abandoned["done"] = 9
        run = abandoned.index_name               # leave completed WIP across close
    with dml.open(path) as reopened:
        saved = reopened.refs.index.pop(run)      # inspect and release after reopening
        assert saved["abandoned"].dag["done"].value == 9
        assert reopened.refs.index.pop(run, None) is None
```

`refs.index` supports lookup, iteration, length, membership, `get`, `del`, and
`pop`, not assignment. Successful `commit`/`fail` removes its index atomically;
`abort` only releases it. Cleanup does not resume a builder, and wrappers alone
are not garbage-collection roots. If automatic exit publication conflicts, it
seals the builder and retains indexed work; inspect it before explicit release.

[Previous: Datums and Collections](02-datums-and-collections.md) · [Index](README.md) · [Next: Branches, Commits, and Tags](04-branches-commits-and-tags.md)

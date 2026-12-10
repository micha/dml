# Lesson 13: First-class errors and error-terminated DAGs

> Status: Informative walkthrough. The [Exact literal datum input](../docs/spec/python.md#exact-literal-datum-input), [Read-only graph values](../docs/spec/python.md#read-only-graph-values), [Collection and projection provenance](../docs/spec/python.md#collection-and-projection-provenance), [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring) and [Typed errors](../docs/spec/python.md#typed-errors) sections are authoritative for implemented behavior.

An **error value** is data; an **error-terminated DAG** records abnormal completion. These are different even when they carry the same `dml.Error`:

| Result | Native root | `node.error` | `node.value` |
| --- | --- | --- | --- |
| Successful literal error data | `NODE_LITERAL` targeting `DATUM_ERROR` | `None` | Returns `dml.Error` |
| Error-terminated DAG | `NODE_ERROR` targeting `DATUM_ERROR` | Returns `dml.Error` | Raises `dml.DagExecutionError` |

`dml.Error` is a frozen standalone value, not a dict or a Python exception. `dml.DagExecutionError` is the exception raised when failed graph control flow is accessed as a value. Native storage failures remain separate typed errors.

Each Python block below runs independently. The native inspection examples use private `repo._transaction`, `Node._id` and `Dag._id` as inspection aids, not additional public porcelain APIs.

## Example 1: Error data, exception chains, and successful collections

Construct an error directly, or capture a `BaseException` using `Error.from_exception`. It records the qualified exception type, message, formatted traceback, explicit cause and unsuppressed implicit context. Explicit `raise ... from ...` suppresses implicit context; cycle back edges are omitted.

```python
from pathlib import Path
import tempfile

import daggerml as dml

error = dml.Error("example.InputError", "bad learning rate")
assert not isinstance(error, dict)
assert error.payload == {
    "type": "example.InputError", "message": "bad learning rate", "traceback": "",
}
assert error != error.payload                 # ERROR and MAP are different kinds
assert dml.Error("é", "bad") == dml.Error("e\u0301", "bad")

try:
    raise ValueError("bad learning rate")
except ValueError as cause:
    try:
        raise RuntimeError("training stopped") from cause
    except RuntimeError as exc:
        chained = dml.Error.from_exception(exc)
assert chained.type == "builtins.RuntimeError"
assert chained.cause.type == "builtins.ValueError"
assert chained.cause.message == "bad learning rate"
assert chained.context is None               # explicit cause suppresses context
assert "RuntimeError: training stopped" in chained.traceback

try:
    raise KeyError("missing dataset")
except KeyError:
    try:
        raise RuntimeError("implicit context")
    except RuntimeError as exc:
        contextual = dml.Error.from_exception(exc)
assert contextual.cause is None
assert contextual.context.type == "builtins.KeyError"

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("error_data") as dag:
            dag["list"] = [error, chained, contextual]
            dag["set"] = dml.Set([error, chained])
            dag["map"] = dml.Map([(error, "recover"), ("chain", chained)])
            dag["plain_dict"] = error.payload

            # Canonical equality also governs SET/MAP duplicates.
            try:
                dag.put(dml.Set([error, dml.Error(error.type, error.message)]))
            except dml.InvalidArgumentError:
                pass
            else:
                raise AssertionError("duplicate Error data should reject")
            dag.commit(error)                 # successful ERROR literal, not fail()

        result = main["error_data"]
        assert result.error is None
        assert result.value == error
        assert result.dag["list"].value == [error, chained, contextual]
        assert result.dag["set"].value == {error, chained}
        assert result.dag["map"].value == {error: "recover", "chain": chained}
        assert result.dag["plain_dict"].value == error.payload
        assert type(result.dag["plain_dict"].value) is dict
        for name in ("list", "set", "map", "plain_dict"):
            assert result.dag[name].error is None
```

The canonical ERROR payload is a MAP with STRING fields `type`, `message` and `traceback`; optional `cause` and `context` fields are nested ERROR datums. Constructor fields use exact types: strings for the first three fields, and `Error` or `None` for chains. Equality and hashing use canonical datum structure, not Python object identity.

## Example 2: Native non-canonical payloads remain lossless

Native `DATUM_ERROR` can wrap **any** datum. If that payload is not exactly the canonical field map, porcelain preserves it in `.payload` rather than inventing exception fields. Here it wraps a LIST, so the Error is unhashable and cannot project to a Python SET member or MAP key. Node traversal still works.

```python
from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        with repo._transaction(write=True) as tx:
            item_id = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, 7))
            payload_id = core.txn_put_datum(
                tx, core.datum_encode(core.DATUM_LIST, (item_id,))
            )
            error_id = core.txn_put_datum(
                tx, core.datum_encode(core.DATUM_ERROR, payload_id)
            )
            node_id = core.txn_put_object(
                tx, core.REC_NODE, core.object_encode(core.REC_NODE, error_id)
            )                               # NODE_LITERAL, not NODE_ERROR
        raw = dml.Node(repo, node_id)
        error = raw.value
        assert raw.error is None
        assert type(error) is dml.Error
        assert error.type is None and error.message is None
        assert error.traceback == "" and error.cause is None and error.context is None
        assert error.payload == [7]
        copy = error.payload
        copy.append(8)
        assert error.payload == [7]           # fresh decoded payload

        main = repo.refs.heads["main"]
        with main.dag("raw_error") as dag:
            dag["set"] = dml.Set([error])
            dag["map"] = dml.Map([(error, "raw key")])
            dag.commit(error)
        result = main["raw_error"]
        assert result.error is None and result.value == error
        for name in ("set", "map"):
            collection = result.dag[name]
            try:
                _ = collection.value
            except ValueError:
                pass
            else:
                raise AssertionError("raw LIST payload cannot be a Python key/member")
            assert next(iter(collection)).value.payload == [7]

        # Republishing the decoded Error keeps the original native ERROR ID.
        result_dag_id = result.dag._id
        with repo._transaction() as tx:
            _, root_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_DAG, result_dag_id)
            )
            _, datum_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_NODE, root_id)
            )
            assert datum_id == error_id
```

Raw SET/MAP payloads that Python cannot represent use lossless `dml.Set`/`dml.Map` wrappers in `.payload`. Their identity survives republishing too; they do not acquire the canonical exception fields.

## Example 3: Automatic error termination and explicit `fail`

Context exit records any uncaught `BaseException`, including `KeyboardInterrupt` and `SystemExit`, before propagating the original exception. A clean exit without `commit`, `fail` or `abort` records an `InvalidStateError` DAG and raises `InvalidStateError`. Use `abort` to discard work explicitly, as in [Lesson 12](12-write-through-durability-and-index.md).

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        for original in (ValueError("bad input"), KeyboardInterrupt("stop"), SystemExit(2)):
            name = type(original).__name__
            try:
                with main.dag(name) as dag:
                    dag["step"] = "completed before failure"
                    raise original
            except BaseException as caught:
                assert caught is original
            else:
                raise AssertionError("original exception should propagate")

            failed = main[name]
            assert failed.dag["step"].value == "completed before failure"
            assert failed.error.type == f"builtins.{name}"
            assert dag.index_name not in repo.refs.index
            for access in (
                lambda: failed.value, lambda: failed[0], lambda: len(failed),
                lambda: list(failed), lambda: list(failed.keys()),
                lambda: list(failed.items()),
            ):
                try:
                    access()
                except dml.DagExecutionError as exc:
                    assert exc.error == failed.error
                else:
                    raise AssertionError("failed result should reject value access")

        try:
            with main.dag("missing_terminal") as unfinished:
                unfinished["step"] = "finished"
        except dml.InvalidStateError:
            failed = main["missing_terminal"]
            assert failed.error.type == "daggerml._porcelain_errors.InvalidStateError"
            assert failed.dag["step"].value == "finished"
            assert unfinished.index_name not in repo.refs.index
        else:
            raise AssertionError("missing terminal operation should raise")

        # Explicit failure accepts a BaseException, an Error, or a string.
        for name, supplied, expected in (
            ("exception", ValueError("explicit"), "builtins.ValueError"),
            ("value", dml.Error("example.Failure", "explicit"), "example.Failure"),
            ("string", "explicit", "builtins.RuntimeError"),
        ):
            dag = main.dag(name)              # standalone is supported
            dag["step"] = "completed"
            published = dag.fail(supplied)
            assert published == main.commit
            assert published[name].error.type == expected
            assert published[name].error.message == "explicit"
            assert dag.index_name not in repo.refs.index

        # A later exception after publication does not publish again on exit.
        try:
            with main.dag("sealed") as dag:
                published = dag.fail("already recorded")
                raise ValueError("after fail")
        except ValueError:
            assert main.commit == published
```

On successful publication, `fail` seals the builder and returns its new Commit just like `commit`. An ordinary failed terminal transaction rolls back and leaves the builder active for retry or abort. Automatic error publication on context exit has the separate failure behavior in Example 5.

## Example 4: Reuse failed Nodes without losing their DAGs

Direct binding and `put(failed)` do not request `.value`. Collections store a failed member's `DATUM_ERROR` as data while retaining a `NODE_SUBDAG` edge to the **whole failed DAG**. The collection itself succeeds; selecting the failed member restores its failed control flow.

```python
from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core


def fields(tx, dag_id):
    view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, dag_id))
    bindings = {name.decode(): node_id for node_id, name in
                (core.object_view_binding(view, i) for i in range(count))}
    return root, bindings


with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        repo.refs.heads["errors"] = main
        source = repo.refs.heads["errors"]
        bad = source.dag("failed")
        bad["step"] = "preserve this binding"
        bad.fail("training failed")
        failed = source["failed"]
        failed_dag_id = failed.dag._id
        error = failed.error

        with main.dag("batch") as dag:
            dag["previous"] = failed
            assert dag.put(failed) is failed
            ok = dag.put("ok")
            sequence = dag.put([ok, failed])
            dag["set"] = dml.Set([ok, failed])
            dag["map"] = {"failed": failed}
            assert sequence.error is None
            assert sequence.value == ["ok", error]
            before = main.commit
            wip = repo.refs.index[dag.index_name]
            try:
                dag.commit(failed)           # no implicit error termination
            except dml.DagExecutionError as exc:
                assert exc.error == error
                assert main.commit == before
                assert repo.refs.index[dag.index_name] == wip
            else:
                raise AssertionError("use fail(), not commit(failed)")

            # Inspect the direct alias while it is a completed WIP binding.
            wip_dag_id = wip["batch"].dag._id
            with repo._transaction() as tx:
                _, bindings = fields(tx, wip_dag_id)
                view, target, _ = core.object_decode(
                    core.txn_get_object(tx, core.REC_NODE, bindings["previous"])
                )
                assert core.object_view_info(view)[1] == core.NODE_SUBDAG
                assert target == failed_dag_id
            # Remove the direct alias so only collection edges retain the failed DAG.
            dag["previous"] = "replaced"
            dag.commit(sequence)             # builder remains active after rejection

        batch = main["batch"]
        assert batch.value == ["ok", error]
        assert batch.dag["set"].value == {"ok", error}
        assert batch.dag["map"].value == {"failed": error}
        selected = batch[1]
        assert selected.error == error
        try:
            _ = selected.value
        except dml.DagExecutionError as exc:
            assert exc.error == error
        else:
            raise AssertionError("failed-member projection should raise")

        # Native evidence: ERROR data in the list, full DAG edge in member.1.
        with repo._transaction() as tx:
            view, operation_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_NODE, sequence._id)
            )
            assert core.object_view_info(view)[1] == core.NODE_SUBDAG
            root, members = fields(tx, operation_id)
            view, target, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_NODE, members["member.1"])
            )
            assert core.object_view_info(view)[1] == core.NODE_SUBDAG
            assert target == failed_dag_id
            failed_root, _ = fields(tx, target)
            view, error_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_NODE, failed_root)
            )
            assert core.object_view_info(view)[1] == core.NODE_ERROR
            assert core.datum_decode(core.txn_get_datum(tx, error_id))[1] == core.DATUM_ERROR
            _, list_id, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            assert core.datum_members(core.txn_get_datum(tx, list_id))[1] == error_id

        del repo.refs.heads["errors"]         # failed commit is not a history parent of main
        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        assert failed.dag["step"].value == "preserve this binding"
        assert batch.value == ["ok", error]   # retained through real collection edges
```

The same distinction applies to nested collections, SET members and MAP keys/items. A literal `Error` member remains a successful projection with `.error is None`; only a member originating from a failed Node retains failed control flow. Duplicate checking still uses the error datum identity, so a failed Node and an equal literal Error cannot both be SET members or MAP keys.

## Example 5: Stale-head exit preserves an error WIP and exception context

A rival publication can prevent automatic error publication. Exit then seals the builder, propagates the publication failure and preserves the existing index. On a writable stale-head conflict, it attempts a separate expected-index update retaining the error in the private WIP envelope. That WIP Tree still uses the captured base: unchanged sibling DAGs retain their exact IDs, and the rival's later entries and edits do not enter it. It never recreates an externally deleted index or overwrites a moved one. Other storage failures leave the last completed WIP.

```python
from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("config").commit({"batch_size": 32})
        base = main.commit
        config_id = base["config"].dag._id
        dag = main.dag("outer")
        original = KeyboardInterrupt("stop the run")
        try:
            with dag:
                dag["step"] = "completed"
                anonymous = dag.put("also retained")
                main.dag("config").commit({"batch_size": 64})
                with main.dag("winner") as rival:
                    rival.commit("published first")
                winner = main.commit
                raise original
        except dml.ConflictError as exc:
            assert exc.__context__ is original
            assert main.commit == winner
        else:
            raise AssertionError("stale automatic error publication should conflict")

        wip = repo.refs.index[dag.index_name]
        assert wip.parents == (base,) and list(wip) == ["config", "outer"]
        assert wip["config"].dag._id == config_id
        assert wip["config"].value == {"batch_size": 32}
        assert main["config"].value == {"batch_size": 64} and "winner" in main
        assert wip["outer"].dag["step"].value == "completed"
        try:
            _ = wip["outer"].error
        except dml.InvalidStateError:
            pass                             # unfinished root still blocks value/error access
        else:
            raise AssertionError("WIP is not a published failed DAG")

        # Native inspection of the retained WIP envelope's error value.
        wip_dag_id = wip["outer"].dag._id
        with repo._transaction() as tx:
            _, root, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_DAG, wip_dag_id)
            )
            view, envelope_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_NODE, root)
            )
            assert core.object_view_info(view)[1] == core.NODE_SUBDAG
            view, _, count = core.object_decode(
                core.txn_get_object(tx, core.REC_DAG, envelope_id)
            )
            bindings = {name.decode(): node_id for node_id, name in
                        (core.object_view_binding(view, i) for i in range(count))}
            error_node_id = bindings["value"]
        retained = dml.Node(repo, error_node_id).error
        assert retained.type == "builtins.KeyboardInterrupt"
        assert retained.message == "stop the run"

        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        assert anonymous.value == "also retained"
        assert wip["config"].dag._id == config_id
        assert wip["config"].value == {"batch_size": 32}
        assert wip["outer"].dag["step"].value == "completed"
        try:
            dag.abort()
        except dml.InvalidStateError:
            pass                             # failed context exit sealed the builder
        else:
            raise AssertionError("sealed builder should reject abort")
        assert repo.refs.index.pop(dag.index_name) == wip  # explicit abandoned-work cleanup
        assert main.commit == winner
```

These examples record local data and abnormal completion; they do not execute functions, add adapters, implement reuse, or introduce maintenance/history porcelain. Those Spike 3 features remain outside this walkthrough. See [Lesson 11](11-sync-operations-recovery-and-scope.md#full-api-scope-porcelain-vs-sibling-modules) for the layer boundaries.

---

Previous: [Lesson 12: Write-through durability and local index refs](12-write-through-durability-and-index.md)

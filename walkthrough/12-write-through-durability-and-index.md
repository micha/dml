# Lesson 12: Write-through durability and local index refs

> Status: Informative walkthrough. [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring), [Repository and snapshots](../docs/spec/python.md#repository-and-snapshots), and native [Index refs](../docs/spec/repository.md#index-refs) are authoritative for implemented behavior.

A builder is active as soon as `dag = head.dag(name)` returns; `with` is optional. Each `put` or assignment persists its objects and updates `repo.refs.index[dag.index_name]` in one short transaction. No transaction spans user Python. The index is a local GC root, not a branch, published result, remote ref, or resumable builder handle.

## Example 1: Standalone authoring and a separate-process sidecar

The sidecar opens its own repository handle in a **different process**. Opening the same physical repository twice in one process is unsupported. Each index lookup observes a new pinned snapshot; an earlier `Commit` does not refresh itself. Each WIP Tree preserves the captured base snapshot's other DAG entries. This example replaces an existing `train` DAG while keeping `config` and `labels` unchanged.

The examples use `repo._transaction`, `Node._id`, and `Dag._id` only as private native-inspection aids, as in Lesson 8; these are not additional public porcelain APIs. Comparing `Dag._id` checks that an unchanged entry retains its exact native DAG, not just an equal decoded value.

```python
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import daggerml as dml

sidecar = """
import json, sys
import daggerml as dml
with dml.open(sys.argv[1]) as repo:
    wip = repo.refs.index[sys.argv[2]]
    completed = wip['train'].dag['dataset']
    try:
        _ = wip['train'].value
    except dml.InvalidStateError as exc:
        assert 'in progress' in str(exc)
    else:
        raise AssertionError('unfinished DAG has no result value')
    print(json.dumps({'parent': wip.parents[0].id.hex(),
                      'value': completed.value, 'names': list(wip),
                      'siblings': {name: wip[name].dag._id.hex()
                                   for name in ('config', 'labels')}}))
"""

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "repo"
    with dml.open(path, create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("config").commit({"batch_size": 32})
        main.dag("labels").commit(["a", "b"])
        with main.dag("train") as previous:
            previous["old"] = "not copied into the new builder"
            previous.commit("previous result")
        base = main.commit
        siblings = {name: base[name].dag._id for name in ("config", "labels")}
        dag = main.dag("train")                  # no with / __enter__ needed
        run_id = dag.index_name                  # read-only ASCII name
        first = repo.refs.index[run_id]
        assert first.parents == (base,) and list(first) == ["config", "labels", "train"]
        assert {name: first[name].dag._id for name in siblings} == siblings
        assert list(first["train"].dag) == []     # replaced DAG bindings are not inherited
        assert first["config"].value == {"batch_size": 32}
        dag["dataset"] = [1, 2, 3]
        completed = dag["dataset"]
        assert isinstance(completed._id, bytes) and len(completed._id) == 16
        assert main.commit == base               # WIP does not advance the head
        wip = repo.refs.index[run_id]
        assert wip.parents == (base,) and list(wip) == ["config", "labels", "train"]
        assert {name: wip[name].dag._id for name in siblings} == siblings
        assert main["train"].value == "previous result"
        assert len(repo.refs.index) == 1 and repo.refs.index.get(run_id) == wip
        unfinished = wip["train"]
        for access in (lambda: unfinished.value, lambda: unfinished.error,
                       lambda: unfinished[0], lambda: list(unfinished),
                       lambda: len(unfinished), unfinished.keys, unfinished.items):
            try:
                access()
            except dml.InvalidStateError:
                pass
            else:
                raise AssertionError("unfinished root must reject value operations")
        assert list(first["train"].dag) == []     # old snapshot stays pinned

        for expected in ([1, 2, 3], [4, 5]):
            dag["dataset"] = expected
            observed = json.loads(subprocess.check_output(
                [sys.executable, "-B", "-c", sidecar, str(path), run_id], text=True,
            ))
            assert observed == {"parent": base.id.hex(), "value": expected,
                                "names": ["config", "labels", "train"],
                                "siblings": {name: identifier.hex()
                                             for name, identifier in siblings.items()}}
        assert completed.value == [1, 2, 3]       # completed binding is independent

        other = main.dag("inspect")
        try:
            other.put(repo.refs.index[run_id]["train"])
        except dml.InvalidStateError:
            pass                                 # unfinished root cannot be adopted
        else:
            raise AssertionError("WIP root adoption must reject")
        other["usable"] = completed               # completed bindings can be reused
        other.abort()

        result = dag.commit(dag["dataset"])
        assert result.parents == (base,)
        assert result["train"].value == [4, 5]
        assert {name: result[name].dag._id for name in siblings} == siblings
        assert run_id not in repo.refs.index

        failed = main.dag("stopped")
        failed.fail("cancelled")                  # standalone error publication
        assert main["stopped"].error.message == "cancelled"
        discarded = main.dag("discarded")
        before = main.commit
        discarded.put("durable until GC")
        discarded.abort()                        # only releases its index
        assert main.commit == before
        assert discarded.index_name not in repo.refs.index

        # WIP writes keep the captured base, even after the same Head advances.
        captured = main.commit
        stale = main.dag("stale")
        main.dag("config").commit({"batch_size": 64})
        main.dag("newer").commit("not in the captured base")
        stale["done"] = "still durable"
        snapshot = repo.refs.index[stale.index_name]
        assert snapshot.parents == (captured,)
        assert snapshot["config"].dag._id == siblings["config"]
        assert snapshot["config"].value == {"batch_size": 32}
        assert "newer" not in snapshot
        stale.abort()                           # abort needs no current head
        before = main.commit

        # External cleanup invalidates a still-live builder's expected index.
        lost = main.dag("lost")
        lost["done"] = 1
        del repo.refs.index[lost.index_name]
        for attempt in (lambda: lost.put(2), lambda: lost.commit(3),
                        lambda: lost.fail("late"), lost.abort):
            try:
                attempt()
            except dml.ConflictError:
                pass
            else:
                raise AssertionError("missing index must fail closed")
        assert main.commit == before
```

`repo.refs.index` supports lookup, iteration, length, membership, `get`, and expected-ID `del`/`pop`; it has no assignment operation. `commit` and `fail` atomically publish a final DAG and full Tree, advance the head, and delete the index. After storage succeeds, the operation seals the builder. `abort` seals without moving the head. [Lesson 13](13-errors-and-error-dags.md) covers automatic error publication and stale-head exit failures.

## Example 2: GC during a run and after a simulated crash

The latest WIP Commit always has the original base as its only parent, not the preceding WIP Commit. Its Tree preserves all base entries except the DAG being built, which it adds or replaces. The private `dml-porcelain-wip-v1` envelope pins anonymous and overwritten Nodes without adding synthetic names to the user's bindings. Unchanged sibling DAGs remain readable through the WIP snapshot, including after a crash. Older WIP wrappers can still be collected immediately because they are not history parents.

The following example adds a new DAG alongside existing `config` and `labels` entries. `core.txn_collect_garbage` runs in an explicitly committed write transaction.

```python
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import daggerml as dml
from daggerml import core


def collect(repo):
    with repo._transaction(write=True) as tx:
        return core.txn_collect_garbage(tx)


with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / "repo"
    with dml.open(path, create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("config").commit({"batch_size": 32})
        main.dag("labels").commit(["a", "b"])
        base = main.commit
        siblings = {name: base[name].dag._id for name in base}
        dag = main.dag("active")
        initial = repo.refs.index[dag.index_name]
        assert list(initial) == ["active", "config", "labels"]
        assert {name: initial[name].dag._id for name in siblings} == siblings
        superseded = initial.id
        anonymous = dag.put("anonymous")
        dag["named"] = "overwritten"
        overwritten = dag["named"]
        dag["named"] = "latest"
        wip = repo.refs.index[dag.index_name]
        assert wip.parents == (base,) and list(wip) == ["active", "config", "labels"]
        assert {name: wip[name].dag._id for name in siblings} == siblings
        assert list(wip["active"].dag) == ["named"]

        wip_dag_id = wip["active"].dag._id
        with repo._transaction() as tx:
            _, root, _ = core.object_decode(core.txn_get_object(
                tx, core.REC_DAG, wip_dag_id))
            view, envelope, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            assert core.object_view_info(view)[1] == core.NODE_SUBDAG
            view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, envelope))
            fields = {name.decode(): identifier for identifier, name in
                      (core.object_view_binding(view, i) for i in range(count))}
        assert dml.Node(repo, fields["role"]).value == "dml-porcelain-wip-v1"
        pins = {identifier for name, identifier in fields.items() if name.startswith("pin.")}
        assert {anonymous._id, overwritten._id, dag["named"]._id} <= pins
        assert collect(repo) > 0
        assert anonymous.value == "anonymous" and overwritten.value == "overwritten"
        retained = repo.refs.index[dag.index_name]
        assert retained["active"].dag["named"].value == "latest"
        assert {name: retained[name].dag._id for name in siblings} == siblings
        assert retained["config"].value == {"batch_size": 32}
        with repo._transaction() as tx:
            try:
                core.txn_get_object(tx, core.REC_COMMIT, superseded)
            except core.Error as exc:
                assert exc.args[0] == "not_found"
            else:
                raise AssertionError("superseded WIP Commit should be collectible")
        dag.abort()

        # os._exit skips builder/context/finalizer cleanup: a simulated hard crash.
        child = """
import json, os, sys
import daggerml as dml
repo = dml.open(sys.argv[1])
dag = repo.refs.heads['main'].dag('crashed')
anonymous = dag.put('crash-anonymous')
dag['named'] = 'crash-overwritten'
old = dag['named']
dag['named'] = 'crash-latest'
print(json.dumps({'run': dag.index_name, 'ids': [anonymous._id.hex(), old._id.hex()]}), flush=True)
os._exit(0)
"""
        saved = json.loads(subprocess.check_output(
            [sys.executable, "-B", "-c", child, str(path)], text=True,
        ))
        collect(repo)
        run_id = saved["run"]
        crashed = repo.refs.index[run_id]
        assert crashed.parents == (base,) and list(crashed) == ["config", "crashed", "labels"]
        assert {name: crashed[name].dag._id for name in siblings} == siblings
        assert crashed["labels"].value == ["a", "b"]
        assert crashed["crashed"].dag["named"].value == "crash-latest"
        detached = [dml.Node(repo, bytes.fromhex(identifier)) for identifier in saved["ids"]]
        assert [node.value for node in detached] == ["crash-anonymous", "crash-overwritten"]
        popped = repo.refs.index.pop(run_id)      # release abandoned work explicitly
        assert list(popped) == ["config", "crashed", "labels"]
        assert repo.refs.index.pop(run_id, None) is None
        assert collect(repo) > 0
        for node in detached:
            try:
                _ = node.value
            except dml.NotFoundError:
                pass
            else:
                raise AssertionError("Node wrappers alone are not GC roots")
        assert main.commit == base
```

A real power loss or `SIGKILL` also leaves completed index writes durable. This example simulates missing cleanup, not power-loss behavior. A popped Commit wrapper does not itself retain storage after GC.

## Example 3: Lazy projections flush as a batch

Indexing, unpacking and `items()` create lazy projections without write transactions. One consuming assignment flushes all its projections in one transaction, instead of one transaction per element. This example observes actual native commits with the standard Python profiler; it does not replace any library operation.

```python
from pathlib import Path
import sys
import tempfile

import daggerml as dml
from daggerml import core

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("source").commit(list(range(64)))
        main.dag("mapping").commit({"a": 1, "b": 2})
        source, mapping = main["source"], main["mapping"]
        dag = main.dag("batch")
        commits = []

        def observe(frame, event, function):
            if event == "c_call" and function is core.txn_commit:
                commits.append(function)

        previous = sys.getprofile()
        sys.setprofile(observe)
        try:
            selected = source[0]
            unpacked = [*source]
            pairs = list(mapping.items())
            assert len(commits) == 0
            dag["members"] = [selected, *unpacked]
            assert len(commits) == 1
            dag["pairs"] = [[key, value] for key, value in pairs]
            assert len(commits) == 2
            dag.commit(dag["members"])
            assert len(commits) == 3
        finally:
            sys.setprofile(previous)
        assert main["batch"].value == [0, *range(64)]
        assert sorted(main["batch"].dag["pairs"].value) == [["a", 1], ["b", 2]]
```

## Example 4: Index refs stay local, including remote-definition guards

Only heads and tags enter remote inventories. Index pointers are not synchronized, even when each repository has its own unfinished run. They also do not count as orphan tracking rows when creating, retargeting or deleting a named remote.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint = base / "remote"
    with dml.open(endpoint, create=True) as peer:
        peer_main = peer.refs.heads["main"]
        private = peer_main.dag("peer-private")
        private["secret"] = "not a published result"
        peer_run = private.index_name
        del peer.refs.heads["main"]              # leave only the durable WIP root

    with dml.open(base / "local", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("published").commit("public")
        local = main.dag("local-private")
        local["secret"] = "also not published"
        run_id = local.index_name
        wip = repo.refs.index[run_id]
        descriptor = dml.FilesystemRemote(str(endpoint))

        repo.remotes[run_id] = descriptor         # index name is not orphan tracking
        renamed = repo.remotes[run_id].retarget(descriptor)
        renamed.delete()                         # no tracking to prune
        assert run_id in repo.refs.index

        repo.remotes["origin"] = descriptor
        origin = repo.remotes["origin"]
        origin.push(main)
        inventory = origin.fetch()
        assert set(inventory) == {"heads", "tags"}
        assert set(inventory["heads"]) == {"main"} and inventory["tags"] == {}
        origin.pull(main)
        assert repo.refs.index[run_id] == wip     # push/fetch/pull did not touch WIP
        assert peer_run not in repo.refs.index
        with dml.open(base / "receiver", create=True) as receiver:
            receiver.remotes["origin"] = descriptor
            received = receiver.remotes["origin"].fetch()
            assert received["heads"]["main"]["published"].value == "public"
            assert "local-private" not in received["heads"]["main"]
            assert "peer-private" not in received["heads"]["main"]
            assert list(receiver.refs.index) == []
        local.abort()

    with dml.open(endpoint) as peer:
        assert list(peer.refs.index) == [peer_run]
        del peer.refs.index[peer_run]             # endpoint WIP needs local cleanup too
```

---

Previous: [Lesson 11: Sealed SyncOperation recovery, error hierarchy, and scope](11-sync-operations-recovery-and-scope.md) | Next: [Lesson 13: Error values and error-terminated DAGs](13-errors-and-error-dags.md)

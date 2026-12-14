# Lesson 8: Sync Recovery and Errors

> Informative walkthrough. Authoritative spec: [SyncOperation state and recovery](../docs/spec/python.md#syncoperation-state-and-recovery) and [Typed errors](../docs/spec/python.md#typed-errors).

A `SyncOperation` seals one typed ref selection, original target, commit ID,
operation ID, local tracking guard and local repository identity. Recovery reuses
those selections rather than refreshing them.

## Pause and resume owned temporary state

`piece_budget=0` pauses before transferring missing pieces (repository endpoints)
or packs (CAS endpoints). The error carries its
operation, and tracking stays unchanged. `SyncOperation.load` validates the
intent/envelope seals and lifecycle markers without opening LMDB, contacting an
endpoint or requiring the captured payload. Repository-mode push and all fetch
loads still probe a present captured `data.mdb` file's identity; packed-push load
defers every source probe until receipt absence on resume. Runtime options and
credentials are external: supply them again when loading state. `lookup` and `resume` explicitly
contact the sealed endpoint.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint = base / "remote"
    with dml.open(endpoint, create=True, default_branch=None):
        pass
    descriptor = dml.FilesystemRemote(str(endpoint))
    with dml.open(base / "source", create=True) as source:
        main = source.refs.heads["main"]
        main.dag("dataset").commit({"rows": [1, 2, 3]})
        tip = main.id
        source.remotes["origin"] = descriptor
        try:
            source.remotes["origin"].push(main, piece_budget=0)
        except dml.PausedError as error:
            operation = error.operation
            assert isinstance(operation, dml.SyncOperation)
            assert operation.state_path.is_dir() and not operation.remote_acknowledged
            assert "main" not in source.refs.remotes["origin"].heads
        else:
            raise AssertionError("zero piece budget must pause")
        loaded = dml.SyncOperation.load(operation.state_path, repository=source)
        assert loaded.operation_id == operation.operation_id
        assert loaded.resume().id == tip          # loaded options start empty
        assert loaded.remote_acknowledged
        assert source.refs.remotes["origin"].heads["main"].id == tip
        assert not operation.state_path.exists()  # owned state removed after full success

    with dml.open(base / "receiver", create=True) as receiver:
        receiver.remotes["origin"] = descriptor
        try:
            receiver.remotes["origin"].refs.heads["main"].fetch(
                piece_budget=0, operation_id="fetch-001",
            )
        except dml.PausedError as error:
            operation = error.operation
            assert operation.operation_id == "fetch-001"
        else:
            raise AssertionError("fetch also supports budgeted recovery")
        assert operation.resume(piece_budget=None).id == tip
        assert not operation.state_path.exists()
```

Default state is an owned temporary directory, removed only after definite full
success or proven never-attempted pre-external failure. Paused/unknown attempts
and post-ACK local failures retain it. Ownership binds the exact directory path,
device and inode. Native checkpoint identity independently rejects copied,
moved or replaced state untouched; it never rebinds it to a fresh operation.
Explicit caller-owned `state=` is never automatically deleted.

## Prepare, attach after reopening, and inspect a historical receipt

`prepare` captures a push without publishing it; it can still negotiate endpoint
capabilities. `state=` must name a fresh directory. Every single-ref operation
has a unique public `operation_id`, supplied explicitly or generated as a UUID.
An offline-loaded operation requires attachment to the original physical local
repository before resume; it does not reopen a user's handle implicitly.

```python
from pathlib import Path
import shutil
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint, source_path, state = base / "remote", base / "source", base / "state"
    with dml.open(endpoint, create=True, default_branch=None):
        pass
    with dml.open(source_path, create=True) as source:
        main = source.refs.heads["main"]
        main.dag("artifact").commit("published")
        tip = main.id
        source.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        prepared = source.remotes["origin"].prepare(
            main, state=state, operation_id="release-001",
        )
        assert prepared.state_path == state and not prepared.remote_acknowledged

    offline = dml.SyncOperation.load(state)
    assert offline.operation_id == "release-001"
    try:
        offline.resume()
    except dml.InvalidStateError:
        pass                                      # no attached open Repository
    else:
        raise AssertionError("unbound resume must reject")
    with dml.open(base / "wrong", create=True) as wrong:
        try:
            offline.resume(repository=wrong)
        except dml.ConflictError:
            pass                                  # physical repository identity differs
        else:
            raise AssertionError("wrong attachment must reject")
    with dml.open(source_path) as reopened:
        assert offline.resume(repository=reopened).id == tip
        assert offline.remote_acknowledged and state.is_dir()
        assert reopened.refs.remotes["origin"].heads["main"].id == tip

    shutil.rmtree(source_path)
    shutil.rmtree(state / "data")                  # captured payload is no longer needed
    checker = dml.SyncOperation.load(state)        # load without source or payload
    historical = checker.lookup()                 # receipt lookup, no local publication
    assert type(historical) is bytes and len(historical) == 16 and historical == tip
    assert state.is_dir()                          # caller-owned state remains
```

Explicit resume uses the original operation ID and guards. It never automatically
resubmits an unknown outcome, regenerates an ID or widens a stale tracking guard.
Even repeating a previously successful resume can conflict with its original
local guard.

Packed CAS prepare validates the selected closure in one local read snapshot
without capturing a full DMLL payload or creating a hidden retention ref. After
receipt absence, resume validates the same physical source. Only genuine source
absence permits attachment-free fallback to a complete verified saved pack plan;
replaced, symlinked or unreadable sources reject even with a plan. A verified plan
can also cover a selection lost to local GC after valid source attachment. Exact
historical receipt lookup still needs no source, pack cache or payload. A new
explicit attempt may use a current metadata ETag only after checking that every
original semantic guard is unchanged; there is never a second automatic CAS.
Packed receipts retain no objects, so lookup can outlive remote ref deletion and
pack collection. Pruning/TTL removes that evidence, never proves nonpublication
or permits operation-ID reuse.

## Unknown outcome versus acknowledged remote success

- **`OutcomeUnknownError`:** publication may have happened. Inspect
  `error.operation.lookup()` for an exact historical receipt; `NotFoundError`
  does **not** prove failure because an in-flight write may still finish. Lookup
  needs no source/payload and never advances tracking. Choose
  `error.operation.resume()` explicitly to recover the same sealed operation.
- **Post-ACK local failure:** clean remote acknowledgment is recorded before the
  local tracking transaction. If the original definition or tracking guard is
  stale, the local `ConflictError` remains a `ConflictError`;
  `error.operation.remote_acknowledged` is `True` and state remains. Remote
  publication is not rolled back or relabeled unknown.

No local transaction spans network/process IO or user Python. A failed or paused
transfer does not advance tracking; neither does an unknown outcome.

## Exported errors and diagnostics

The twelve exported exception classes form this hierarchy, rooted at
`DmlError(RuntimeError)`:

```text
DmlError
├── NotFoundError (also KeyError)
├── InvalidArgumentError (also ValueError)
├── InvalidStateError
│   └── ConflictError
│       └── MergeConflictError
├── DagExecutionError
├── IntegrityError
├── MapFullError
├── StorageError
├── OutcomeUnknownError
└── PausedError
```

Every `DmlError` exposes `status`, `native_code` and `detail`; native diagnostics
are retained where available. `DagExecutionError.error` is the recorded
`dml.Error` value, not an exception cause. `error.operation` is attached when a
resumable operation exists; bulk fetch adds `remote_ref` after a typed selection
and `remote_name` for an all-remotes failure. These context fields are not
universal attributes.

Missing refs/bindings use `NotFoundError`; invalid inputs use
`InvalidArgumentError`. Closed repositories, sealed builders and unfinished WIP
roots use `InvalidStateError`. Stale guards use `ConflictError`; merge-policy
rejections use `MergeConflictError`. `IntegrityError` reports integrity/seal
checks, `MapFullError` reports LMDB capacity exhaustion, and `StorageError`
reports storage failures. `Error` is data, not an extra exception class
([Lesson 3](03-errors-and-wip.md)).

[Previous: Sync and Tracking](07-sync-and-tracking.md) · [Index](README.md) · [Next: Batches and Force](09-batches-and-force.md)

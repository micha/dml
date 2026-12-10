# Lesson 11: Sealed `SyncOperation` recovery, error hierarchy, and scope

> Status: Informative walkthrough. The [SyncOperation state and recovery](../docs/spec/python.md#syncoperation-state-and-recovery) and [Typed errors](../docs/spec/python.md#typed-errors) sections are authoritative for implemented behavior.

Every single-ref `push` and `fetch` executes through a sealed **`SyncOperation`** with a unique `operation_id` (an explicit native name or an auto-generated UUID). This gives you resumable transfers, payload-free receipt lookup after ambiguous network failures, and strict cleanup guarantees.

## State ownership and lifecycle rules

- **Default (automatic) state**: `push()` / `fetch()` allocates a temporary directory bound to its exact canonical path, device, and inode. It is deleted automatically only on **complete success** or **proven pre-external failure** (before any remote execution starts).
- **Preserved on pause, ambiguity, or post-ACK failure**: `PausedError`, `OutcomeUnknownError`, or a local tracking/retarget conflict *after* confirmed remote acknowledgment retains the state directory and attaches the handle as **`err.operation`**.
- **Caller-owned (`state=`) and copied state**: an explicit `state=Path(...)` directory—or a copy/move of an automatic state directory—is **never** silently deleted.
- **Sealed, never refreshed**: `SyncOperation` seals both the low-level intent (`intent.json`) and a porcelain envelope (`porcelain.json` / `porcelain-seal.json`) binding the original remote definition, typed selection, tracking guard, local repository physical identity, and `operation_id` (never credentials or runtime options). Tampering fails offline with `dml.IntegrityError`.

## Example 1: `prepare()`, pausing with `piece_budget`, and resuming

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint, source_path = base / "remote", base / "source"
    with dml.open(endpoint, create=True, default_branch=None):
        pass

    with dml.open(source_path, create=True) as source:
        main = source.refs.heads["main"]
        with main.dag("dataset") as dag:
            dag.commit({"rows": [1, 2, 3]})
        tip = main.commit

        source.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        origin = source.remotes["origin"]

        # 1. Pause a push by setting piece_budget=0 (uses an owned temporary state dir)
        try:
            origin.with_options(piece_budget=0).push(main)
        except dml.PausedError as err:
            op = err.operation
            assert isinstance(op, dml.SyncOperation)
            assert op.state_path.is_dir()
            assert not op.remote_acknowledged
            assert "main" not in source.refs.remotes["origin"].heads
        else:
            raise AssertionError("expected PausedError with piece_budget=0")

        # 2. Reload from disk and resume without piece_budget -> succeeds & cleans auto dir
        loaded = dml.SyncOperation.load(op.state_path, repository=source)
        assert loaded.operation_id == op.operation_id
        resumed = loaded.resume()
        assert resumed.id == tip.id
        assert loaded.remote_acknowledged
        assert source.refs.remotes["origin"].heads["main"].id == tip.id
        assert not op.state_path.exists()       # auto-owned temp state cleaned on success

        # 3. Paused fetch works the same way (pass piece_budget=None to clear budget)
        with dml.open(base / "receiver", create=True) as receiver:
            receiver.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
            try:
                receiver.remotes["origin"].refs.heads["main"].fetch(
                    piece_budget=0, operation_id="my-fetch-op",
                )
            except dml.PausedError as err:
                fetch_op = err.operation
                assert fetch_op.operation_id == "my-fetch-op"
            else:
                raise AssertionError("expected PausedError on budgeted fetch")

            assert fetch_op.resume(piece_budget=None).id == tip.id
            assert not fetch_op.state_path.exists()
```

## Example 2: Explicit `state=`, cross-session resume, and payload-free `lookup()`

```python
from pathlib import Path
import shutil
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint, source_path = base / "remote", base / "source"
    state_dir = base / "push-state"
    with dml.open(endpoint, create=True, default_branch=None):
        pass

    # 1. Prepare a sealed push with caller-owned state, then close the repository
    with dml.open(source_path, create=True) as source:
        main = source.refs.heads["main"]
        with main.dag("artifact") as dag:
            dag.commit("published")
        tip_id = main.id
        source.remotes["origin"] = dml.FilesystemRemote(str(endpoint))

        prepared = source.remotes["origin"].prepare(
            main, state=state_dir, operation_id="release-001",
        )
        assert prepared.state_path == state_dir
        assert prepared.operation_id == "release-001"
        assert not prepared.remote_acknowledged

    # 2. Load offline (zero repo or network IO)
    offline = dml.SyncOperation.load(state_dir)
    # Resuming without attaching the matching open Repository rejects:
    try:
        offline.resume()
    except dml.InvalidStateError:
        pass
    else:
        raise AssertionError("unbound resume should raise InvalidStateError")

    # Attaching the wrong repository rejects with ConflictError before any network IO:
    with dml.open(base / "wrong-repo", create=True) as wrong:
        try:
            offline.resume(repository=wrong)
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("wrong repository identity should raise ConflictError")

    # 3. Reopen the original repository and resume explicitly
    with dml.open(source_path) as reopened:
        assert offline.resume(repository=reopened).id == tip_id
        assert offline.remote_acknowledged
        assert reopened.refs.remotes["origin"].heads["main"].id == tip_id
        assert state_dir.is_dir()               # caller-owned state is NEVER deleted

    # 4. Payload-free historical receipt lookup works even after deleting source & payload!
    shutil.rmtree(source_path)
    shutil.rmtree(state_dir / "data")
    checker = dml.SyncOperation.load(state_dir)
    assert checker.lookup() == tip_id           # returns 16-byte historical commit ID
    assert checker.remote_acknowledged
```

## Handling `OutcomeUnknownError` and post-ACK local conflicts

- **`OutcomeUnknownError`**: raised when transport/close fails after a publication request was sent. Porcelain **never** automatically retries or advances local tracking.
  1. Call `err.operation.lookup()` to check whether the remote recorded a matching push receipt (note: `NotFoundError` from `lookup()` does **not** prove the remote rejected the push—an in-flight write may not have finished).
  2. Call `err.operation.resume()` explicitly to finish or recover with the **same** sealed `operation_id` and original guards (idempotent against the remote's receipt, never regenerating an ID).
- **Post-ACK local failure**: if the remote cleanly acknowledges a push, `operation.remote_acknowledged` becomes `True` (and a durable ACK marker is written) **before** updating local tracking. If local tracking or the pinned remote definition changed concurrently, `resume()` raises `ConflictError` while keeping `err.operation.remote_acknowledged == True` and preserving the state directory—never relabeling a local conflict as `OutcomeUnknownError`.

## Complete porcelain error hierarchy

Every exported error inherits from `dml.DmlError(RuntimeError)` and carries `.status`, `.native_code`, and `.detail` (plus `.operation`, `.remote_ref`, or `.remote_name` when applicable):

```text
DmlError (RuntimeError)
├── NotFoundError          (also KeyError — missing ref/DAG/binding/key/remote/receipt/object)
├── InvalidArgumentError   (also ValueError — bad names/types/bounds/UTF-8/URI/cycles/dupes/targets/options)
├── InvalidStateError      (closed repo, sealed builder, WIP root, create collision, unpruned tracking, unbound resume)
│   └── ConflictError      (stale/deleted Head/index or pinned Remote definition; tracking/remote CAS conflict)
│       └── MergeConflictError (ff_only divergence; strict=True Tree conflict or 0/>1 LCAs)
├── DagExecutionError      (failed DAG value access or commit(failed_node); carries .error)
├── IntegrityError         (corrupt records/schema, merge cycles/limits, tampered SyncOperation state)
├── MapFullError           (LMDB map_size exhausted — pass larger map_size= to dml.open())
├── StorageError           (I/O or storage failures)
├── OutcomeUnknownError    (ambiguous publication; inspect err.operation.lookup() / .resume())
└── PausedError            (piece_budget reached; explicitly call err.operation.resume())
```

## Full API scope: porcelain vs. sibling modules

| Layer | Where it lives | What it covers |
| --- | --- | --- |
| **Python porcelain** | `import daggerml as dml` (Lessons 1–13) | `open`, `Repository`, `Head`, `Commit`, `Dag`, `DagBuilder` (`dag.commit`, `dag.fail`, `dag.abort`), `Node`, `Uri`, `Map`, `Set`, `Error`, `repo.refs.heads`, `repo.refs.tags` (`Commit.tag_name`), `repo.refs.index`, `repo.refs.remotes`, `repo.remotes`, `FilesystemRemote`, `SshRemote`, `S3Remote`, `PluginRemote`, `Remote`, `RemoteRef`, `SyncOperation`, and all 12 typed error classes (including `DmlError` and `DagExecutionError`) |
| **Native plumbing** | `from daggerml import core` | Explicit transactions, GC (`txn_collect_garbage`), integrity scans (`txn_check_integrity`), 25-field stats including `index` (`txn_stats`), compaction (`repo_compact`), read-only open, raw record encode/decode |
| **CLI & adapters** | `dml` CLI / `dml-remote-<backend>` | Local/remote administration, incremental sync CLI (`--ref-kind head|tag|all`), receipt inspection/pruning, CAS GC, staging cleanup, and standalone executable adapters (such as `dml-remote-s3`) |
| **Recorded calls** | `from daggerml import calls, builtin` | Recorded function and built-in call workflows *(porcelain `func` authoring, closures/reuse, and maintenance/history helpers remain deferred)* |

`Error` is a frozen data value, not a thirteenth exception class. Successful literal Error values have `.error is None`; failed graph control flow raises `DagExecutionError` with the recorded Error in `.error`. [Lesson 12](12-write-through-durability-and-index.md) covers durable write-through builders and index cleanup; [Lesson 13](13-errors-and-error-dags.md) covers error data, failed DAGs and recovery inspection. No lesson adds the deferred Spike 3 porcelain APIs.

---

Previous: [Lesson 10: Guarded push, tracking-first fetch, pull, and remote head deletion](10-sync-push-fetch-pull-and-tracking.md) | Next: [Lesson 12: Write-through durability and local index refs](12-write-through-durability-and-index.md)

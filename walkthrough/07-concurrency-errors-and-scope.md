# Lesson 7: Optimistic concurrency (CAS), short transactions, typed errors, and scope

> Status: Informative walkthrough. The [Local Python porcelain](../docs/spec/python.md#local-python-porcelain) and [Typed errors](../docs/spec/python.md#typed-errors) sections are authoritative for implemented behavior.

Porcelain never holds open LMDB write transactions while user Python runs and never silently overwrites concurrent updates. Instead, it uses **pinned handles + compare-and-swap (CAS) guards** with **explicit typed errors**.

## Example: Pinned handles, CAS conflicts, and retryable rollback

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        # 1. Two independent handles pinned to the same initial tip
        h1 = repo.refs.heads["main"]
        h2 = repo.refs.heads["main"]

        with h1.dag("work") as dag:
            dag.commit("from h1")           # advances h1 in place; h2 stays pinned!

        assert h1.id != h2.id

        # 2. Publishing, deleting, or merging on a stale Head raises ConflictError
        try:
            with h2.dag("work") as dag:
                staged = dag.put("from stale h2")
                dag.commit(staged)
        except dml.ConflictError as err:
            # Stable diagnostics are always attached:
            assert err.status == "invalid_state"
            assert isinstance(err.native_code, int)
            assert err.detail
            # All writes rolled back; h2 did NOT advance and `staged` was NOT promoted.
        else:
            raise AssertionError("expected ConflictError on stale Head")

        # Explicit recovery: re-read a fresh Head and retry
        h2 = repo.refs.heads["main"]
        with h2.dag("work") as dag:
            dag.commit("from refreshed h2")

        # 3. Same-Head interleaving is also caught:
        #    `outer` pins h2.commit at __enter__, so `inner` advancing h2 invalidates `outer`.
        with h2.dag("outer") as outer:
            outer["a"] = 1
            with h2.dag("inner") as inner:
                inner.commit(2)
            try:
                outer.commit(3)             # fails with ConflictError; h2 keeps inner's commit
            except dml.ConflictError:
                pass
            else:
                raise AssertionError("expected ConflictError on interleaved same-Head commit")

        # 4. Failed commit leaves the builder active (so you can fix & retry before exiting):
        missing = dml.Node(repo, b"x" * 16) # nonexistent native node ID
        with h2.dag("recoverable") as dag:
            dag["bad"] = missing
            try:
                dag.commit("attempt 1")     # rolls back cleanly with NotFoundError
            except dml.NotFoundError:
                dag["bad"] = "fixed"        # replace the broken binding...
                dag.commit("attempt 2")     # ...and commit succeeds!
            else:
                raise AssertionError("expected NotFoundError on missing alias")

        assert h2["recoverable"].value == "attempt 2"
```

## Short-transaction and rollback guarantees

- **No transaction while authoring**: `dag["k"] = ...` and `dag.put(...)` run purely in memory (freezing and validating immediately). Only `dag.commit(...)` opens a short LMDB write transaction.
- **All-or-nothing promotion**: `head` advances and written staged `Node`s promote to committed views **only after** native `txn_commit` succeeds. On `ConflictError`, `NotFoundError`, `MapFullError`, or `StorageError`, nothing is written and no handle state mutates.
- **Value-based CAS, no hidden retries**: guards compare the stored commit ID against the handle's observed `id` (value-based, not generation/ABA). Porcelain never retries behind your back.

## Typed error hierarchy

Every porcelain and translated native error inherits from `dml.DmlError(RuntimeError)` and carries `.status` (`str`), `.native_code` (`int`), and `.detail` (`str`):

```text
DmlError (RuntimeError)
├── NotFoundError          (also KeyError — Mapping.get() and `in` work naturally)
├── InvalidArgumentError   (also ValueError — bad names/types/bounds/UTF-8/URI/cycles/dupes)
├── InvalidStateError      (closed repo, sealed/inactive builder, existing branch/tag/remote on create)
│   └── ConflictError      (stale/deleted Head or pinned Remote definition; tracking CAS conflict)
│       └── MergeConflictError (ff_only divergence; strict=True Tree conflict or 0/>1 LCAs)
├── IntegrityError         (corrupt/missing merge-graph records, cycles, 100k/1M limits, tampered state)
├── MapFullError           (LMDB map_size exhausted — pass larger map_size= to dml.open())
├── StorageError           (I/O / storage failures)
├── OutcomeUnknownError    (sync publication may have occurred; inspect err.operation — Lesson 11)
└── PausedError            (sync piece_budget reached; resume err.operation — Lesson 11)
```

## Where Lessons 1–7 fit in the full porcelain API

Lessons 1–7 cover **local graph authoring and merging**. Lessons 8–11 continue with local tags, typed remote descriptors, offline tracking snapshots, guarded synchronization, and sealed operation recovery:

| Layer | Where it lives | What it covers |
| --- | --- | --- |
| **Local authoring & merge** | `import daggerml as dml` (Lessons 1–7) | `open`, `Repository`, `Head`, `Commit`, `Dag`, `DagBuilder`, `Node`, `Uri`, `Map`, `Set`, guarded `Head.merge`, typed errors |
| **Tags, remotes & sync** | `import daggerml as dml` (Lessons 8–11) | `repo.refs.tags` (`Commit.tag_name`), `repo.refs.remotes`, `repo.remotes`, `FilesystemRemote` / `SshRemote` / `S3Remote` / `PluginRemote`, `Remote`, `RemoteRef`, `SyncOperation`, `OutcomeUnknownError`, `PausedError` |
| **Native plumbing** | `from daggerml import core` | Explicit transactions, GC (`txn_collect_garbage`), integrity scans (`txn_check_integrity`), stats (`txn_stats`), compaction (`repo_compact`), read-only open, raw record encode/decode |
| **CLI & recorded calls** | `dml` CLI / `daggerml.calls`, `daggerml.builtin` | Local/remote administration CLI and recorded function/built-in workflows *(porcelain `func` authoring and maintenance helpers remain deferred)* |

---

Previous: [Lesson 6: Guarded local merging (`Head.merge`)](06-guarded-local-merge.md) | Next: [Lesson 8: Local tags (`repo.refs.tags`) and tag snapshot origin](08-local-tags-and-tag-origin.md)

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
├── InvalidStateError      (closed repo, sealed/inactive builder, existing branch on create)
│   └── ConflictError      (stale or deleted Head on commit, del head[k], merge, or head.delete())
│       └── MergeConflictError (ff_only divergence, Tree conflict, 0 or >1 LCAs)
├── IntegrityError         (corrupt/missing merge-graph records, cycles, 100k/1M graph limits)
├── MapFullError           (LMDB map_size exhausted — pass larger map_size= to dml.open())
└── StorageError           (I/O / storage failures)
```

## Current scope: local porcelain vs. sibling modules

| Layer | Where it lives | What it covers |
| --- | --- | --- |
| **Local porcelain** | `import daggerml as dml` | `open`, `Repository`, `Head`, `Commit`, `Dag`, `DagBuilder`, `Node`, `Uri`, `Map`, `Set`, typed errors (Lessons 1–7) |
| **Native plumbing** | `from daggerml import core` | Explicit transactions, GC (`txn_collect_garbage`), integrity scans (`txn_check_integrity`), stats (`txn_stats`), compaction (`repo_compact`), read-only open, raw record encode/decode |
| **Remotes & sync** | `from daggerml import remotes` / `dml` CLI | Named remote definitions and incremental sync over filesystem, SSH, S3, and adapters *(porcelain `repo.remotes` and `refs/tags` remain planned in the [API sketch](../docs/python-porcelain-sketch.md))* |
| **Recorded calls** | `from daggerml import calls, builtin` | Recorded function/built-in call workflows *(porcelain `func` authoring remains deferred)* |

---

Previous: [Lesson 6: Guarded local merging (`Head.merge`)](06-guarded-local-merge.md)

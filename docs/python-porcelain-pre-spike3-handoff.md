# Pre-Spike 3 implementation plan and handoff: merge, incremental DAG persistence, and errors

Status: Non-normative working implementation plan and session handoff.

## Authority boundary

This document records the agreed design and milestone implementation plan for
three revisions to Spike 1 and Spike 2 porcelain/core behavior before starting
Spike 3. It is a working plan, not an as-built specification. For currently
implemented contracts, see [spec/python.md](spec/python.md),
[spec/repository.md](spec/repository.md), [spec/objects.md](spec/objects.md),
[spec/records.md](spec/records.md), [spec/transfer.md](spec/transfer.md), and
[spec/cli.md](spec/cli.md). For validation rules, see
[validation-policy.md](validation-policy.md). For Spike 1 and Spike 2 delivery
records, see [python-porcelain-spike1-progress.md](python-porcelain-spike1-progress.md)
and [python-porcelain-spike2-progress.md](python-porcelain-spike2-progress.md).

All code examples below are informative.

## Pre-1.0 development assumption

This is a pre-`v1.0.0` green-field repository (see
[spec/AGENTS.md](spec/AGENTS.md#pre-10-development)). Do not add migration
layers, legacy compatibility shims, or version-negotiation fallbacks for older
pre-1.0 binaries or ephemeral development repositories. Keep changes clean,
direct, and minimal.

## Summary of agreed design decisions

### 1. Conflict-free `-X ours` merge with opt-in `strict`

- Adopt Git's `ours` / `theirs` convention for `a.merge(b)`: `a` (`self`, left
  side, updated in place) is `ours` (parent 0); `b` (`other`, right side,
  merged in) is `theirs` (parent 1).
- Signature: `head.merge(other, *, ff_only=False, strict=False)` (no `strategy`
  parameter).
- Equal commit or `other` already an ancestor of `ours`: no-op.
- `ours` an ancestor of `other`: fast-forward.
- Diverged with `ff_only=True`: raises `MergeConflictError`.
- Diverged with `strict=True`: preserves the existing Spike 1 fail-closed 3-way
  merge (`MergeConflictError` on same-name conflicts, 0 LCAs, or >1 LCAs).
- Diverged with `strict=False` (default): Git `-X ours` per-DAG-name semantics
  that never raise `MergeConflictError`:
  - **0 LCAs (unrelated histories):** 2-way overlay `{**theirs, **ours}` (`ours`
    wins on shared DAG names; entries only in `theirs` survive).
  - **≥1 LCAs (unique base or criss-cross):** all-LCAs consensus—for each DAG
    name `k`, take `theirs.get(k)` if `ours.get(k) == lca.get(k)` for **every**
    LCA (meaning `ours` did not change `k` relative to any LCA); otherwise keep
    `ours.get(k)`. Reduces identically to standard 3-way `-X ours` when there
    is 1 LCA, applies clean `theirs` edits/deletes to untouched DAGs in
    criss-cross merges, and conservatively picks `ours` on LCA-disagreed names.
- Stale-head CAS continues to raise `ConflictError` on every path.
- `origin.pull(head, *, ff_only=True, strict=False, ...)`: keeps `ff_only=True`
  as the default and validates/forwards `strict` to `head.merge(...)`.

### 2. Incremental DAG durability and concurrent visibility (`refs/index/`)

- **Dedicated C-core staging namespace (`refs/index/<name>`):**
  - Single validated ASCII name (same name profile and key mechanics as
    `refs/heads/` and `refs/tags/`), exposed in C as `dml_txn_index_create`,
    `dml_txn_index_update`, `dml_txn_index_get`, `dml_txn_index_list`, and
    `dml_txn_index_delete_expected`, and in Python porcelain as
    `repo.refs.index`.
  - Counted in `dml_repo_stats` (`index`), treated as a GC retention root and
    checked by integrity scans, and excluded from remote sync inventories,
    push, and fetch.
  - Serves purely as GC roots preserving intermediate work across crashes and
    as live observation pointers for concurrent sidecars (aligned with the
    historical concept in [archive/spec/object-model.md](archive/spec/object-model.md)).
- **Write-through `DagBuilder` (`head.dag(name)`):**
  - Active immediately on construction (`dag = head.dag(name)` works both
    standalone without `with` and inside `with head.dag(name) as dag:`).
  - Captures `base = head.commit`, generates a unique chronological/random
    ASCII `run_id` (exposed as read-only `dag.index_name`), and creates
    `refs/index/<run_id>` pointing to an initial flat WIP `Commit`.
  - Every `dag.put(value)` and `dag[k] = value` writes immutable
    `DATUM`/`NODE`/`SUBDAG` records immediately in a short write transaction
    (so every returned `Node` immediately has a real 16-byte native `_id`),
    then atomically updates `refs/index/<run_id>` to a **flat latest-snapshot
    WIP `Commit`**:
    - `parents = (base.id,)` (no chained WIP commits; superseded WIP wrappers
      become immediately GC-able and `wip.parents[0]` is always `base`).
    - Tree = the full captured `base` Tree with only `dag_name` added or
      replaced by `wip_dag`; every other entry retains its exact DAG ID.
      Later head changes do not enter these WIP snapshots.
    - `wip_dag`'s bindings are strictly the user's current named bindings
      (`self._bindings`)—no synthetic or reserved user binding names.
    - `wip_dag`'s `root` is a porcelain WIP envelope `NODE_SUBDAG`
      (`role = "dml-porcelain-wip-v1"`) whose internal bindings pin all
      anonymous `dag.put(...)` nodes and overwritten bindings created by this
      builder so concurrent GC cannot sweep them while active or after a crash.
  - **Lazy projections:** Lightweight derived projections (`node[i]`, `*node`,
    `node.items()`) over already-persisted container nodes remain lazy in memory
    and flush in one batch when bound (`dag[k] = ...`), passed to `dag.put(...)`,
    or committed—avoiding N-fsync amplification during unpacking (`[*big_list]`).
  - **Sidecar inspection (`wip = repo.refs.index[run_id]`):**
    - `wip[name].dag` works normally and exposes every completed binding so far.
    - `wip[name].value`, `wip[name].error`, indexing, iteration, `len`, `keys`,
      `items`, and passing `wip[name]` into another `DagBuilder` raise
      `InvalidStateError` ("DAG is still in progress"). Individual completed
      bindings (`wip[name].dag["a"]`) are ordinary persisted nodes and can be
      inspected or reused freely.
  - **Hard crash (`SIGKILL`/power loss):** `refs/index/<run_id>` stays durable
    and GC-protected on disk until inspected or explicitly deleted via
    `del repo.refs.index[run_id]` / `repo.refs.index.pop(run_id)`.

### 3. Error-terminated DAGs and first-class error values

- **Native dual error representation:**
  - **`DML_DATUM_ERROR = 11` (error as first-class data):** unary composite
    datum wrapping a single 16-byte target `REC_DATUM` ID (total 56 bytes,
    `payload_len = 16`, `view->count = 1`). Participates in reference
    validation, integrity checks, GC, compaction, and DMLL/incremental sync.
  - **`DML_NODE_ERROR = 3` (error as control flow / abnormal DAG termination):**
    node kind targeting a `REC_DATUM` whose datum kind is enforced to be
    `DML_DATUM_ERROR` across repository writes/reads, integrity scans, tracking
    apply, and DMLL bundle imports.
- **Python error types:**
  - `dml.Error`: frozen standalone value type (like `dml.Uri`, distinct from
    `dict`), backed by `DATUM_ERROR` wrapping a canonical `MAP` datum with
    `"type"` (`STRING`), `"message"` (`STRING`), `"traceback"` (`STRING`), plus
    `"cause"` (`DATUM_ERROR`) and `"context"` (`DATUM_ERROR`) when present.
    Also preserves raw payload fallback if a `DATUM_ERROR` created via low-level
    plumbing wraps a non-canonical datum.
  - `dml.DagExecutionError(DmlError)`: raised on value-level access to a
    `NODE_ERROR` node; carries `.error: dml.Error`.
- **Reading and reusing a failed `Node` (`NODE_ERROR`):**
  - `node.dag`: works normally, exposing all named bindings recorded before the
    failure.
  - `node.error`: returns `dml.Error` when the resolved node is `NODE_ERROR`,
    or `None` on success (including a successful DAG whose literal value is a
    `dml.Error` datum).
  - `node.value` (and `__getitem__`, `__len__`, `__iter__`, `keys`, `items`):
    raises `DagExecutionError(node.error)`.
  - Passing `failed_node` into another builder `dag2`:
    - `dag2["prev"] = failed_node` and `dag2.put(failed_node)`: **allowed**
      (writes a pure `NODE_SUBDAG` edge preserving provenance and GC retention).
    - `dag2["batch"] = [ok_node, failed_node]` (and `SET`/`MAP` collections):
      **allowed** (the collection's native datum stores `failed_node`'s
      `DATUM_ERROR` ID so `batch.value` decodes cleanly to
      `[ok_val, dml.Error(...)]`, while `dml-porcelain-list/set/map-v1`
      retains the `member.i -> failed_node` `NODE_SUBDAG` edge).
    - `dag2.commit(failed_node)`: **rejected** with `DagExecutionError` (so
      `commit()` always produces a successful value DAG and `fail()` /
      exception exit is the sole path for control-flow error DAGs).
- **Terminal builder methods and context-manager lifecycle:**
  - `dag.commit(result)`: rejects `NODE_ERROR` root; atomically checks head CAS
    and expected WIP index ref, publishes final `REC_DAG` (`root = result`,
    `bindings = self._bindings`, no WIP envelope) + full updated Tree +
    1-parent Commit on `base`, advances `head`, deletes `refs/index/<run_id>`,
    seals `dag`, and returns the new `Commit`.
  - `dag.fail(error)`: accepts `BaseException | dml.Error | str`; encodes
    `DATUM_ERROR` + `NODE_ERROR`, atomically checks head CAS and expected WIP
    index ref, publishes error `REC_DAG` (`root = error_node`,
    `bindings = self._bindings`, no WIP envelope) + full updated Tree +
    1-parent Commit on `base`, advances `head`, deletes `refs/index/<run_id>`,
    seals `dag`, and returns the new `Commit`.
  - `dag.abort()`: deletes `refs/index/<run_id>` via expected delete, leaves
    `head` untouched, and seals `dag`.
  - `with head.dag(name) as dag:` exit rules (only when not already sealed by
    `commit`, `fail`, or `abort`):
    - Any uncaught `BaseException` (including `KeyboardInterrupt` and
      `SystemExit`): calls `dag.fail(exc)`, deletes `refs/index/<run_id>`,
      seals `dag`, and lets the original exception propagate.
    - Clean exit without calling `commit()`, `fail()`, or `abort()`: calls
      `dag.fail(InvalidStateError(...))`, deletes `refs/index/<run_id>`, seals
      `dag`, and raises `InvalidStateError`.
    - If committing the error DAG in `__exit__` fails (stale-head
      `ConflictError`, `MapFullError`, closed repository, etc.): preserves
      `refs/index/<run_id>` on disk (updating it to a WIP Commit containing the
      error DAG on stale-head `ConflictError` while storage remains writable),
      seals `dag`, and lets the commit failure propagate chained via Python's
      `__context__`.
    - Once sealed, a subsequent exception before leaving `with` performs no
      repository write in `__exit__`.

---

## Informative target acceptance sketch

```python
import daggerml as dml

with dml.open("./repo", create=True) as repo:
    main = repo.refs.heads["main"]
    repo.refs.heads["exp"] = main
    exp = repo.refs.heads["exp"]

    # 1. Incremental durability & sidecar observation
    dag = exp.dag("train")                       # standalone active builder
    dag["dataset"] = [1, 2, 3]                   # persisted immediately in LMDB
    wip = repo.refs.index[dag.index_name]        # visible to concurrent readers
    assert wip.parents == (main.commit,)
    assert wip["train"].dag["dataset"].value == [1, 2, 3]
    # wip["train"].value raises InvalidStateError (still in progress)
    dag.commit([*dag["dataset"], 4])
    assert dag.index_name not in repo.refs.index

    # 2. Error-terminated DAGs & first-class dml.Error
    try:
        with exp.dag("bad_run") as bad:
            bad["step1"] = "ok"
            raise ValueError("bad lr")
    except ValueError:
        pass
    failed = exp["bad_run"]
    assert failed.dag["step1"].value == "ok"
    assert failed.error.type == "builtins.ValueError"
    assert failed.error.message == "bad lr"
    # failed.value raises DagExecutionError(failed.error)

    # First-class error data & provenance-preserving collections
    with exp.dag("batch") as batch:
        batch["prev"] = failed
        batch.commit([exp["train"], failed])     # stores DATUM_ERROR + NODE_SUBDAG edge
    assert batch_res := exp["batch"].value
    assert batch_res[0] == [1, 2, 3, 4] and isinstance(batch_res[1], dml.Error)

    # 3. Conflict-free -X ours merge (main = ours, exp = theirs)
    with main.dag("train") as m:
        m.commit(["main-version"])
    merged = main.merge(exp)                     # no MergeConflictError
    assert main["train"].value == ["main-version"]   # ours wins on conflict
    assert "batch" in main                           # non-conflicting theirs applies
```

---

## Sequenced milestone plan

Execute these four milestones in order. Each milestone leaves the repository
passing the full validation gate before moving to the next.

### Milestone 1: Conflict-free `-X ours` merge and `strict` flag (pure Python)

**Scope:** Zero C-core changes; updates merge and pull semantics only.

1. **Finite design check (`spec/porcelain_merge_design.qnt`):**
   - Extend the existing TLC model with `strict: bool` alongside `ff_only`.
   - Model 0-LCA overlay `{**theirs, **ours}`, unique-LCA `-X ours`, and a
     multi-LCA criss-cross scenario verifying all-LCAs consensus (untouched
     `theirs` update/delete applies; LCA-disagreed name keeps `ours`).
   - Run TLC and negative controls (missing CAS guard, wrong conflict winner,
     dropping untouched `theirs` change on criss-cross) before editing runtime
     code.
2. **Runtime:**
   - `python/daggerml/_porcelain.py`:
     - Update `_merge_trees(bases, ours, theirs, *, strict)`:
       - `strict=True`: require `len(bases) == 1`; raise `MergeConflictError`
         on conflicting edits.
       - `strict=False`: if `not bases`, return `{**theirs, **ours}`; else for
         each name across `ours`, `theirs`, and all `bases`, select `right` if
         `all(b.get(name) == left for b in bases)` else `left`.
     - Update `Head.merge(other, *, ff_only=False, strict=False)`: validate exact
       `bool` for `strict`; keep equal/ancestor no-op, fast-forward,
       `ff_only=True` → `MergeConflictError`, stale-head CAS → `ConflictError`,
       and ordered parents `(ours.id, theirs.id)`.
   - `python/daggerml/_porcelain_remotes.py`:
     - Update `Remote.pull(head, *, ff_only=True, strict=False, ...)`: validate
       `type(strict) is bool` and forward `strict` to `head.merge(...)`.
3. **Tests and contracts:**
   - `tests/test_porcelain_merge.py`: move existing default conflict / 0-LCA /
     criss-cross `MergeConflictError` tests to `strict=True`; add exhaustive
     64-case `-X ours` table checks, 0-LCA overlay tests, multi-LCA criss-cross
     consensus tests (covering both agreed and disagreed DAG names), `strict`
     validation, and stale-head CAS coverage on all paths.
   - `tests/test_porcelain_sync.py` & `tests/porcelain_spike2_smoke.py`: cover
     `origin.pull(head, ff_only=False)` (default `-X ours`) and `strict=True`,
     confirming `ff_only=True` stays the default.
   - Update [spec/python.md](spec/python.md#guarded-local-merge),
     [spec/python.md](spec/python.md#guarded-synchronization-porcelain), and
     [python-porcelain-sketch.md](python-porcelain-sketch.md).
4. **Gate:** `nix develop .#quint -c ./scripts/check.sh --quint` and
   `python -B tests/check_packaging.py`.

---

### Milestone 2: Native C core and thin binding (`DML_DATUM_ERROR`, `DML_NODE_ERROR`, `refs/index/`)

**Scope:** All C-core, `dml_core.c`, CLI/stream plumbing, native replay, fault,
Valgrind, installed-C, and diagram updates.

1. **Finite design check:**
   - Add a small finite TLC model in `spec/` covering `refs/index/` retention,
     GC release, namespace isolation from heads/tags/tracking, and
     `NODE_ERROR -> DATUM_ERROR` target-kind validation. Run TLC + negative
     controls before runtime edits.
2. **C headers and record/object codecs:**
   - `include/dml/record.h`: add `DML_DATUM_ERROR = 11` to `dml_datum_kind`;
     add `dml_object_id target;` to `dml_datum_input.value`.
   - `include/dml/object.h`: add `#define DML_NODE_ERROR 3`.
   - `src/record.c`:
     - Update datum kind range checks to `DML_DATUM_NULL .. DML_DATUM_ERROR`.
     - Validate and encode `DML_DATUM_ERROR`: exact 16-byte payload holding the
       target `REC_DATUM` ID (total length 56 bytes, `view->count = 1`).
   - `src/object.c`:
     - Allow `DML_NODE_ERROR` in `dml_validate_object` and `dml_object_encode`.
     - Update `dml_object_refs_init`:
       - `DML_DATUM_ERROR`: 1 ref of type `DML_REC_DATUM` at
         `data + DML_DATUM_PREFIX_SIZE`.
       - `DML_NODE_ERROR`: 1 ref of type `DML_REC_DATUM` at `data + 24`.
3. **Target-kind enforcement (`DML_NODE_ERROR` → `DML_DATUM_ERROR`) across all four native validation sites:**
   - `src/repo.c` (`validate_object_references`): for `DML_REC_NODE` with kind
     `DML_NODE_ERROR`, verify the stored target datum has kind
     `DML_DATUM_ERROR`; return `DML_INVALID_KIND` otherwise (applies to both
     `dml_txn_put_object` and `dml_txn_get_object`).
   - `src/repo_check.c` (`walk_objects`): for `DML_NODE_ERROR`, count a target
     datum whose kind is not `DML_DATUM_ERROR` as a broken edge (blocks GC and
     compaction).
   - `src/transfer.c` (`walk` in `dml_repo_apply_tracking`): enforce the same
     check on tracking-closure validation.
   - `src/transfer_file.c` (`parse_file`): add a 1-bit `is_error_datum` flag on
     `object_meta` (set when `type == DML_REC_DATUM` and datum kind is
     `DML_DATUM_ERROR`), and reject any `DML_NODE_ERROR` frame whose target
     lacks that flag with `DML_INVALID_KIND`.
4. **`refs/index/<name>` namespace:**
   - `include/dml/repo.h`:
     - Add `size_t index;` to `dml_repo_stats`.
     - Declare `dml_txn_index_create`, `dml_txn_index_update`,
       `dml_txn_index_get`, `dml_txn_index_list`, and
       `dml_txn_index_delete_expected` (same signature, ASCII name validation,
       commit-target validation, raw-ID expected-delete, and write-poisoning
       contract as `dml_txn_ref_*`).
   - `src/repo.c`:
     - Add `static const char index_prefix[] = "refs/index/";`.
     - Wire into `stats_family` (`&stats->index`) and `classify_entry_key`
       (`DML_REC_REF`, automatically making `refs/index/*` GC roots and
       integrity-checked refs).
     - Implement the five `dml_txn_index_*` functions.
     - Keep `refs/index/*` excluded from remote sync inventories, transfer
       publication, and named-remote orphan-tracking guards.
5. **Thin Python binding and plumbing:**
   - `python/dml_core.c`:
     - Export `DATUM_ERROR` and `NODE_ERROR`.
     - Support `DATUM_ERROR` in `datum_encode` (accepts 16-byte datum ID),
       `datum_decode` (returns `(target_16_bytes, DATUM_ERROR)`), and
       `datum_members` (returns `(target_16_bytes,)`).
     - Support `NODE_ERROR` in `object_encode`.
     - Expose `txn_index_create`, `txn_index_update`, `txn_index_get`,
       `txn_index_list`, and `txn_index_delete_expected`.
     - Add `"index"` key to `txn_stats` dict (25 keys total).
   - `python/daggerml/_record_stream.py` and `python/daggerml/cli.py`:
     - Handle `DATUM_ERROR` (1 datum dependency) and `NODE_ERROR` (`REC_DATUM`
       target) in stream dependency walks and CLI inspection.
     - Include `"index"` in CLI `stats` output.
6. **Tests, Quint replay, and docs:**
   - Add one-CAPI core replay histories (`spec/` + `tests/replay_core.py` +
     `tests/replay_python_binding.py`) for `DATUM_ERROR`, `NODE_ERROR`,
     `refs/index/*`, GC retention/release, and DMLL export/import (including
     negative tests for `NODE_ERROR` pointing to non-`DATUM_ERROR` in storage,
     integrity check, GC, and DMLL import).
   - Add native C tests for fault/boundary/GC/compaction behavior; run Valgrind
     on native transfer/index/error suites; update and run installed-C consumer
     (`tests/installed_maintenance.c`).
   - Update 24→25 `stats` key assertions in `spec/maintenance_rules.qnt`,
     `spec/maintenance_workflow_rules.qnt`, `tests/repo_maintenance.c`,
     `tests/local_tags.c`, and `tests/transfer_file_boundaries.c`.
   - Update [spec/records.md](spec/records.md),
     [spec/objects.md](spec/objects.md),
     [spec/repository.md](spec/repository.md),
     [spec/transfer.md](spec/transfer.md), [spec/cli.md](spec/cli.md),
     [spec/python.md](spec/python.md) (binding section), and
     [lmdb-entity-diagram.html](lmdb-entity-diagram.html) (following
     [visualization maintenance](documentation-guidelines.md#as-built-visualization-maintenance)).
7. **Gate:** `scripts/check.sh --quint`, `tests/check_packaging.py`,
   installed-C consumer, and Valgrind.

---

### Milestone 3: Porcelain `dml.Error`, `DagExecutionError`, and `NODE_ERROR` reads/collections

**Scope:** Pure Python value, node, and collection layer over Milestone 2's
native `DATUM_ERROR` and `NODE_ERROR` primitives.

1. **Errors and exports:**
   - `python/daggerml/_porcelain_errors.py`: add `DagExecutionError(DmlError)`
     storing `.error` (`dml.Error`).
   - `python/daggerml/__init__.py`: export `Error` and `DagExecutionError` in
     `__all__`. Keep top-level `.py` modules only under `python/daggerml/` and
     zero third-party runtime dependencies.
2. **Datum layer (`python/daggerml/_porcelain_datums.py`):**
   - Add frozen standalone `Error` class (distinct from `dict`):
     - Attributes: `type`, `message`, `traceback` (default `""`), `cause`
       (`Error | None`), `context` (`Error | None`), and `payload` (raw decoded
       payload fallback when a native `DATUM_ERROR` created via plumbing does
       not match the canonical MAP shape).
     - `Error.from_exception(exc)`: captures qualified class name
       (`f"{cls.__module__}.{cls.__qualname__}"`), `str(exc)`, formatted
       traceback, and recursive `cause` (`__cause__`) / `context`
       (`__context__` when `__suppress_context__` is false and not identical to
       `__cause__`, with seen-set cycle guard).
     - Canonical MAP payload written inside `DATUM_ERROR`: always `"type"`,
       `"message"`, `"traceback"`; include `"cause"` / `"context"` keys only
       when non-`None` (encoded as nested `DATUM_ERROR`).
   - Wire `Error` through `_freeze`, `_write_datum`, `_read_datum`, `_decode`,
     and `_Key` (supporting standalone `Error`, nested `Error` inside
     `LIST`/`SET`/`MAP`, canonical duplicate detection, and `.value` hashability
     checks for non-canonical unhashable payloads inside `SET`/`MAP`).
3. **Node and profile layer (`python/daggerml/_porcelain_profiles.py`, `python/daggerml/_porcelain_nodes.py`):**
   - Generalize `_resolved_id` → `_resolve_node(tx, identifier, dag_id=None)`
     returning `(node_kind, datum_id)` (`NODE_LITERAL` or `NODE_ERROR`),
     detecting cycles across `NODE_SUBDAG` chains.
   - Update `_profile()` so member/key/item resolution accepts both
     `NODE_LITERAL` and `NODE_ERROR` targets cleanly.
   - On `Node`:
     - Add `@property def error(self)`: returns decoded `Error` if resolved
       node is `NODE_ERROR`, else `None`.
     - Update `.value`, `__getitem__`, `__len__`, `__iter__`, `keys()`, and
       `items()` to raise `DagExecutionError(err)` when resolved node is
       `NODE_ERROR`.
     - Keep `.dag` unchanged (user sub-DAGs remain inspectable even when their
       root is `NODE_ERROR`).
   - Support embedding a `NODE_ERROR` node inside collections
     (`[ok_node, failed_node]`, `{k: failed_node}`, etc.): collection datum
     contains `failed_node`'s `DATUM_ERROR` ID while `dml-porcelain-list/set/map-v1`
     retains the exact `NODE_SUBDAG` edge to `failed_node`.
4. **Tests and docs:**
   - `tests/test_porcelain_datums.py`, `tests/test_porcelain_nodes.py`,
     `tests/test_porcelain_collections.py`: round-trip `dml.Error` (plain,
     chained `cause`/`context`, inside `LIST`/`SET`/`MAP`, duplicate rejection,
     plumbing non-canonical payload fallback); inspect native-authored
     `NODE_ERROR` DAGs (`.error`, `.dag`, `.value`/indexing/iteration raising
     `DagExecutionError`); embed `failed_node` in collections and verify both
     `.value` decoding and native `NODE_SUBDAG` edge/GC retention.
   - Update [spec/python.md](spec/python.md#exact-literal-datum-input),
     [spec/python.md](spec/python.md#read-only-graph-values),
     [spec/python.md](spec/python.md#collection-and-projection-provenance), and
     [spec/python.md](spec/python.md#typed-errors).
5. **Gate:** `scripts/check.sh --quint` and `tests/check_packaging.py`.

---

### Milestone 4: Write-through `DagBuilder`, `repo.refs.index`, and `commit` / `fail` / `abort` / `__exit__` lifecycle

**Scope:** Replaces pure in-memory staging with incremental LMDB persistence,
concurrent sidecar observation, standalone + context-manager authoring, and
automatic error-DAG commits.

1. **Finite design check (`spec/porcelain_dag_lifecycle_design.qnt`):**
   - Model standalone and `with` lifecycles, flat WIP commits under
     `refs/index/<run_id>`, WIP-envelope pinning of anonymous/overwritten nodes,
     interleaved GC (both active and post-crash), rival head updates, external
     index-ref deletion, and all terminal transitions (`commit`, `fail`,
     `abort`, uncaught `BaseException`, missing-commit exit, and stale-head
     failure during `__exit__`).
   - Run TLC and negative controls (missing WIP pin swept by GC, lost index ref
     on stale-head `__exit__`, committing `NODE_ERROR` via `commit()`, leaking
     WIP envelope into final DAG) before editing runtime code.
2. **Runtime:**
   - `python/daggerml/_porcelain.py`:
     - Add `IndexRefs(Mapping)` (`repo.refs.index`): read-only `Commit` lookup,
       iteration, length, membership, `get`, and atomic expected deletion
       (`__delitem__`, `pop` via `core.txn_index_delete_expected`); no
       `__setitem__`. Attach `self.index = IndexRefs(repo)` to `Refs`.
   - `python/daggerml/_porcelain_profiles.py`:
     - Add `WIP_ROLE = "dml-porcelain-wip-v1"` and `_is_wip_dag(tx, dag_id)`
       helper recognizing the WIP envelope sub-DAG shape.
   - `python/daggerml/_porcelain_nodes.py`:
     - On WIP-root DAGs (`wip_commit[name]`): keep `.dag` working normally;
       raise `InvalidStateError` on `.value`, `.error`, `__getitem__`,
       `__len__`, `__iter__`, `keys()`, `items()`, and builder adoption.
     - Keep projections (`node[i]`, `*node`, `node.items()`) lazy over persisted
       nodes so unpacking flushes in one batch when passed to `put`,
       `__setitem__`, or `commit`.
   - `python/daggerml/_porcelain_builder.py`:
     - **Active on `__init__`:** validate `name`, capture `self._base = head.commit`,
       generate unique chronological/random ASCII `run_id` (expose read-only
       `dag.index_name`), write initial WIP `REC_DAG` + `REC_TREE` (the captured
       base Tree with only `name` added or replaced by `wip_dag`)
       + WIP `REC_COMMIT` (`parents = (base.id,)`) and create
       `refs/index/<run_id>` via `core.txn_index_create`.
     - **Write-through `put(value)` and `__setitem__(name, value)`:**
       - Validate/freeze input and reject WIP-root nodes.
       - Open one short write transaction: persist new datums, nodes, and any
         lazy projection sub-DAGs; verify `refs/index/<run_id>` still matches
         `self._wip_id` (fail closed with `ConflictError` if externally deleted
         or moved); update `self._pins` (retaining anonymous and overwritten
         nodes in the WIP envelope), write updated WIP `REC_DAG` + `REC_TREE` +
         flat WIP `REC_COMMIT` (`parents = (base.id,)`); update
         `refs/index/<run_id>` via `core.txn_index_update`; commit txn; update
         `self._wip_id` and return `Node(self._repo, node_id)`.
     - **Terminal methods (each seals `dag` on completion):**
       - `commit(result)`: reject `NODE_ERROR` root with `DagExecutionError`;
         in one atomic write txn, check `head._guard(tx, self._base.id)` and
         `txn_index_delete_expected(tx, run_id, self._wip_id)`, persist any
         lazy projection in `result`, write final `REC_DAG` (`root = result`,
         `bindings = self._bindings`, no WIP envelope), updated full Tree, and
         1-parent Commit on `self._base.id`, advance `refs/heads/<head>`, then
         advance `head._commit` and return the new `Commit`.
       - `fail(error)`: accept `BaseException | Error | str`; encode
         `DATUM_ERROR` + `NODE_ERROR`; in one atomic write txn, check
         `head._guard(tx, self._base.id)` and
         `txn_index_delete_expected(tx, run_id, self._wip_id)`, write error
         `REC_DAG` (`root = error_node`, `bindings = self._bindings`, no WIP
         envelope), updated full Tree, and 1-parent Commit on `self._base.id`,
         advance `refs/heads/<head>`, then advance `head._commit` and return
         the new `Commit`.
       - `abort()`: in one short write txn, delete `refs/index/<run_id>` via
         `txn_index_delete_expected(tx, run_id, self._wip_id)`, leaving `head`
         untouched.
     - **Context manager (`__enter__` / `__exit__`):**
       - `__enter__`: reject reentry or sealed builder; push `_ACTIVE_BUILDER`.
       - `__exit__(exc_type, exc, tb)`: always reset `_ACTIVE_BUILDER`. If
         already sealed, return `False`.
         - If `exc_type is not None` (any `BaseException`): attempt
           `self.fail(exc)` and return `False`.
         - If `exc_type is None`: attempt
           `self.fail(InvalidStateError("DAG exited without calling commit(), fail(), or abort()"))`
           and raise `InvalidStateError`.
         - If `self.fail(...)` raises (e.g. stale-head `ConflictError`,
           `MapFullError`, closed repo): keep `refs/index/<run_id>` on disk
           (on stale-head `ConflictError`, update `refs/index/<run_id>` to a
           WIP Commit holding the error DAG if writable), seal `dag`, and let
           the commit error propagate chained via `__context__`.
3. **Tests, smokes, and docs:**
   - Update Spike 1 authoring/collection tests whose old expectations change
     (`tests/test_porcelain_authoring.py`, `tests/test_porcelain_collections.py`):
     in-memory staging assertions → write-through + `refs/index/<run_id>`;
     silent exit without `commit()` → `dag.abort()` vs. auto-error-commit +
     `InvalidStateError`; pre-`__enter__` rejection → standalone active usage.
   - Add dedicated tests covering:
     - Immediate native `node._id` on `put` / `__setitem__`.
     - Live cross-process / separate-handle sidecar reading via
       `repo.refs.index`, including `wip[name].dag` reads and
       `InvalidStateError` on `wip[name].value` / builder adoption.
     - Concurrent `gc` during an active run and after a simulated crash
       (verifying named bindings, anonymous `put()` nodes, and overwritten
       bindings all survive, while superseded WIP commits are collectible).
     - Lazy unpacking (`[*big_list]`) performing a single write txn on bind/commit.
     - Standalone `dag.commit` / `dag.fail` / `dag.abort` without `with`.
     - `with` auto-error-commit on `Exception`, `KeyboardInterrupt` /
       `SystemExit`, missing-commit clean exit, already-sealed post-commit
       exception, and stale-head `ConflictError` during `__exit__` preserving
       `refs/index/<run_id>` with the error DAG.
     - External `del repo.refs.index[run_id]` causing subsequent builder writes
       to fail closed.
     - `dag.commit(failed_node)` rejection; `dag["prev"] = failed_node` and
       `dag["batch"] = [ok_node, failed_node]` provenance & GC retention.
     - `refs/index/*` exclusion from remote `fetch` / `push` / `pull` and
       named-remote orphan-tracking guards.
   - Update installed-wheel smokes (`tests/porcelain_authoring_smoke.py`,
     `tests/porcelain_spike1_smoke.py`, `tests/porcelain_spike2_smoke.py`).
   - Update [spec/python.md](spec/python.md#literal-dag-authoring),
     [python-porcelain-sketch.md](python-porcelain-sketch.md),
     [lmdb-entity-diagram.html](lmdb-entity-diagram.html) (if any displayed
     porcelain/index boundary changed), and `tests/README.md`.
4. **Final validation gate (fresh and serial on frozen sources):**
   - `nix develop .#quint -c ./scripts/check.sh --quint`
   - `python -B tests/check_packaging.py` (isolated core-only and adapter-only
     wheels; confirm `daggerml` `Requires-Dist` stays empty)
   - Installed-C consumer and Valgrind checks on native paths
   - Repository-local Markdown link/anchor verification and `git diff --check`

---

## Explicitly out of scope

- Spike 3 features: `func` authoring, closures, reuse/selections, execution
  adapters, and maintenance/history/provenance inspection porcelain (`log`,
  `gc`, `check`, `stats`, `compact`, read-only porcelain open).
- Remote synchronization of `refs/index/*`.
- Pre-1.0 repository migration or backward-compatibility layers.

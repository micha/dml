# Native guarded merge

## Authority boundary

This document owns the implemented native merge plan, guarded apply, ancestry,
Tree policy and resource bounds in [`merge.h`](../../include/dml/merge.h).
[Repository guards](repository.md#selected-raw-reads-and-guarded-updates) own raw ref storage and expected-ID
comparison; [Python](python.md#guarded-local-merge) and [CLI](cli.md#guarded-merge-and-pull)
own host inputs, wrappers and presentation. Merge adds no persisted entity,
record format, ref kind or network policy.

## Plans and transactions

`dml_merge_plan_create` accepts a caller-owned read or unpoisoned write
transaction, a local `DML_REF_HEAD` or `DML_REF_INDEX` name, a present
`dml_ref_expected`, a fixed other commit ID, and explicit `ff_only`/`strict`
options. The expected ID is ours; the other ID is theirs. Analysis MUST NOT
write repository data, poison the writer, commit, refresh a guard or retry.

Call-local precedence is:

1. Validate the transaction, complete local input shape, names and separate empty
   output storage.
2. Validate stored guard bytes and compare the original typed expected ID.
3. Validate the complete union commit-parent closure, including active-path
   cycle detection and each visited commit's direct Tree, then both tips' direct
   commit references.
4. Select no-op, fast-forward or divergent merge, enforcing the selected policy.

Malformed stored guards are integrity damage. A well-formed moved/deleted guard
is conflict, even if either proposed history is missing or malformed. Every
path, including equal tips and no-op, validates both required closures and tip
references. This is not a computational-object closure scan: history walks
validate commits and their direct Trees, and divergent Tree reads additionally
validate directly named DAG records, not their recursive object dependencies.

The opaque plan copies the name, original typed guard, options, fixed tips,
ordered result parents, sorted genuine base IDs and any encoded merged records.
It retains no repository, transaction, borrowed storage page or scratch handle.
`dml_merge_plan_get` returns another owned copy of the result. Results survive
plan, transaction and repository destruction. Release plans with
`dml_merge_plan_free` and results with `dml_merge_result_free`; both accept null.

`dml_merge_apply` requires the caller's writer. It MUST compare the copied
original guard before any target or ancestry access, revalidate the fixed commit
closures and required direct targets in this snapshot, and apply the copied
result through `dml_txn_ref_update_expected`. It never recomputes policy against
new tips. A divergent apply writes its copied Tree and Commit, followed by the
guarded destination update, in that same writer. No-op still calls the guarded
primitive to validate its target. The service neither creates a nested repository
writer nor commits, retries or refreshes the caller's guard. Any apply failure
with a valid writer poisons it; failed commit or abort rolls back all its writes.
A successful result is provisional until the caller commits.

All input spans, output slots, service-owned state and optional error storage
MUST be separate. Plan slots start null and result structs fully zeroed. Invalid
dirty or aliased outputs are rejected without replacing them; all other failures
leave empty outputs empty. Error storage which itself aliases inputs/state is not
written. The caller must externally synchronize native transaction use.

## Merge policy

Commit parents are traversed in packed order. Genuine lowest common ancestors
(LCAs) are common ancestors which are not ancestors of another common ancestor;
shortest-path distance is not a substitute. Shared ancestors count once.

- Equal tips, or theirs an ancestor of ours: no-op, returning ours and its
  existing ordered parents.
- Ours an ancestor of theirs: fast-forward to theirs, returning its parents.
- Divergence with `ff_only`: reject, independently of `strict`.
- Other divergence: merge Trees by ASCII DAG name and exact DAG ID. DAG contents
  are never merged internally. The resulting Commit has ordered parents
  `(ours, theirs)`.

Without `strict`, unrelated histories overlay ours over theirs: ours wins shared
names, and names only in theirs survive. With one or more LCAs, inspect every
name across both tips and all base Trees. Select theirs exactly when ours equals
that entry in **every** base; otherwise select ours. Absence compares like an
entry, and selecting absence deletes the name. This is three-way ours-wins with
one base; multiple disagreeing bases conservatively keep ours.

With `strict`, divergence requires exactly one genuine LCA. Identical edits and
one-sided changes, including deletion, apply. Differing edits to the same name
reject. Unrelated histories and multiple genuine LCAs also reject. No-op and
fast-forward do not require a single base.

## Bounds and diagnostics

The private M05 commit-graph scratch helper is shared independently of the
public single-root history cursor. DFS state, pending tasks, ancestor masks,
non-lowest-base marks and per-name Tree selection state are disk-backed, in a
new private system-temporary directory outside the repository. Caches and scan
rows are fixed-size. An encoded merged Tree and copied result-parent array are
bounded by the record ceiling; a plan's base array has at most 256 IDs.

- 16,777,216 distinct commits, traversed parent edges, active depth, pending tasks
  and distinct indexed Tree names.
- 1 TiB total distinct visited commit bytes.
- 16 MiB per required record and encoded merged Tree.
- 256 genuine base IDs, in deterministic ID order.
- Scratch map: 8 GiB on 64-bit POSIX; 256 MiB on Windows/32-bit. No fallback or
  automatic growth. This is virtual capacity, not promised resident memory.

Exceeding an explicit ceiling returns `DML_SERVICE_INVALID_BOUNDS`; no truncated
success is returned. Allocation and scratch failures return
`DML_SERVICE_RESOURCE_ERROR`, preserving `DML_OUT_OF_MEMORY`, `DML_MAP_FULL` or
`DML_STORAGE_ERROR` as applicable. Missing, malformed, oversized or cyclic
required history returns `DML_SERVICE_INTEGRITY_ERROR`, preserving the core
cause. A stale guard returns `DML_SERVICE_CONFLICT` with `DML_INVALID_STATE`.
Fast-forward-only or strict policy rejection returns
`DML_SERVICE_UNSUPPORTED_PROFILE`, stage `merge.policy`, without a core failure.
Other core failures retain their exact core status under `DML_SERVICE_CORE_ERROR`.
`dml_status` remains unchanged.

All scratch handles close on success or failure; cleanup removes only owned
artifacts. A cleanup failure is a resource failure after otherwise successful
analysis, or a secondary diagnostic preserving the first operation failure.
Fault-injection and reduced-ceiling controls exist only in test builds.

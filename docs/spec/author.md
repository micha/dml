# Native porcelain authoring

## Authority boundary

This document owns frozen native datum and staged-node plans, captured authoring
bases, dependency writes, WIP append/retention, exact porcelain profile
construction, and canonical porcelain Error payload construction/inspection.
[Records](records.md) own generic encoders and ERROR datum validity;
[native profiles](profile.md) own recognition, selection and provenance;
[Python APIs](python.md) own host conversion, wrappers, context managers and the
current finalize/promote/abort/error-retention workflow. Native WIP operations
neither finalize a DAG nor publish its result to a head.

The installed [`dml/author.h`](../../include/dml/author.h) is part of the single
`libdml` archive. It introduces no record kinds, LMDB keys or Python dependency.
Errors use `dml_service_code` and preserve the separate low-level `dml_status`
cause, native detail and stage.

## Frozen datum plans

`dml_author_plan_create(values, count, root, out, error)` is pure: it opens no
transaction and borrows inputs only during the call. Typed indexed operands are:

- scalar `dml_datum_input` values, restricted to NULL through URI;
- already-stored datum IDs;
- LIST/SET child indices and alternating MAP key/value indices;
- canonical Error diagnostics with optional cause/context indices;
- raw ERROR targeting any datum operand.

Indices may refer forward or backward. Every operand must be reachable from the
root. Native iterative traversal rejects cycles, invalid indices, malformed
scalars, odd MAP operand counts, duplicate canonical SET members/MAP keys, and
non-ERROR cause/context targets. External datum IDs are resolved and checked by
write, not by pure plan creation. Distinct datum kinds remain distinct even when
host values compare equal. Native encoders alone determine canonical bytes,
unordered-member ordering and content IDs; repeated records are deduplicated.

A successful plan owns immutable dependency-first copied datum rows and the
input-index-to-ID mapping. Getters borrow the plan, never a transaction or LMDB
page. `dml_author_plan_free` releases it. Packed bytes for external IDs are empty
unless that datum was also constructed in the plan.

`dml_author_plan_write(writer, plan, out, error)` checks external typed closures
and writes the constructed rows in dependency order. The returned ID is a copied
value. Reusing a plan neither refreshes external IDs nor creates a retention root.

## Exact profile construction

`dml_author_profile_build` takes the explicit caller writer, a
`dml_profile_role`, literal/error node kind, terminal datum ID and ordered source
Node IDs. It returns copied `node_id` and `dag_id` values. Native code constructs
the role/value nodes, exact binding names, envelope DAG and sub-DAG Node, then
checks the result with the same exact recognizer used by read-only queries.

- LIST/SET sources are semantic member order; MAP sources alternate key/item.
- Projection and map-key sources are the container and selector.
- WIP sources are caller-ordered pins. The value is NULL or an ERROR datum with
  the corresponding literal/error node kind.

Sources and terminal targets must satisfy the exact
[profile consistency rules](profile.md#exact-v1-roles). A mismatched value or
source rejects; no approximate role is authored. `dml_profile_role_name` and
`dml_author_profile_source_name` expose native-owned role/edge names to adapters.
This low-level profile builder does not choose pins or publish refs; captured
WIP operations below own that policy.

## Frozen staged-node plans

`dml_author_nodes_plan_create` copies a reachable indexed provenance graph and
its supplied frozen datum plans. A row identifies an existing Node, a complete
DAG boundary, a literal/error datum target, or an exact profile with source-row
indices. Forward references are allowed; cycles, unreachable rows, invalid
profile operands and excessive depth reject. Existing DAGs become `NODE_SUBDAG`
edges, preserving their complete boundary rather than flattening their root.
Input arrays and datum plans may be destroyed immediately after creation.

`dml_author_nodes_write` writes copied datum dependencies and nodes through the
caller writer. It checks external typed closures, rejects unfinished WIP roots,
and validates authored profiles. It returns an owning `dml_author_nodes_result`
with IDs in input-row order and a copied root. Free it with
`dml_author_nodes_result_free`; free the plan with `dml_author_nodes_plan_free`.
This dependency-only operation does not publish refs or select a captured base.

## Captured WIP append and retention

`dml_author_capture_create(snapshot, head, base, dag, index, out, error)` validates
names, the original expected head and an absent index before accessing the base.
It copies the full base Tree, ref names and expectations into an immutable,
repository-instance-bound capture. No transaction or LMDB page survives the call.
The input snapshot may be read-only; creation does not mutate the repository.
A capture may outlive repository close, but cannot be used in a different or
reopened repository instance, even when object IDs match.

`dml_author_wip_start` creates the initial indexed snapshot.
`dml_author_wip_append` accepts a frozen staged-node plan and an optional binding
name. Each operation first checks the original head expectation and current
captured index expectation, before dependency access or mutation. Malformed
stored guard values reject as integrity errors; well-formed moved/deleted guards
reject as conflicts. Operations never refresh a guard, adopt a moved head or
retry. An ordinary append therefore rejects after a rival head publication.

Append writes dependencies, unions **every** staged Node identity into the
capture's retained pins, optionally replaces one current binding, writes the WIP
snapshot and conditionally updates its index in the same caller writer.
Anonymous and overwritten nodes remain pinned. Bindings are initially empty,
even when replacing an existing DAG. WIP envelopes use the exact ordinary
porcelain profile, not a new native object kind. Every WIP Commit has exactly one
parent, the original captured base; its Tree preserves every captured sibling
DAG identity and replaces only the selected entry. Earlier WIP snapshots are not
parents and can be collected once no longer referenced.

Start/append return a **new** immutable capture; the old capture never changes.
The successor is provisional until caller commit. On abort or commit failure,
callers discard it and retain the original capture. Getters borrow copied base,
WIP, binding and pin storage until `dml_author_capture_free`. Neither operation
starts a writer, commits it, calls host code or changes a head. Finalization,
promotion, abort and explicit stale-exit error retention remain separate host
lifecycle operations; their behavior is not inferred from WIP append.

## Canonical porcelain Error

Generic native ERROR validity remains a reference to any single datum. The
porcelain schema is a separate native service: its payload is a MAP with STRING
keys `type`, `message`, `traceback` and STRING values, plus optional `cause` and
`context` values of datum kind ERROR. Absent chains are omitted. Diagnostics use
the ordinary native STRING canonicalization. An ERROR datum is not itself
`NODE_ERROR` failure control flow.

`dml_author_error_inspect` accepts copied datum rows and an ERROR ID. It validates
the identities and packed validity of the rows it consumes; use
`dml_profile_datums` when a complete checked stored closure is required. An exact
schema returns owned diagnostic buffers and copied optional chain IDs. A valid
noncanonical payload succeeds with `canonical=false`; missing or damaged
consumed dependencies reject instead of falling back. Destroy results with
`dml_author_error_result_free`.

## Ownership, failures and bounds

All outputs must start completely empty; plan/capture outputs are NULL,
ID/profile/node outputs are zeroed, and Error results are zeroed. Outputs and optional error
storage must not alias inputs, plan storage or transaction/repository state.
Rejected calls preserve their output contents; initially empty outputs therefore
remain empty on failure. Copied IDs/metadata and owned buffers survive
transaction and repository close.

Write services require an unpoisoned caller-owned writer. They never start a
nested writer, commit, call host code or retain a writer. Every failure on a
valid writer, including validation/allocation/write failure, poisons it; caller
abort or rejected commit rolls back all provisional rows. A successful result is
not durable until caller commit. Pure plan/inspection failures have no repository
side effects.

Installed ceilings are 1,048,576 input/constructed values, 4,194,304 member
references, nesting depth 4,096, total constructed packed bytes 256 MiB and one
record 16 MiB. Staged provenance uses the same node/member/depth ceilings;
retained pins are limited to 4,194,304 IDs and current bindings to 1,048,576.
Copied datum rows, topology and retained identities have checked byte budgets.
Generated Error payload records count toward construction limits.
Arithmetic and output sizing are checked before unbounded allocation. Source
closure checking also uses the [native profile bounds](profile.md#integrity-errors-and-bounds).
Reduced limits and allocation/write fault hooks exist only in separate test
subjects, not installed `libdml`.

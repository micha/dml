# Native porcelain profile inspection

## Authority boundary

This document is authoritative for exact porcelain role recognition, root
resolution, collection selection, provenance queries and their native ownership
and resource contracts. [Python porcelain](python.md#read-only-graph-values)
owns host values, wrappers and authoring. [Objects](objects.md) owns unchanged
native records; these roles are application conventions, not record kinds.

## Read-only service

`include/dml/profile.h` is installed with the single `libdml` archive and public
`dml.pc`. Transaction queries require a caller-owned **read** transaction. They
never begin a repository writer, pin objects, mutate refs or evaluate a DAG.
Results copy all returned bytes, names and identities and survive transaction
and repository close. Copies are observations, not retention roots.

- `dml_profile_recognize` checks one DAG's exact operation shape.
- `dml_profile_resolve` follows NODE/SUBDAG roots to a terminal datum.
- `dml_profile_operation` finds the first exact operation along nested roots.
- `dml_profile_select` selects from packed LIST/SET/MULTISET/MAP datums without storage.
- `dml_profile_provenance` follows exact collection/projection/insertion edges to
  a selected source association. Its `node_id` retains that binding's complete native Node,
  including a user SUBDAG with unselected bindings; `node_kind` and `datum_id`
  describe the resolved terminal value.
- `dml_profile_members` resolves all member-source associations in one checked
  snapshot, in canonical datum order; MAP output alternates key/item. MULTISET
  repetitions retain their full source Node IDs and terminal node kinds. Zero
  ID/kind means no exact association. Scalar or incomplete roots reject with
  `unsupported_profile`, rather than returning a partial collection.
- `dml_profile_datums` copies a complete datum closure in dependency-first order.

Results start completely zeroed and remain unchanged on failure. Null, dirty or
aliased output storage rejects with `invalid_argument`. Inputs, transaction and
repository state, outputs and optional error storage are separate; only the two
immutable packed inputs to `dml_profile_select` may overlap. Free results with
`dml_profile_result_free`, `dml_profile_sources_free` or
`dml_profile_datum_graph_free`; each accepts null and zeroes its result. Selections contain only copied values and require no free.

The independent result classification is:

| Classification | Meaning |
| --- | --- |
| `ordinary` | Valid native data without an exact recognized operation; provenance with no exact source also returns an empty ordinary result. |
| `incomplete` | An exact WIP root/envelope, including through aliases, or an otherwise exact operation whose required member/source/selector is WIP. No packed terminal datum is returned. |
| `valid` | Exact complete collection/projection/insertion operation. |
| `failed` | The resolved source/root is `NODE_ERROR`, independently of role recognition. |

A literal `DATUM_ERROR` is successful data, not `failed`. A collection may embed
a failed member's ERROR datum as ordinary data while its member edge retains the
failed source association. Provenance selection reports that source as `failed`;
a literal Error with the same datum identity remains successful. The service
does not validate or construct the Python canonical Error payload schema.

## Exact v1 roles

Every collection/projection/insertion operation has a literal STRING `role`
binding and a `value` binding identical to its root Node. Additional bindings are exactly:

| Role STRING | Additional bindings |
| --- | --- |
| `dml-porcelain-list-v1`, `dml-porcelain-set-v1`, `dml-porcelain-multiset-v1` | `member.0` through `member.N-1` |
| `dml-porcelain-map-v1` | `key.0`/`item.0` through `key.N-1`/`item.N-1` |
| `dml-porcelain-list-get-v1` | `container`, `index` |
| `dml-porcelain-set-get-v1` | `container`, `key` |
| `dml-porcelain-multiset-get-v1` | `container`, `occurrence` |
| `dml-porcelain-map-get-v1` | `container`, `key` |
| `dml-porcelain-map-key-v1` | `container`, `key` |
| `dml-porcelain-map-insert-v1` | `container`, `key`, `item` |

Collection roots are literal Nodes of the matching datum kind/cardinality.
Every resolved member datum ID agrees with the root's members. LIST order is
exact; SET/MAP field indices may be permuted but must cover every canonical
member/pair exactly once. Projection roots are literal or error Nodes whose
datum ID equals the exact selection from the resolved container. LIST selectors
are I64, including negative indices; SET selectors identify a member; MAP
selectors identify a key. Map-key returns that key, not its mapped value.

MULTISET construction edges MUST be nondecreasing by full source Node ID, retaining
repeated identical edges. Their resolved datum IDs, sorted independently with
repetition, MUST equal the result's complete datum membership. Construction-edge
positions are not result-datum positions. Permutations share expression identity;
replacing one equal-valued source by another changes expression identity even
though datum identity is unchanged.

The private MULTISET projection takes an exact nonnegative I64 `occurrence`
ordinal in canonical traversal: datum ID first, then full source Node ID for
same-datum ties, repeating identical edges. It is neither LIST indexing nor SET
lookup; negative ordinals reject. Provenance preserves that occurrence's exact
source, including through aliases and nested projections. A literal MULTISET has
no member-source association. As with the other projections, result-root kind and
selected-source kind are separate observations; provenance distinguishes a failed
source from successful literal ERROR data with the same datum. The complete
container and selector remain real dependencies.

Map-insert has a literal MAP root and a successful MAP `container`. Its key is
absent from the original MAP by canonical datum identity; the result contains
exactly the original pairs plus that key and the resolved `item` datum. Failed
key/item Nodes embed their ERROR datum as data while retaining their failed
source associations. Provenance follows the inserted `key`/`item` association
for the new pair and the original container for old pairs, including through
nested projections and insertion chains. The entire container Node remains a
real dependency, even when its MAP is empty. Existing role enum values are
unchanged; `DML_PROFILE_MAP_INSERT` follows `DML_PROFILE_WIP`.

`dml-porcelain-wip-v1` identifies an exact retention envelope with `role`, `value`
and contiguous `pin.0` through `pin.N-1` bindings. Its root is a literal NULL or
an error Node. A DAG whose root is a SUBDAG of that envelope is also incomplete.
Root traversal detects envelopes through ordinary aliases.

Unknown roles, extra/missing fields, mistyped roles, noncontiguous indices,
duplicate or inconsistent member identities, mismatched selected values and
inconsistent insertion results are ordinary user DAGs. For MULTISET, repeated
members are valid; incorrect multiplicity, noncanonical source-edge order and
invalid occurrence selectors are near matches, not recognized profiles. Names are not reserved.
Recognition does not relax native
integrity checks for ordinary or near-match DAGs.

## Integrity, errors and bounds

Every transaction query checks the entire required typed dependency closure,
including unused bindings, before returning a successful observation. Malformed
records, content-ID mismatches, cycles, missing dependencies and error Nodes
whose target is not an ERROR datum are `integrity_error`. A missing initial
object is `not_found`. The exact low-level cause is retained in
`dml_service_error`; `dml_status` has no profile-specific additions.

Pure selection validates both complete packed records. Unsupported collection or
selector kinds return `unsupported_profile`; absent SET/MAP keys return
`not_found`; out-of-range LIST indices and negative/out-of-range MULTISET
occurrence ordinals return `invalid_bounds`. No partial
selection is returned. Malformed records remain integrity errors.

Each query is nonrecursive and bounded by 1,048,576 unique typed objects,
4,194,304 dependency edges, 4,096 active dependency frames, 256 MiB checked packed
bytes and 16 MiB per record. Root/recognition/provenance work has a separate
4,194,304-step ceiling; at most 4,096 pending provenance selectors are resident.
Exceeding a ceiling returns `invalid_bounds`, never truncated success.

The private policy-free checked DAG helper stores typed IDs, active/done state,
DFS frames and dependency order in fresh private LMDB scratch, with a fixed
resident row cache. Profile queries also keep binding-name, recognized-role and
canonical-member association indices in this same bounded scratch. Binding
lookup indexes each DAG in one sequential pass instead of rescanning packed
bindings for each search. Each recognized MULTISET's datum/source ordering is
computed once per query, including a complete `dml_profile_members` batch. These
indices are discarded before return and never prove validity across operations.
The batch shares the query's closure and root/provenance step ceilings.
It reuses the [native scratch lifecycle](history.md#resource-and-temporary-storage-bounds)
and its 8 GiB virtual map ceiling on 64-bit POSIX, 256 MiB on Windows/32-bit,
without automatic growth. Scratch/allocation failures return `resource_error`,
release owned temporary resources and leave outputs empty; cleanup diagnostics
never replace an earlier operation error. Fault and reduced-budget seams exist
only in separate test objects, not installed `libdml`. Porcelain role policy is
separate from future builtin recognition.

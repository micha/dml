# Python porcelain Spike 1 milestone progress

Status: Milestones 1–4 implementation and cumulative handoff. M1–M3 sections
preserve historical, milestone-scoped evidence; final Spike 1 scope, acceptance
audit and fresh M4 evidence are recorded in the M4 sections below.

## Authority boundary

This document owns milestone scope, implementation seams, evidence and
continuation notes. [Python APIs](spec/python.md#local-python-porcelain) owns the
implemented contract. The [original handoff](python-porcelain-spike1-handoff.md)
and [API sketch](python-porcelain-sketch.md) remain non-normative target plans.

## Milestone 1 scope

Implemented repository foundations only:

- Repository open/close/context lifetime and new-environment default-branch
  bootstrap, with an explicit ref-less option and no default-ref resurrection.
- Local heads mapping: create-only assignment, lookup, enumeration and atomic
  read/expected-delete `del`/`pop`; pinned `Head.delete()` rejects a moved tip.
- Immutable `Commit` IDs/parents and read-only Tree mapping, plus pinned `Head`
  snapshot delegation.
- Typed porcelain/native errors preserving native status, code and detail.
- Minimal committed `Node.value`/`Node.dag` and read-only `Dag` binding mappings,
  sufficient to inspect snapshots authored through native plumbing. Native
  datums decode to ordinary Python values, with `Uri` distinguishing URI text.

M1 does not install `Head.dag`, `Head.merge`, DAG-entry deletion, `DagBuilder`,
`Map`, `Set`, a datum authoring encoder, Node collection indexing/iteration or
collection/projection provenance profiles. No placeholder methods promise those
features. No C core, native binding, existing builtin/calls/remotes/CLI behavior
or LMDB storage format was changed.

## M1 continuation interfaces (historical)

This section preserves the M1 seam snapshot; M2 changes are recorded below.
Public interfaces and lifetime rules are owned by the
[as-built contract](spec/python.md#local-python-porcelain). Important seams:

- `open(path, *, create=False, default_branch="main", map_size=0)` and
  `Repository(...)` have the same arguments; callers explicitly close or use
  a context manager. `repo.refs.heads` is the sole porcelain ref namespace.
- `Head.id` and `Commit.id` are immutable 16-byte `bytes`, not hex strings.
  `Head.name` is a `str`; `Head.commit` is a `Commit`, and both types' `parents`
  properties return ordered tuples of `Commit` wrappers. A new lookup obtains
  a fresh pinned handle; reads never refresh old handles.
- `Node` equality/hashing uses Python identity. `.value` rereads native storage,
  produces fresh containers and does not retain a cache or GC pin.
- `Uri` is a frozen standalone value type with canonical `.text` and `str()`.

Private integration points are not separate supported public APIs:

- `Repository._handle` is the native handle; `_ensure_open()` guards lifetime.
- `Repository._transaction(write=False)` owns one short native transaction,
  aborts reads/errors, commits successful writes and translates `core.Error`.
- `Commit._tree(tx)` copies the selected Tree into `dict[str, dag_id]`.
- `Head._guard(tx)` compares the saved tip with storage and raises
  `ConflictError`; M1 uses it only for `Head.delete()`.
- `Node._from_dag(repo, dag_id)` retains the whole Tree-selected DAG boundary,
  including named bindings, rather than flattening its root literal.
- `_porcelain_datums` contains only native read/decode helpers and `Uri`;
  `_porcelain_nodes` contains only committed views. There is no staging or
  writer callback seam in M1. Every new top-level runtime module is registered
  in `python/daggerml/meson.build`; public exports live in `__init__.py`.

## Preserved full draft

The earlier full Spike 1 draft is preserved, pushed and **unmerged** on
[`wip/python-porcelain-spike1-full`](https://github.com/micha/dml/tree/wip/python-porcelain-spike1-full)
at commit
[`faa82de085c83a5023b4b62f68e23d6f03cf9373`](https://github.com/micha/dml/commit/faa82de085c83a5023b4b62f68e23d6f03cf9373).
It is not in M1's branch history. It includes authoring, strict datum encoding,
collection/projection provenance, bounded iterative merge and the full handoff
acceptance flow. Its local 68-suite gate and installed-wheel checks passed before
rescoping, but those results are reusable investigation evidence, **not M1
validation** or approval to merge that larger implementation wholesale.

## M1 validation

- `tests/test_porcelain.py`: 9 stdlib unittest cases for lifecycle/bootstrap,
  ref mapping/create/delete/pop, stale-delete CAS, pinned metadata and native
  snapshot readback, input guards and typed diagnostics.
- `tests/test_porcelain_nodes.py`: 6 stdlib unittest cases using native-authored
  fixtures for Node/Dag mappings, decoded native values, fresh containers,
  lossy SET/MAP refusal, URI/float canonicalization, close/GC lifetime, no
  read-side writes and iterative reads deeper than Python's recursion limit.
- Both suites are registered under Meson's `quint_tests` gate. Packaging repeats
  them and `tests/porcelain_foundations_smoke.py` against an isolated core-only
  installed wheel. This smoke is scoped to M1, not the full handoff snippet.
- Fresh M1 final gate: `nix develop .#quint -c ./scripts/check.sh --quint`
  passed **68/68 Meson suites, zero failures**, including the 15 M1 unittest
  cases. Native sources remained unchanged.
- Fresh installed-wheel gate: under `nix develop .#quint`, ran a pip-enabled
  Python 3.13 venv's `python -B tests/check_packaging.py --log-dir
  build/porcelain-m1-packaging-logs`; packaging passed, including the isolated
  installed M1 foundations smoke and all **9 + 6** unittest cases. Wheel audit
  retained zero runtime dependencies for daggerml. The existing S3 loopback
  reported 28/28 checks for each target arrangement; no real AWS/IAM/TLS check
  was run.
- Both teammates independently reviewed the other's implementation and reran
  all 15 focused tests. The reader, native multi-parent metadata fixture,
  installed smoke and documentation were cross-checked after rescoping.
  Markdown links/anchors and `git diff --check` passed.
- Runtime/test/build inputs were frozen for these runs: SHA-256 of their sorted
  per-file SHA-256 manifest is
  `236c85b3503d19fd14bfac52c69fc2e91f501b3b9f6e82f06f399e7f6782fcf5`.
  Only this document's evidence text changed afterward. Current-run logs are
  `/tmp/porcelain-m1-quint.log`, `/tmp/porcelain-m1-packaging.log`, Meson's
  `build/core-check-quint/meson-logs/` and
  `build/porcelain-m1-packaging-logs/`; build paths are disposable.

## M1 delivery identity

Implementation: [`e359f44bb69220d5cf4fd7d67cd4f1d274198d63`](https://github.com/micha/dml/commit/e359f44bb69220d5cf4fd7d67cd4f1d274198d63).
Delivery PR: [#95](https://github.com/micha/dml/pull/95).
Hosted check outcomes and merge identity are recorded by that PR; this handoff
does not assert a green or merged state.

## M1 boundaries and risks (historical)

- Native thread ownership, one-active-transaction and one-open-handle-per-physical
  repository restrictions still apply. There are no retries or generation/ABA
  guards. Bootstrap follows a pre-open `data.mdb` absence check plus the initial
  write-snapshot emptiness check; it does not claim a filesystem creation lock.
- A ref list/lookup is an observation, not an integrity scan. Native GC may
  invalidate detached Commit/Node/Dag views; Python wrappers do not pin objects.
- Python cannot represent every valid native SET/MAP losslessly. M1 raises
  `ValueError` rather than dropping entries; lossless Node-level collection
  traversal belongs to a later milestone. Native `core` remains available.
- Validation here is local Linux evidence, not a fresh macOS/Windows CI result,
  exhaustive concurrency proof or external-service interoperability result.
- Packaging generates `adapters/dml-remote-s3/dml_remote_s3.egg-info/`; it is
  setuptools build metadata, not source, and must remain outside the Git change.

## Milestone 2 scope and continuation interfaces

M2 adds literal DAG authoring and the exact ten-datum input mapping. The
[authoring contract](spec/python.md#literal-dag-authoring) and
[datum contract](spec/python.md#exact-literal-datum-input) own the behavior:

- `Head.dag(name)` returns a single-use `DagBuilder`. Entry pins the parent;
  assignment/`put` validates and freezes input immediately, and explicit
  `commit(result)` publishes in one short transaction with stale-head CAS.
  Uncommitted exit silently aborts. Successful publication advances only its
  Head in place, preserves other Tree entries and promotes written staged Nodes.
- Named binding reassignment and anonymous Nodes preserve immutable earlier
  Nodes when still reachable. Direct Node binding/put returns the exact wrapper;
  committed literal IDs are reused, and Tree-selected DAGs use a native SUBDAG
  wrapper retaining the whole original boundary. No `Node.value` flattening.
- `del head[name]` publishes a CAS-guarded single-parent child Commit.
- Exact scalar/container encoding, frozen `Uri`, `Map(pairs)` and `Set(items)`
  cover all ten datum kinds, canonical duplicate rejection and fresh decoding.
  Explicit wrappers support Python-colliding and unhashable keys/members;
  `.value` still refuses lossy projections.
- Mixed Node collections reject explicitly. Node indexing, iteration, `items`,
  unpacking and collection/index provenance are not installed, nor is merge.
  No native core/binding, builtin/calls/remotes/CLI or storage-format changes.

Private seams for M3 (not supported public APIs):

- `_porcelain_datums._encode(value)` returns an immutable staged `_Datum` graph;
  `_write_datum(tx, datum, cache)` publishes dependency-first using native IDs.
  `_Key` provides canonical structural duplicate/cache identity only; its
  process-dependent ordering never defines native storage order or identity.
- `_porcelain_nodes.Node._staged(builder, datum)` holds `_owner` and `_datum`;
  `_check()` enforces repository/active-owner lifetime. After successful native
  commit, written staged wrappers gain `_id` and clear owner/datum, so reads
  resume M1's uncached native behavior. Aborted/unwritten wrappers remain invalid
  after owner exit. No ambient active-builder context or provenance roles exist.
- `_porcelain_builder` owns the authoring context and direct-node writer.
  `Head._publish_dag(name, base, writer)` guards the saved parent, writes the
  updated snapshot and advances the Head only after transaction success. The
  callback is private, operates only on already staged data, and is not a public
  user callback facility. A failed publication leaves the context active until
  exit; no implicit retries occur.

The full draft remains **unmerged**, at the exact pointer recorded above.
Selected datum validation patterns were freshly reviewed and adapted; no whole
merge/cherry-pick or inherited validation evidence was used.

## M2 validation

- Fresh final gate: `nix develop .#quint -c ./scripts/check.sh --quint` passed
  **70/70 Meson suites, zero failures**, including all **37** porcelain unittest
  cases (9 foundations + 6 reader + 12 authoring + 10 datum). Authoring checks
  cover CAS interleavings, same-Head nesting, deleted refs, exact native aliases,
  silent abort, single-use/sealing, and actual missing-target/map-full rollback.
  Datum checks include all ten kinds, strict types, 1300-deep input, canonical
  duplicates, 50-wide collections and Python-colliding/unhashable native data.
- Fresh installed-wheel gate: `nix develop .#quint -c
  /tmp/dml-porcelain-tools.gXpies/bin/python -B tests/check_packaging.py
  --log-dir build/porcelain-m2-packaging-logs` passed using a pip-enabled Python
  3.13 venv. Both wheel audits passed; daggerml retains zero runtime dependencies.
  The isolated core-only installed wheel passed both M1/M2 smokes and all four
  suites (**37 cases**). Existing S3 loopback checks passed 28/28 for each target
  arrangement; external S3/AWS/IAM/TLS was not run. Existing opaque repository
  fixtures explicitly skip native divergence authority; those skips are not new
  M2 evidence and are not counted as passing checks.
- Both teammates independently reviewed the other's runtime/tests, reran all
  37 focused cases and both smokes, and agreed on the result. The second reviewer
  checked 241 repository-local Markdown links/anchors in the five changed docs;
  `git diff --check` passed. The owning contract, packaging integration and exact
  scope exclusions were cross-checked against sources and tests.
- M2 reuses the native transaction/ref ordering rather than adding native
  concurrency behavior; the focused interleavings are finite local checks, not
  an exhaustive concurrency proof. No new TLC model was used. Expanded
  collection/projection retention remains M3; graph merge remains M4.
- Final source identity was frozen before the gates, with no shared build race.
  SHA-256 of the sorted per-file source SHA-256 manifest (excluding only this
  progress/evidence document) is
  `c51081d83d74e384fd82fa3bebb5208d599855b700e1dc864c290fd22cfdaed6`.
  All manifest entries were rechecked unchanged after packaging; only this
  evidence text changes afterward. Logs: `/tmp/porcelain-m2-quint.log`,
  `/tmp/porcelain-m2-packaging.log`, `build/core-check-quint/meson-logs/`, and
  `build/porcelain-m2-packaging-logs/` (build outputs are disposable).
- Native sources/headers/binding, existing builtin/calls/remotes/CLI modules and
  the LMDB diagram are unchanged. Work started from `origin/master` at
  `52deb5347693e63c1891e757fb3201d2559ed763`; pre-existing local `master`, the M1
  branch and the unmerged full draft were preserved.

## M2 delivery identity

Implementation: [`21080161f4ec08ff0f0501ce1c2bed2fa4023a64`](https://github.com/micha/dml/commit/21080161f4ec08ff0f0501ce1c2bed2fa4023a64).
Delivery PR: [#96](https://github.com/micha/dml/pull/96).
Hosted check outcomes and actual merge identity are recorded by that PR; they
are not inferred from the local gates above.

## M2 next-milestone handoff (historical)

Use a fresh team/PR, starting from the merged M2 interfaces. Inspect the preserved
full draft selectively, not by whole merge/cherry-pick. Agree collection/index
profiles and active-builder projection ownership before implementation; add
lossless Node indexing/iteration/items/unpacking and mixed Node collections with
real native member/source edges, including unhashable and Python-colliding data.
Check native profile recognition, cross-branch/deleted-source retention, GC and
wide collections independently against installed consumers. Do not flatten Nodes
or import draft evidence. Merge graph/topology/three-way behavior belongs to M4.
Record actual scope, risks and fresh gate results here, preserving M1/M2 evidence.

## Milestone 3 scope and continuation interfaces

M3 adds mixed-Node collections, collection/index provenance and lossless Node
traversal. The [owning contract](spec/python.md#collection-and-projection-provenance)
defines the exact native profiles and lifetime rules:

- Pure literal input remains a literal Node. LIST/SET/MAP inputs with Nodes at
  any depth retain exact member/key/value Node edges in ordinary native SUBDAGs,
  including complete Tree-selected user boundaries. Reassignment and direct
  aliases retain immutable earlier inputs; duplicate canonical datums reject.
- LIST indexing/iteration, SET iteration and MAP lookup/iteration/keys/items work
  without decoding a lossy Python container. Explicit `Map`/`Set` support native
  unhashable and Python-colliding keys/members. `.value` continues to refuse
  cardinality loss. There is no sixteen-member cap.
- Active-builder projections retain the container and original I64 index or
  canonical key. SET member and MAP key projection roles are small clarifications
  of the handoff's lossless traversal requirement, not native format changes.
  Native profile recognition checks complete shape and native datum-ID agreement;
  partial lookalikes remain user DAGs. Tree-selected `.dag` boundaries never hide.
- The innermost entered active same-Repository builder owns projections. Nested
  contexts reject another builder's staged inputs; a sealed inner context shadows
  its outer until exit. Read-only projections outside eligible builders write
  nothing and retain their source if later consumed. They do not pin GC lifetime.
- Publication remains the M2 short, CAS-guarded transaction. Traversal/staging do
  not keep native transactions open. No C core/binding, builtin/calls/remotes/CLI,
  runtime dependency, storage schema or LMDB diagram changes were made.

Private M4 integration seams (not supported public APIs):

- `_porcelain_datums._freeze(value, scalar, collection)` shares iterative exact-type
  input traversal between literal and Node-aware staging; `_read_datum` now also
  copies canonical structural keys for comparisons without Python equality.
- `Node._data()` supplies a canonical immutable datum graph. Native views reread
  storage; ownerless projection descriptions revalidate source/selector lifetime.
  `Node._op` is `(role_string, tuple[(binding_name, Node)])` until publication.
- `_porcelain_profiles` owns role constants and strict native recognition; it
  compares resolved native datum IDs, not decoded Python values.
- `DagBuilder._adopt` checks eligible ownership across the entire synthetic graph
  and refreshes read-only descriptions before publication. The iterative writer
  uses frozen snapshots inside the write transaction, validates native sources,
  writes every real edge, and promotes only this builder's written staged Nodes
  after transaction success. `_ACTIVE_BUILDER` is a context-local top-context
  selection, not a transaction, scheduler, cross-thread permission or GC pin.

## M3 validation and delivery

- Fresh final gate: `nix develop .#quint -c ./scripts/check.sh --quint`
  passed **71/71 Meson suites, zero failures**, including **54** porcelain cases
  (9 foundations + 6 readers + 12 authoring + 10 datum + 17 collections).
  M3 checks inspect real native edges, exact valid/invalid native-authored profiles,
  65-member LIST/SET/MAPs, 1301-deep mixed publication and read-only projections,
  immutable aliases/reassignment, canonical Node datum duplicates, nested owners,
  abort/seal/close/GC lifetime, and cross-branch source/key/value boundary retention
  after source-ref deletion. All integrity damage counters are zero in those checks.
- Fresh installed-wheel gate: `nix develop .#quint -c
  /tmp/dml-porcelain-tools.gXpies/bin/python -B tests/check_packaging.py --log-dir
  build/porcelain-m3-packaging-logs` passed with the pip-enabled Python 3.13 venv.
  Both wheel audits passed; daggerml has zero runtime dependencies. The isolated
  core-only wheel passed all **54** cases and all three smokes, including the
  handoff acceptance flow without deferred merge, wide collections and native
  GC/integrity. Existing S3 loopback checks passed 28/28 per target arrangement;
  no external AWS/IAM/TLS check was run. Existing opaque-fixture ancestry skips
  are not counted as passing checks.
- Both teammates independently cross-reviewed the other's runtime/tests, exact
  profiles, lifetime semantics, packaging and documentation, reran all 54 focused
  cases and three smokes, and rechecked substantive fixes. Review found and fixed
  recursive ownerless projection reads; the final deep regression uses iterative
  reads. The independent Markdown check accepted 244 local links/anchors in five
  changed docs; `git diff --check` passed.
- No new transactional ordering or native concurrency mechanism was introduced;
  M3 reuses the M2 CAS/publication seam. No new TLC model was used. These are finite
  local checks, not exhaustive concurrency or external-service proofs. Large
  in-memory graphs can still require substantial copying; this is not a performance
  or streaming guarantee. Native thread/open-handle rules and non-pinning GC
  lifetimes remain unchanged. M4 graph merge is not installed.
- Source was frozen before both gates. SHA-256 of the canonical sorted
  path-to-SHA-256 manifest (371 source files, excluding only this progress document)
  is `cd7432c5adea41f66f6d184d6750438ed5d763c38f5071ccf175da7e70dd9b97`.
  Every entry was rechecked unchanged after packaging; only this evidence document
  changes afterward. Logs: `/tmp/porcelain-m3-quint.log`,
  `/tmp/porcelain-m3-packaging.log`, `build/core-check-quint/meson-logs/`, and
  `build/porcelain-m3-packaging-logs/` (build outputs are disposable).
  An earlier full-gate invocation was externally stopped at the caller's 200-second
  tool limit; the complete fresh rerun above passed. An initial peer command had
  `PYTHONPATH` reset by Nix and ran zero tests; the corrected independent run above
  passed. Neither interrupted/empty invocation is counted as passing evidence.
- Work began from `origin/master` at
  `0980ae964218e7637d453b0529d210cfc9aba41f`. Local `master` at `2e4c6ff`,
  M1/M2 branches and the unmerged full draft were preserved. No whole-draft merge,
  cherry-pick or inherited validation evidence was used.

Implementation:
[`95a23428fe218091bef4e7e2ce92abfea2162c4d`](https://github.com/micha/dml/commit/95a23428fe218091bef4e7e2ce92abfea2162c4d).
Delivery PR: [#97](https://github.com/micha/dml/pull/97). Hosted checks and actual
merge identity are recorded by that PR; local results above do not imply hosted
success. The handoff-only delivery-link commit changes no frozen gate inputs.

## M3 next-milestone handoff (historical)

Use a fresh team/PR from the merged M3 interfaces. Implement bounded iterative
commit-graph traversal with cycle rejection; no-op/ancestor and fast-forward
merge; divergent `ff_only` rejection; unique-LCA three-way Tree merge with ordered
two-parent publication and stale-head CAS. Fail closed on unrelated histories,
multiple LCAs/criss-cross topology and conflicting same-name edits. Do not add
placeholder merge methods before that implementation. Recheck the complete
handoff acceptance flow, all earlier milestone lifetimes/profiles, independent
cross-review and fresh full/installed-wheel gates; then perform the final Spike 1
scope/contract audit. Spike 2 sync/tags and Spike 3 execution/maintenance remain
outside this next task. Preserve the unmerged full draft pointer and M1–M3 evidence;
selective inspection is not permission to merge the draft or inherit its results.

## Milestone 4 implementation

M4 installs `Head.merge(other, *, ff_only=False)` and `MergeConflictError`,
completing the local Spike 1 surface. The
[owning merge contract](spec/python.md#guarded-local-merge) defines pinned inputs,
all-path destination CAS, total union-closure bounds, native diagnostics, genuine
LCA selection, three-way Tree edits and atomic ordered-parent publication.

Private helpers in `_porcelain` are not public APIs: `_commit_graph` validates the
full union parent closure with iterative tri-color DFS; `_ancestor_ids` and
`_lowest_common_ancestors` use a constant number of bounded graph passes; the
common-parent frontier excludes non-lowest ancestors without distance ranking or
per-candidate traversal. `_merge_trees` compares exact DAG IDs/absence. Limits are
100,000 distinct commits and 1,000,000 parent edges, not a recursion-depth limit.
`Head._guard(..., graph=True)` distinguishes an unchanged damaged target from a
moved/deleted ref on exceptional native graph-validation errors when raw refs
remain readable; ordinary authoring and deletion retain their prior guards. Only successful native transaction commit
advances the Python Head, including fast-forward. No native mechanism changed.

## Final original Spike 1 acceptance audit

The [original handoff](python-porcelain-spike1-handoff.md#scope-of-spike-1) is the
scope target, not an as-built authority. This map covers every included area;
contracts remain owned by [Python APIs](spec/python.md#local-python-porcelain).
The exact full flow is retained in
[`porcelain_spike1_smoke.py`](../tests/porcelain_spike1_smoke.py), including
cross-branch unpacking and `main.merge(branch)`, without replacing it with a
milestone subset. Earlier checks remain active rather than inheriting old results.

| Original acceptance area | Implementation and fresh-check ownership |
| --- | --- |
| New/default/custom/ref-less repository; existing storage and deleted-main non-resurrection; close/context lifetime | `_porcelain.Repository`; `test_porcelain` lifecycle cases and foundations smoke |
| Heads mapping lookup/create-only/get/contains/keys/values/items/iteration/length; `del`/`pop` defaults; atomic expected deletion | `_porcelain.Heads`; `test_porcelain` refs cases |
| Pinned Head and immutable Commit IDs/ordered parents/Tree mapping; no Commit authoring or merge method | `_porcelain.Head`/`Commit`; foundations and merge metadata cases |
| Immediate named/anonymous authoring, immutable reassignment, exact direct aliases, Tree preservation and DAG-entry deletion | `_porcelain_builder`; authoring cases inspect native Node/DAG IDs and historical values |
| No transaction across user code; short CAS publication, no implicit commit, abort/seal/reentry/inactive/foreign ownership | Builder and publication seams; authoring/collections cases check native transactions, interleavings and lifetimes |
| Missing-target and map-full failure rollback; no Head advance or staged promotion before success | Real native authoring failures; merge native-update/transaction-failure cases |
| Node `.value` vs user `.dag`; read-only Dag mappings and absent `Dag.value`; identity hashing/equality | `_porcelain_nodes`; reader/authoring/collections cases and all smokes |
| Mixed Node LIST/SET/MAP members and selectors retain actual native edges, exact user boundaries and immutable earlier inputs | Builder/profiles; collections cases inspect native `NODE_SUBDAG`/member/container/key/index edges |
| Indexing, unpacking, iteration, keys/items and read-only projections; active nested ownership; no sixteen-item cap | Node/profile cases cover 65-member collections and deep iterative publication/projection chains |
| Cross-branch retention after source deletion/GC, without adding a history parent; integrity and no read-side writes | Authoring/collections retention cases, native reports and collections smoke; exact final flow checks ordered merge separately |
| All ten exact scalar/container kinds; strict types/I64 bounds; NFC/URI/float canonicalization; fresh containers | Datum and reader suites, native packed-record checks and installed authoring smoke |
| Canonical duplicate keys/members, including equivalent Node datums and unordered nested collections | Datum/collections duplicate cases, rejected before publication |
| Explicit `Map`/`Set`, unhashable or Python-colliding keys/members, loud `.value` refusal and lossless Node traversal | Datum/reader/collections cases, installed collections smoke |
| Typed native diagnostics plus stale-head `ConflictError` and merge-specific hierarchy | Error translation/guards; foundations and merge cases preserve status/code/detail |
| Equal/ancestor no-op, fast-forward, divergent `ff_only`, every one-sided/identical add/update/delete and conflicting edit pair | `test_porcelain_merge` native histories, both merge directions and complete 64-case Tree helper table |
| Unique genuine LCA vs distance ranking; unrelated/criss-cross rejection; complete closure/deep/shared/cyclic/bounded traversal | Merge native topology/deep/limit cases, explicitly synthetic cycle/damage fixtures and independent graph oracle |
| All-path destination staleness/deletion, source pinning, ordered parents and rollback/unchanged state on rejection | Merge CAS, source-ref, native fault and metadata cases; full installed acceptance smoke |
| Pure Python, zero runtime dependencies, top-level installed modules, public exports and legacy-module preservation | Meson registration, isolated installed suites/smokes, wheel audits and excluded-path Git diff |

## M4 design and independent review

Before runtime implementation, the
[finite merge design](../spec/porcelain_merge_design.qnt) passed TLC: **8,301
states generated, 8,297 distinct, depth 2, queue empty**. It covers all 64 acyclic
four-commit parent graphs, all 16 ordered tip pairs and ff-only/stale/fault bits;
a factored branch covers all 27 one-name Tree triples (absence/two DAG IDs).
Four deliberately incorrect controls produced expected invariant violations:
missing CAS, Tree overwrite, partial publication and treating all common ancestors
as lowest. A second reviewer independently reran safety and the mathematical
negative control with the same outcomes. Commands and assumptions are in
[the test guide](../tests/README.md#local-python-porcelain). This is finite design
evidence, not implementation replay, exhaustive concurrency, cycle/resource/native
codec proof, liveness or crash/ABA coverage.

Both teammates independently read the complete M1–M4 runtime, original scope and
owning contracts. Runtime and test/smoke/packaging/docs ownership were split and
cross-reviewed. Review strengthened the non-distance-minimal LCA fixture, added
explicit deleted fast-forward/divergent destinations, checked no-op ref-write
absence and fast-forward failure rollback, and distinguished moved-to-damaged
refs from damage in the unchanged pinned history. A separate fixed-point
implementation oracle checked all **25,600** five-vertex DAG/tip pairs and all **64** Tree triples
against runtime helpers. Final focused and full-gate outcomes follow below.

## M4 validation and delivery

- Fresh final gate: `nix develop .#quint -c ./scripts/check.sh --quint`
  passed **72/72 Meson suites, zero failures**, including all **78** porcelain
  cases (9 foundations + 6 readers + 12 authoring + 10 datum + 17 collections +
  24 merge). The 71-suite/54-case M3 baseline remains green; no old result was
  inherited. The final gate and packaging ran serially on frozen sources.
- Fresh installed-wheel gate: `nix develop .#quint -c
  /tmp/dml-porcelain-tools.gXpies/bin/python -B tests/check_packaging.py --log-dir
  build/porcelain-m4-packaging-logs` passed using a pip-enabled Python 3.13 venv.
  Both wheel audits passed; daggerml retains **zero runtime dependencies**.
  The isolated core-only wheel passed all **78 cases and four smokes**, including
  the exact original full acceptance flow with merge. Existing real-SDK S3
  loopback checks passed **28/28 for each target arrangement**; no real
  AWS/IAM/TLS check ran. Existing opaque-fixture ancestry skips are not counted
  as passing checks or new merge evidence.
- Both teammates independently reran all 78 focused cases and four smokes,
  reviewed the other's runtime/tests/docs/packaging, rechecked all substantive
  fixes and agreed the original included Spike 1 scope has no unresolved gap.
  Both independent Markdown checks accepted **255 repository-local links/anchors
  across five changed docs**; `git diff --check` and excluded-path diffs passed.
- Before runtime implementation, an initial model parser invocation rejected a
  reserved identifier; it was corrected. An initial unfactored TLC attempt timed
  out; the documented factored model then completed, including negative controls,
  and was independently rechecked. An early focused run exposed a remaining M3
  `Head.merge`-absence assertion; it was fixed and all focused checks rerun.
  A host-only link-check invocation lacked `python`; the Nix invocation above
  completed. None of these failed/empty attempts counts as passing evidence.
  Both final full gates passed on their first frozen-source invocations.
- The path-sorted per-file SHA-256 manifest covers **374 source files**, excluding
  only this progress/evidence document. SHA-256 of canonical lines
  `<file-sha256>  <path>\n` (LF line endings) is
  `fff632409307292bf399ea856e0529d9075e292e80f79eafd97acfd943af3fec`.
  Every entry was rechecked unchanged after both gates. Only this evidence text
  changes afterward. Local logs: `/tmp/porcelain-m4-focused.log`,
  `/tmp/porcelain-m4-peer-focused.log`, `/tmp/porcelain-m4-design*.log`,
  `/tmp/porcelain-m4-quint.log`, `/tmp/porcelain-m4-packaging.log`,
  `build/core-check-quint/meson-logs/` and
  `build/porcelain-m4-packaging-logs/` (build outputs are disposable).
- Hosted CI outcomes and actual rebase-merge SHA/Tree are recorded by the
  [M4 delivery PR](https://github.com/micha/dml/pull/98), not inferred from local
  results. Final delivery requires all eight hosted jobs to pass and the actual
  merged identity to be verified; the PR's delivery record owns those outcomes.

## M4 delivery identity

Implementation:
[`b42af46436a9e721bdb2818764f60ff21a71dd22`](https://github.com/micha/dml/commit/b42af46436a9e721bdb2818764f60ff21a71dd22).
Delivery PR: [#98](https://github.com/micha/dml/pull/98). The handoff-only
link commit changes no frozen gate input. The PR records final hosted outcomes,
actual merged SHA/Tree and clean-worktree verification without a self-referential
merge-SHA claim in this source document.

## Final boundaries and deferred work

- Spike 1 is local Python porcelain only. Tags/tracking/remotes porcelain and sync
  extensions remain Spike 2; `func`/closures/reuse/adapters, maintenance/history
  porcelain and explicit provenance inspection remain Spike 3. None is installed
  as a placeholder or started here. Existing native modules remain available.
- Native thread ownership, one-active-transaction and one-open-handle-per-physical
  repository rules still apply. Handles do not pin detached objects against GC;
  no implicit retries, map growth, filesystem creation lock or generation/ABA
  guard is added. Merge holds one write transaction during graph examination.
- Graph-count bounds do not promise low memory use, streaming, wall-clock limits
  or a native-byte budget. Native reads also validate direct referenced records.
  Merge validates commit ancestry and selected Trees, not every computational
  object transitively; native integrity/GC remain separate operations.
- Work began from merged M3 `origin/master` at
  `176e33b88bc511e6c96669688fa70cec8502f268`; PR #97 was verified merged and all
  eight hosted jobs successful. The clean M3 branch Tree matched that base.
  New branch `feat/python-porcelain-m4` was created from `origin/master`.
  Local `master` at `2e4c6ffaef89d71d0b8db058575ed3e65e7ce29f`, M1/M2/M3 branches
  and the unmerged draft at `faa82de085c83a5023b4b62f68e23d6f03cf9373` were
  preserved. No whole-draft merge/cherry-pick or inherited evidence was used.
- No `src/`, `include/`, `python/dml_core.c`, existing builtin/calls/remotes/CLI
  module or LMDB diagram change is part of M4. The schema and depicted native
  fields/boundaries are unchanged. New fault injection exists only in tests.

After verified M4 delivery, STOP. No Spike 2/3 task is authorized by this handoff.

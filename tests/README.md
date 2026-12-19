# Quint trace interpreter

[`run_histories.py`](run_histories.py) is the shared entry point for the ref,
transfer, staged-import, garbage-collection, local maintenance, and public Python binding suites. Quint
histories, rules, fixtures, and design models live in [`spec/`](../spec/);
replay runners and native checks live here. Run the suites through
[`scripts/check.sh --quint`](../README.md#quint-behavior-checks).

## Direct core replay

Each history is an ordered list of `{ op: str, args: List[str] }` requests.
Each native request names **one DML core function**, without the `dml_` prefix.
The [shared adapter](replay_core.py) resolves handles, object IDs and buffers,
then calls the matching [Python binding](../python/dml_core.c) once. Ref and
Python boundary replay import the same [public module](../docs/spec/python.md)
that ships in the wheel. The transfer, staged-import, and collection suites
use a private build with extra output-slot instrumentation, even where a public
wrapper exists. Neither layer implicitly begins, commits or aborts transactions
or judges the outcome.

For example, `txn_ref_create` with `List("writer", "main", "A")` uses the
transaction aliased as `writer` and the commit ID aliased as `A`. A separate
`txn_commit` request publishes the change. Repositories have distinct paths in
the test workspace. Histories explicitly end their transactions and close their
repositories, or release a Python handle to exercise its destructor. For
packed data, bundles and IDs, an operand can reference an output alias or
supply fixture bytes in hex. A bundle operand like `exported~1`
uses the saved bytes with one byte removed from the end.

The adapter records returned statuses and values, including observed output
slots where the API promises to leave them unchanged on failure. The independent
[read-only LMDB scanner](lmdb_inventory.c) observes committed state after every
step, including on other initialized repositories. It cannot see uncommitted
changes. Exported bundles are also read with an independent wire parser. Quint
judges these observations against expected records, dependencies, ref values,
and transaction outcomes. Dispatch errors, missing observations or verdicts,
and insufficient history coverage fail the suite.

## Local Python porcelain

`test_porcelain`, `test_porcelain_nodes`, `test_porcelain_authoring`,
`test_porcelain_datums`, `test_porcelain_collections`, `test_porcelain_merge`
`test_porcelain_tags`, `test_porcelain_tracking`, `test_porcelain_remotes` and
`test_porcelain_sync` run stdlib unittest suites through Meson against the
public native module. Spike 1 suites cover M1 repository/ref foundations and read-only native-authored snapshots, M2 literal authoring,
short atomic publication, stale-head guards, direct Node identity and all original
ten datum kinds, and M3 mixed-Node collection/projection edges,
lossless traversal, exact native profile recognition and deleted-source retention
through GC. Pre-Spike 3 M3 adds strict frozen Error values, exception chains and
cycles, deep traversal, canonical duplicate checks and lossless noncanonical
native ERROR payloads. Native-authored failed DAG tests check `.error`, unchanged
`.dag` inspection, all failing value operations and nested sub-DAG propagation.
Collection/authoring tests check failed member data versus projected control flow,
real SUBDAG edges and deleted-source GC retention, successful literal Error
results, and failed-root commit rejection without publication or builder sealing.
Collection tests also cover [intrinsic collection calls](../docs/spec/python.md#intrinsic-collection-calls):
LIST/SET/MAP/MULTISET constructors, all four public selectors, empty MAP and
immutable MAP insertion, exact URI dispatch, canonical member/source edges,
immediate stored results, read-only inspection, read-only authoring rejection,
batched traversal, raw/empty expressions versus literal constants, nested mixed
collections, builder retention, detached-result GC, failure and conflict rollback. Insertion checks distinguish old and inserted source
associations and retain whole original MAP boundaries, including empty inputs;
canonical duplicate keys reject without mutation.
The native profile harness and installed-C profile/author consumers independently
check the appended insertion role, exact result consistency, near-match rejection,
failed-item provenance, source naming and direct/staged source arity. Native
allocation/scratch fault sweeps also exercise insertion recognition/provenance.
Regressions compare MAP/SET/MULTISET traversal with native packed order through
reopen, including lossless keys, exact source associations and repeated occurrences.
Query/write counts check one native member query and one atomic authoring batch.
Native scratch-work bounds at 200/400/600 repeated members cover both resolution
and projection writes/verification. Reads always look up stored identity; GC
checks reject missing detached Nodes even when their datum/container survives.
[`test_multiset_equality.py`](test_multiset_equality.py) checks read-only typed
canonical datum equality for mixed/nested Node operands and ERROR-as-data.
Pre-Spike 3 M4 replaces staging with immediately active write-through builders,
flat indexed WIP snapshots and explicit `commit`/`fail`/`abort`. Authoring tests
exercise real cross-process live inspection and crash retention, WIP value/adoption
rejection, anonymous/overwritten-node retention during GC, collectible superseded
wrappers, standalone usage, all exception exits (including `KeyboardInterrupt`
and `SystemExit`), missing-commit errors, post-terminal no-write exits, stale-head
error-WIP preservation, externally deleted/moved indices, real map-full rollback
and failed-publication exception chaining. Initial, updated and retained-error WIP
snapshots preserve the captured base Tree, including direct sibling reads and
exact sibling DAG IDs for both insertion and replacement. Default and strict merges
into a diverged sibling branch check that WIP snapshots introduce no phantom deletions;
rival head-only changes never enter the builder's WIP Tree. Collection tests count real native
write transactions to check immediate unpacking/items batching separately from
subsequent bind/put/commit.
Remote checks keep index refs out of fetch/push/pull and orphan-tracking guards.
These checks also run against the isolated installed wheel.

[`test_author_wip_binding.py`](test_author_wip_binding.py) checks native terminal
capture/outcome ownership, finalize/promote byte parity through generic encoders,
explicit error retention, stale HEAD/INDEX guards, INDEX-only abort/retention,
terminal-call rejection, repository/thread boundaries and provisional-success
rollback. Its `--allocation-sweep` mode injects Python allocation failures and
checks that a caught binding conversion failure leaves the writer unchanged.
Wrapper checks reject any Python object/ref persistence in terminal paths and
verify capture/Head adoption only after caller commit. The native author harness
separately sweeps allocations, writes and caller-commit faults, with reduced
resource subjects; installed C consumers exercise the public header/archive.

Merge checks cover no-op/fast-forward, default `-X ours` and opt-in
`strict=True`, every one-sided and identical Tree edit, strict conflicts/topology
rejections, unrelated-history overlay and all-LCAs criss-cross consensus, pinned
sources, stale/deleted destinations on every path, deep/bounded traversal and
ordered publication.
Actual missing-target and map-full failures check authoring rollback; test-only
post-native-apply and pre-commit faults check porcelain rollback of real writes.
The separate native merge harness covers cycles, malformed ancestry and reduced
resource ceilings; fault state is never installed. All 1,024 four-commit acyclic
graph/tip combinations compare real native plans against an independent finite
path oracle. All 64 absent/three-ID Tree triples run through real native strict
and default merges, not Python semantic helpers. Real native histories also
check 256 two-base criss-cross name combinations in both merge directions.
Public binding checks cover copied plan/results beyond snapshot/repository
closure, read-plan/write-apply, stale HEAD/INDEX guards, thread affinity and
idempotent close. [`run_merge.py`](run_merge.py) reports 47 single-call native
observations to independent [Quint rules](../spec/merge_rules.qnt), including
publication/readback, policy rejection, stale-before-target precedence and
poisoned-writer rollback. Deliberate controls reject reversed parents, policy
bypass and refreshed guards. Packaging audits and exercises the installed merge
methods and repeats this replay. Filesystem pull checks
keep fast-forward-only as the default, exercise `ff_only=False` with both merge
policies, and reject invalid `strict` before fetch. The installed Spike 2 smoke
repeats these pull policies.
These application-level checks are separate from one-call core replay; finite
interleavings do not establish exhaustive concurrency coverage.
[`porcelain_foundations_smoke.py`](porcelain_foundations_smoke.py),
[`porcelain_authoring_smoke.py`](porcelain_authoring_smoke.py),
[`porcelain_collections_smoke.py`](porcelain_collections_smoke.py) and
[`porcelain_spike1_smoke.py`](porcelain_spike1_smoke.py) exercise the
[implemented contract](../docs/spec/python.md#local-python-porcelain).
Packaging repeats all ten suites and ten smokes (including the
[M1 local tags smoke](porcelain_tags_smoke.py),
[M2 offline tracking smoke](porcelain_tracking_smoke.py),
[M3 native tag transport](tag_transport_smoke.py),
[M4 executable/CAS tags](adapter_tags_smoke.py) and
[M5 descriptors](porcelain_remotes_smoke.py) and
[full Spike 2 smoke](porcelain_spike2_smoke.py)) in its isolated core-only
installed-wheel environment, plus the one-call public binding replay. The Spike 1
smoke runs the complete original
[handoff acceptance snippet](../docs/python-porcelain-spike1-handoff.md#target-acceptance-snippet-informative),
including composition, ordered two-parent merge, branch deletion and reopen.

The preimplementation [finite merge design](../spec/porcelain_merge_design.qnt)
checks all 64 acyclic graphs on four topologically ordered commits and all 16
ordered tip pairs, plus fast-forward-only, strict, stale-head and publication-fault
bits. Separate branches check all 64 unique-base, 16 unrelated and 256 two-base
criss-cross one-name Tree cases (absence/three exact DAG IDs), with strict,
stale-head and publication-fault bits. Quint 0.33.1 with TLC checked **18,289
distinct states, depth 2** with no safety violation. The LCA oracle uses path
reachability, not shortest ancestry distance. Four deliberate transition controls
found genuine invariant violations: missing CAS guard, wrong conflict winner,
dropped untouched theirs change on criss-cross, and partial publication. The
separate all-common-ancestors control asserts an intentionally false LCA invariant.
This is a finite design check, not implementation replay or a proof of native
codecs, cycle rejection, resource limits, ABA, crashes, liveness or concurrency.
With Java and Quint on `PATH`, run from a disposable working directory:

```sh
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=safety
# Each control must report an invariant violation (nonzero exit):
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=safety --step=badLostGuard
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=safety --step=badConflictWinner
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=safety --step=badDroppedUntouchedTheirs
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=safety --step=badPartialPublish
quint verify /path/to/spec/porcelain_merge_design.qnt --backend=tlc --invariant=badAllCommonAreLowest
```

### Pre-Spike 3 M4 DAG lifecycle design

Before runtime edits, [the finite lifecycle model](../spec/porcelain_dag_lifecycle_design.qnt)
passed Quint 0.33.1/TLC/Java 21: **30,448 generated / 5,491 distinct states,
depth 10, empty queue**. Bounds are one builder with one user binding, three
anonymous/named writes (including overwrite), one base Tree with another DAG,
one rival head update and one external index deletion/move. GC interleaves with
active and crashed snapshots, context entry, terminal operations and failed exit.
The model checks full captured-base Trees in flat base-parent WIP snapshots,
durable envelope pins, exact wrapper release, guarded full-Tree publication,
successful/error roots and retained indices on failed automatic publication.
The full-Tree fix was checked again before runtime edits with the same complete
state counts. Five isolated broken transitions produce actual invariant
counterexamples: a singleton WIP Tree dropping the base sibling (`badDropBaseTree`),
missing pin swept by GC, lost stale-exit index, accepting an error root through
`commit`, and a final WIP-envelope leak.
Native codecs, reader snapshot lifetimes, exception chaining, capacity details,
ABA, thread safety and liveness remain outside this finite check. Runtime tests,
not the model, supply the implementation evidence described above. With Java and
Quint on `PATH`, run from a disposable directory:

```sh
quint verify /path/to/spec/porcelain_dag_lifecycle_design.qnt --backend=tlc --invariant=safety
for control in badDropBaseTree badMissingWipPin badLostStaleExitIndex badCommitErrorRoot badFinalEnvelope; do
  # Each must report an invariant violation, not merely a tool/setup error.
  quint verify /path/to/spec/porcelain_dag_lifecycle_design.qnt \
    --backend=tlc --invariant=safety --step="$control"
done
```

### Spike 2 M5 typed remote descriptors

[`test_porcelain_remotes.py`](test_porcelain_remotes.py) covers all four descriptor
kinds against canonical plumbing validation, recursive secret/runtime exclusion,
create-only mapping/defaults, one-writer pop, explicit both-kind pruning, late
transaction rollback, stale/missing pinned definitions, value ABA and adjacent
remote preservation. It checks immutable defensive copies, external runtime
option replacement/clearing, no credential carry-over on retarget, closed lifetime,
lazy typed selectors versus tracking snapshots, legacy module imports and absent
M6 methods. Endpoint/process/discovery/path-resolution tripwires check offline
construction/lookup/selection; nonexistent actual targets and an unavailable plugin
also work in the installed [M5-only smoke](porcelain_remotes_smoke.py).

The separate [`remote-descriptors-workflow`](run_remote_descriptors.py) records
live public API observations and raw native inventories, including malformed
opposite-kind tracking keys/values injected only by the test executable.
[Quint rules](../spec/remote_descriptors_workflow_rules.qnt) decide exact statuses,
metadata/typed tracking/local preservation, rollback, offline selectors and option
isolation; installed packaging repeats it. Existing one-C-call core histories and
named-remote helper workflows remain separate and active. No installed fault
state, third-party core dependency, network sync or full-Spike-2 claim is added.
The compatible named-remote helper suite now includes 38 modes, including the
new top-level and nested case-insensitive/list `piece_budget` exclusions.
For a configured build (or installed consumer Python), run:

```sh
python -EB tests/run_remote_descriptors.py "$(command -v quint)" \
  build/core-check-quint/lmdb_inventory spec/remote_descriptors_workflow_rules.qnt
```

Before runtime implementation, both reviewers checked the
[finite design](../spec/remote_descriptors_design.qnt): **24,193 generated / 193
distinct states, depth 2, empty queue**. Bounds are one pinned definition with two
identities, equal-named typed tips (absent/two IDs/malformed), a serialized writer
and fault, unchanged adjacent/local sentinels and offline selection/options.
Six incorrect controls genuinely violate safety; this is not native/codec,
unbounded concurrency, process/crash, ABA or liveness proof. With Java and pinned
Quint 0.33.1 on PATH, run from a disposable directory:

```sh
quint verify /path/to/spec/remote_descriptors_design.qnt --backend=tlc --invariant=safety
for step in badRefreshPin badBlindPrune badKindAlias badPartialPublish badEagerLookup badOrphanReuse; do
  # Each must report an invariant violation, not merely fail to execute.
  quint verify /path/to/spec/remote_descriptors_design.qnt --backend=tlc --invariant=safety --step="$step"
done
```

The prior [named-remote ordering model](../spec/named_remotes_design.qnt) was
independently inspected and freshly rechecked, not inherited as M5 proof. Its
bounds and control commands remain [below](#named-remotes).

### Spike 2 M1 local tags

`test_porcelain_tags` covers independent head/tag names, canonical mapping order,
create-only assignment, atomic read/expected-delete `pop`, defaults/input/native
errors, immutable named snapshots, same-ID aliases, head adoption without origin
leakage, close/GC lifetime and tag-only full history/object retention. Its test-only
injected delete failure checks mapping rollback; native faults and core replay
remain separate. `porcelain_tags_smoke` also checks compact-copy retention through
an isolated installed wheel. Neither claims full Spike 2 acceptance or tag transport.
The [public binding histories](../spec/python_binding_histories.qnt) check all four
tag primitives, exact result types/copied rows, wrong arguments/handles/threads,
read-only and consumed transactions, and native failures one C call per step.

`native-local-tags` runs [`local_tags.c`](local_tags.c) against a test-only
instrumented repository copy. It checks tag-only parent/data closure retention,
namespace isolation, raw malformed/dangling tag roots blocking GC/compaction,
key-family accounting, read-only/output/visitor boundaries, stale expected deletes,
real 1-MiB-map exhaustion and injected put/delete/cursor failures. Rollback checks
include earlier unrelated writes and aborted delete-plus-GC. Validated compaction
and exact-ID record/closure export-import preserve their existing boundaries; no
tag name is transported or published. Fault state is not linked into the library.
`quint-local-tags` replays [one-call histories](../spec/local_tags_histories.qnt)
through the public core binding; [independent rules](../spec/local_tags_rules.qnt)
judge native statuses, selected IDs, sorted rows, integrity findings, GC counts
and committed inventory changes, including rejected batches and release rollback.
Application mapping/smoke behavior remains in the separate checks above.

The preimplementation [local tag design](../spec/local_tags_design.qnt) checks one
name, absence/two IDs, an observed guard, explicit commit/abort, an injected write
fault and prior staged-object rollback. TLC safety completed with **145 generated,
7 distinct states, depth 2, empty queue**; three deliberately broken controls
reject overwrite, missing delete guard and partial publication. This is finite
design evidence, not native replay, crash/ABA, concurrent-reader or liveness proof.
With Java and Quint on `PATH`, run from a disposable directory:

```sh
quint verify /path/to/spec/local_tags_design.qnt --backend=tlc --invariant=safety
# Each must report an invariant violation, not merely fail to run:
quint verify /path/to/spec/local_tags_design.qnt --backend=tlc --invariant=safety --step=badOverwrite
quint verify /path/to/spec/local_tags_design.qnt --backend=tlc --invariant=safety --step=badLostGuard
quint verify /path/to/spec/local_tags_design.qnt --backend=tlc --invariant=safety --step=badPartialPublish
```

### Pre-Spike 3 M2 native index refs and errors

`quint-native-index-error` replays [one-C-API-call histories](../spec/native_index_error_histories.qnt)
against the public binding. [Independent rules](../spec/native_index_error_rules.qnt)
check unary ERROR data, ERROR nodes, rejected target kinds, all five index-ref
operations, namespace isolation, poisoned-batch rollback, index-only retention,
aborted release, retargeting and committed GC release. Native-free golden DMLL
fixtures cover complete error-closure import and bounded frame export, plus a
correctly hashed ERROR node targeting a non-ERROR datum that must reject.
A test-only raw-LMDB seed installs that damaged graph before a separate history;
each subsequent replay step makes one C API call for get/check/GC/compact/apply
rejection and verifies retained refs and rollback. The public binding replay adds copied ERROR members, strict 16-byte operands,
index CRUD/list results and retained-list lifetime. Packaging repeats both replays.

The separate [CLI/stream observer](run_native_index_error_workflow.py) is checked
by [workflow rules](../spec/native_index_error_workflow_rules.qnt): real CLI error
inspection, 25 statistics fields including `index`, dependency-first Python
stream assembly/native round trip, and remote inventories excluding local index
names. Packaging repeats this workflow against the isolated installed wheel.
[Native boundaries/faults](native_index_error.c) cover invalid reachable/detached
error targets on read/check/GC/compact/apply/import, malformed and dangling index
refs, injected write/cursor errors, actual map exhaustion, full parent/error
closure retention, compact copies and guarded release. Fault state lives only in
a test copy, not the installed archive. The installed C consumer exercises both
error kinds and all five index operations using installed headers/archive only.

Before runtime edits, the [finite design](../spec/native_index_error_design.qnt)
passed Quint 0.33.1/TLC/Java 21: **5,889 generated, 177 distinct states, depth 2,
empty queue**. It explores all 81 combinations of four namespace tips, two fixed
commit closures, serialized create/update/expected-delete with commit/abort/fault,
GC, inventory/named-remote isolation, and two error edge kinds against four target
classes at seven boundaries. All eight `bad*` controls produced invariant
counterexamples. These finite checks exclude crashes, byte encodings, arbitrary
concurrency, ABA and liveness; replay and native checks are implementation evidence,
not an exhaustive proof. Porcelain error values and write-through builders/index
mappings are covered separately [above](#local-python-porcelain).
Reproduce with Java 21 available:

```sh
nix develop .#quint -c quint verify spec/native_index_error_design.qnt --backend=tlc --invariant=safety
# Each control must report an invariant violation, not a tool/setup error:
for control in badIgnoredIndexRoot badRetainedDeletedIndex badNamespaceAlias \
  badLostExpectedGuard badPartialPublish badIndexInventory badIndexRemoteGuard badErrorTargetKind; do
  nix develop .#quint -c quint verify spec/native_index_error_design.qnt \
    --backend=tlc --invariant=safety --step="$control"
done
```

### Spike 2 M2 typed tracking

`test_porcelain_tracking` checks offline separate head/tag tracking mappings,
immutable pinned Commit snapshots, absence of authoring/assignment/sync methods,
local-tag-origin isolation, explicit local adoption, atomic `pop`, expected-ID
release, value-based ABA, names/targets/closed lifetime and tracking-only history
retention/release. Named-remote removal/retarget tests exercise both exact pruning
lists, stale/unlisted tags rolling back head deletions, orphan tags blocking add,
and adjacent remote isolation. The installed smoke is M2-only, not tag transport
or full Spike 2 acceptance. Existing full Spike 1 and M1 smokes remain active.

`quint-typed-tracking` replays [one-call core histories](../spec/typed_tracking_histories.qnt)
through the live binding; [Quint rules](../spec/typed_tracking_rules.qnt) judge
statuses, typed IDs/rows, transaction rollback, GC and inventories. The public
binding replay separately checks all five new primitives' arguments, handles,
threads, copied results and consumed/read-only lifetime. The separate
[named-remote workflow](run_named_remotes.py) now observes both kinds and checks
exact both-kind pruning against [workflow rules](../spec/named_remotes_workflow_rules.qnt).
Packaging repeats that workflow against the isolated installed wheel.
`native-typed-tracking` runs [native boundary/fault checks](typed_tracking.c), with
fault state only in a test copy of `repo.c`. It covers full tracking-tag-only
history/data closure, damaged commit/direct-tree target validation and precedence,
maximal/empty names, malformed and legacy-layout rows, wrong-width/dangling targets,
visitor/output/read-only boundaries, injected cursor/put/delete failures, actual
1-MiB map exhaustion, complete rollback, committed value-based ABA and validated
compaction. The standalone
[installed C consumer](installed_maintenance.c) checks schema 1, both kinds,
guarded advancement/release, aggregate statistics, read-only copies and retention.

Before implementation, the [finite design](../spec/typed_tracking_design.qnt)
checked one remote, equal head/tag names, absence/two already-local IDs, serialized
CAS/delete, commit/abort, invalid target/layout/schema and prior-write rollback.
TLC safety completed **5,185 generated, 19 distinct states, depth 2, empty queue**.
The three controls each found an invariant violation. This is not a native,
interleaved-concurrency, crash, ABA or liveness proof. With Java/Quint on `PATH`:

```sh
quint verify /path/to/spec/typed_tracking_design.qnt --backend=tlc --invariant=safety
# Each must report an invariant violation, not merely fail to run:
quint verify /path/to/spec/typed_tracking_design.qnt --backend=tlc --invariant=safety --step=badKindAlias
quint verify /path/to/spec/typed_tracking_design.qnt --backend=tlc --invariant=safety --step=badLostGuard
quint verify /path/to/spec/typed_tracking_design.qnt --backend=tlc --invariant=safety --step=badPartialPublish
```

Schema 1 uses the current typed layout. The native checks verify ordinary,
create and read-only rejection of schema 2, other unsupported values and malformed
metadata without changing existing rows. Unrelated nonempty databases never gain
a schema; injected initialization put/commit failures leave empty environments
uninitialized. Native untyped or malformed tracking rows fail closed, including
when the selected operation is the other kind. No migration or schema-origin
detection is performed; see [repository initialization](../docs/spec/repository.md#repository-contents-and-initialization).

### Spike 2 M6 synchronization and full acceptance

`test_porcelain_sync` checks actual filesystem push/fetch/pull/delete, pinned local
head/tag origins, exact original guards, aliases/lifetimes, defensive option and
state validation, bulk partial progress, cross-process load/resume, source-free
lookup, attempt/ACK markers, known-ACK local failures and identity-bound cleanup.
Copied auto state remains caller-owned. Test-only fault/line controls do not add
installed runtime knobs. The physical replacement case attempts the owned rename:
where Windows file sharing prevents it, the test verifies original identity and
successful original operation instead; it does not skip or claim replacement.

`porcelain-sync-workflow` observes **58** actual public workflows: **13 filesystem,
15 deterministic restricted-SSH, 15 executable native repository and 15 shared
CAS**. Separate native processes race after confirmed close/before the local
writer and immediately before definition-guarded native fetch import, using a
test-only Python tracer with its exact source line asserted. No client method is
patched. The existing deterministic SSH server fixture supplies lost-reply and
separate failed-close faults. Every worker uses the existing verified process-tree
supervisor (30-second bound); no inherited deadline is relaxed. Independent
[Quint rules](../spec/porcelain_sync_workflow_rules.qnt) check returned snapshot IDs,
kind/name bulk results, absence of adoption, full initial and final raw inventories,
fixture closure bytes, exact rival changes, ACK/state custody and no routine GC IO.
Synthetic controls reject extra initial/final rows, wrong bytes/return IDs,
premature tracking, false ACK, lost state and delete IO. This is application replay,
not one-CAPI core replay or exhaustive implementation verification.

`quint-named-tracking` independently replays the two new native
[definition-guarded receive APIs](../docs/spec/transfer.md#definition-guarded-tracking-receive),
one C call per step, with closed whole inventories and sentinel outputs.
`quint-python-binding` adds two installed/public boundary histories.
`native-transfer-faults` additionally checks both guards, invalid operands, active
transactions, every transfer allocation failure and late put/commit rollback;
the installed C consumer uses only installed headers/archive. Earlier native
tag/tracking/retention/GC/schema and filesystem/SSH/executable/CAS suites remain.

The new `porcelain-spike2-smoke` is **full M1–M6 acceptance**, not a relabelled
milestone smoke. Its **50 checks** run the complete sketch flow with an owned
filesystem endpoint, typed same-ID aliases, real multiparent graphs, pause/load/
resume/lookup, all fetch forms, explicit adoption, pull/divergence/merge, push and
guarded deletion/pruning. The final Quint gate and isolated core-only packaging
both run it, preserving the nine earlier smokes and all original Spike 1 checks.

Before implementation, pinned Quint **0.33.1** TLC checked the
[boundary-combination design](../spec/porcelain_sync_design.qnt): **6,913 generated,
49 distinct states, depth 2, empty queue**. Its one-step traces enumerate independent
original/current guards, definition, clean/unknown/paused/premutation outcomes,
lookup/resume and verified directory ownership. This macro abstraction exposes
incorrect boundary decisions, but not sequential causality. The separate
[sequential lifecycle design](../spec/porcelain_sync_lifecycle_design.qnt) checks
**783 generated, 456 distinct states, depth 11, empty queue**: durable attempt → IO
→ clean ACK → rival definition/tracking write → ACK marker → local CAS → cleanup,
and unknown → offline load → metadata lookup/explicit original-intent resume.
Each design has eight genuine invariant-violation controls, independently checked.
Bounds are one typed selection, absence/two IDs, one rival writer/restart/recovery;
complete native closure, honest endpoints, trusted state and atomic writers are
abstract assumptions. These are not codec/native/OS-crash/ABA, unbounded concurrency
or liveness proofs. The `owned` model bit means verified original directory
ownership, not merely a copied flag. With Java and pinned Quint on PATH:

```sh
quint verify /path/to/spec/porcelain_sync_design.qnt --backend=tlc --invariant=safety
for step in badEarlyTracking badLostGuard badDefinitionRefresh badPartialImport badStateCleanup badResumeRefresh badLookupPublication badSuppressCAS; do
  quint verify /path/to/spec/porcelain_sync_design.qnt --backend=tlc --invariant=safety --step="$step"
done
quint verify /path/to/spec/porcelain_sync_lifecycle_design.qnt --backend=tlc --invariant=safety
for step in badEarlyPublication badLostGuard badLostDefinition badCleanup badForgetAttempt badForgetAck badLookupPublication badResumeRefresh; do
  quint verify /path/to/spec/porcelain_sync_lifecycle_design.qnt --backend=tlc --invariant=safety --step="$step"
done
```

Every control must report its intended invariant violation, not a setup failure.

After building/installing the actual new core-only wheel and optional adapter in
separate environments, the opt-in consumer runs new public APIs over **real local
restricted OpenSSH** and **actual SDK/SigV4 HTTP S3 loopback**, without patched
installed methods. It checks pause, typed dedup/fetch/bulk/pull, genuine lost final
reply, exact payload-free lookup/resume and deletion/source retirement. For example,
from outside the checkout with `PYTHONPATH` unset:

```sh
CORE/bin/python -B /checkout/tests/smoke_porcelain_backends.py /tmp/fresh-evidence \
  --dml CORE/bin/dml --s3-adapter ADAPTER/bin/dml-remote-s3
```

The evidence directory must be fresh; `--backend ssh|s3|all` selects the owned
fixture. The report distinguishes SSH payload events from S3 HTTP events. These
local consumers establish neither external-host deployment nor AWS/IAM/TLS or
maximum-size coverage. Final actual results belong to the
[cumulative handoff](../docs/python-porcelain-spike2-progress.md), not these commands.

## Atomic multi-ref updates

`quint-atomic-batch-core` runs the [native observer](run_atomic_batch_core.py):
**46 steps, one C API call per step**. Its
[independent Quint rules](../spec/atomic_batch_core_rules.qnt) predict exact
committed inventories, including independent DMLP v1 descriptor/hash/byte vectors. Cases cover
mixed head PUT/FORCE_PUT/DELETE and tag create/delete, duplicate destinations,
invalid/missing/extra roots, sibling-root ancestry rejection, single-conflict
rollback, order-independent historical receipt lookup, timestamp/exact-token
separation, failed-publication TTL rollback, definition/ALL-tracking CAS,
delete-only empty streams and inclusive receipt age pruning. Existing v1 histories
remain active; the unsupported-version fixture now uses version 3, not the newly
supported version 2.

`native-transfer-faults` additionally tests a second-ref map-full failure,
receipt insertion and commit failure, every native allocation failure, mixed
tracking rollback, the full 256-descriptor and 256-distinct-root boundaries, and
exact-ID deletion of raw-dangling heads/tags. These faults link only into a test copy. Run this binary
under Valgrind when changing the receiver. The
[installed C consumer](installed_maintenance.c) exercises the public batch and
multi-root ABI using only installed headers/archive. The installed provenance
process integration remains required.

`test_atomic_sync` checks public porcelain and binding lifetimes against real
native repositories. `atomic-sync-workflow` observes filesystem, restricted SSH,
executable repository and CAS backends with separate
[Quint verdicts](../spec/atomic_sync_workflow_rules.qnt). It covers atomic
push/delete/fetch, historical payload-free recovery, lost reply/failed close,
original-ETag conflict, absent capabilities, CLI plan/explicit-descriptor and
state paths, maximum-width batches and receipt administration.
`check_packaging.py` repeats the public core replay, unit cases and workflows
against an isolated installed wheel and audits empty core `Requires-Dist`.
The [real backend smoke](smoke_porcelain_backends.py) adds multi-root push,
conflict rollback, all-ref fetch, mixed deletion and ambiguous batch recovery on
both OpenSSH and the real SDK/SigV4 S3 loopback; it does not establish AWS/IAM/TLS
coverage.

Before runtime edits, both teammates independently ran pinned Quint **0.33.1**
with TLC/Java 21 on the [finite design](../spec/atomic_multi_ref_design.qnt):
**672 generated states, 15 distinct, depth 2, empty queue**. All **25** negative
controls produced actual invariant violations. The
[frozen evidence](../docs/atomic-multi-ref-design-evidence.md) records bounds,
commands, source hash and the preimplementation commit boundary. This is not an
implementation or liveness proof.

```sh
nix develop .#quint -c meson test -C build/core-check-quint --print-errorlogs \
  quint-atomic-batch-core test_atomic_sync atomic-sync-workflow native-transfer-faults
# Final gate (run on frozen sources, without overlapping validation):
nix develop .#quint -c ./scripts/check.sh --quint
python -B tests/check_packaging.py
```

## Reachable recovery and remote native maintenance

Before runtime edits, both teammates independently checked the
[finite M4 model](../spec/remote_maintenance_and_recovery_design.qnt) with pinned
Quint **0.33.1**, TLC and Java 21: **266 generated states, 17 distinct, depth 2,
empty queue**. All **18** negative controls produced real invariant violations.
The [model-only commit evidence](../docs/remote-maintenance-design-evidence.md)
records the frozen SHA-256, bounds, assumptions and commands. These checks do not
prove implementation, liveness, hostile filesystem-race resistance or durability.

`remote-native-maintenance-workflow` runs
[`run_remote_native_maintenance.py`](run_remote_native_maintenance.py) against
native repositories with independent
[Quint verdicts](../spec/remote_native_maintenance_rules.qnt). Its 35 observations
cover live-head/tag/non-first-parent recovery, every distinct batch root, exact
stream/manifest matching, one source authorization/export snapshot under a real
concurrent writer, complete-source probes and corrupt-file no-repair, integrity
blocked collection, native v1 receipt non-retention, open/borrowed handles,
DMLM v1 staging inventory, exact cleanup and partial-failure reinspection.

`remote-maintenance-transport` runs
[`test_remote_maintenance_transport.py`](test_remote_maintenance_transport.py)
over real restricted-server subprocesses and native executable adapters. Seven
methods cover default-denied/enabled privileges, exact report schemas, paused
single/distinct-batch recovery, missing capability and one unreachable batch root,
CLI native-vs-CAS dispatch, and before/after-commit, malformed-reply and failed-close
faults for both maintenance mutations. Faults are test-only external fixtures;
none enters the installed library. Meson serializes both new suites so other
fixtures cannot change shared ancestor directories during quiescent staging scans.
The fault harness explicitly reinspects after a definite preflight `invalid_state`
(up to ten attempts), but requires every injected case to reach `outcome_unknown`;
it never retries an unknown outcome or relaxes runtime guards. Both suites repeat
in [`check_packaging.py`](check_packaging.py) against the isolated core wheel.

The installed [M4 smoke](smoke_remote_maintenance.py) uses actual OpenSSH and the
real SDK/SigV4 S3 loopback. It checks paused SSH single/batch fetch after cleanup,
head-advance recovery, deleted/force-pushed-away and one-unreachable-batch rejection,
default and enabled maintenance privileges (including direct unauthorized RPCs),
exact cleanup, native GC/receipt survival, ambiguous native GC, and CAS GC
retaining catalogued packs after all live refs and receipts disappear while
sweeping only uncatalogued packs. It does not establish real
AWS/IAM/TLS or external SSH deployment coverage.

```sh
nix develop .#quint -c meson test -C build/core-check-quint --print-errorlogs \
  remote-native-maintenance-workflow remote-maintenance-transport staging-admin-workflow
# Outside the checkout; core/adapter are isolated fresh installed wheel environments:
CORE/bin/python -B /checkout/tests/smoke_remote_maintenance.py /tmp/fresh-m4-evidence \
  --dml CORE/bin/dml --s3-adapter ADAPTER/bin/dml-remote-s3 --sshd /usr/sbin/sshd
```

Sources remain frozen across the final serial Quint, packaging, real-loopback,
local Markdown-link and whitespace checks. The owning
[maintenance/recovery contract](../docs/spec/incremental-sync.md#remote-native-maintenance)
defines privileges and retention. The next milestone adds the public maintenance
and caller-state surfaces described below.

## Public native-driver synchronization

Scalar/batch porcelain and installed CLI execution share the native
[`LOCAL_READY`/`INTEGRATED` boundary](../docs/spec/sync.md#ordering-and-publication).
`test_atomic_sync.py` checks one guarded local call after clean ACK, completion
only after commit, zero-row delete-only integration, stale-final-row and
replaced-definition rollback, test-only allocation/commit/close failures, and 256-row push
and fetch conversion. `test_porcelain_sync.py` checks scalar recovery and clean
ACK event-result failure; `installed_sync_driver.c` injects native ACK-marker
failure after historical and fresh publication acknowledgments. The fault hook
exists only in the test copy, not installed libdml.

`public_sync_driver_smoke.py` exercises real public single/batch push/fetch,
force, delete-only, pause/resume in the same and a new process, pull, and local
post-clean-ACK recovery. Meson runs its repository workflow; packaging repeats it
against the installed wheel and real SDK/SigV4 CAS loopback. Packaging also runs
`smoke_cli_loopback.py` for filesystem and S3, including installed single/batch
push, all-fetch, force, delete-only and new-process resume. The independent installed
C consumer and native binding allocation/memory suites remain required. These
loopbacks do not establish real AWS, IAM, TLS, or unavailable-platform coverage.

Before these integration changes, pinned Quint 0.33.1/TLC rechecked the existing
finite ordering and batch designs: `sync_driver_design.qnt` explored 74 generated
/ 56 distinct states (depth 10), and `atomic_multi_ref_design.qnt` explored 672
/ 15 (depth 2), with empty queues and no safety violation. Native transport,
closure validity and transaction atomicity remain model assumptions; these
checks do not prove implementation behavior, crash durability or liveness.

## Caller-state cleanup and maintenance porcelain

Before runtime edits, both teammates independently checked
[`state_cleanup_and_maintenance_design.qnt`](../spec/state_cleanup_and_maintenance_design.qnt)
with pinned Quint **0.33.1**, TLC and Java 21: **261 generated / 10 distinct states,
depth 2, empty queue**. All ten `bad*` actions produced genuine invariant
violations. Bounds are two saved operations, five classifications, two token
generations, one foreign entry, one cleanup attempt, and read-only/writable mode
across ten mutation kinds. Exact byte/identity scan hashing, stable/quiescent paths,
native read-only open and transactional atomicity are assumptions; this is not
an unbounded, codec, hostile-filesystem, crash-durability or liveness proof.

```sh
# Java 21 and pinned Quint 0.33.1 must be on PATH; run outside the checkout.
quint verify /checkout/spec/state_cleanup_and_maintenance_design.qnt --backend=tlc --invariant=safety
# Expected invariant failure; repeat for each bad* action in the model:
quint verify /checkout/spec/state_cleanup_and_maintenance_design.qnt --backend=tlc --invariant=safety --step=badUnresolvedWithoutAck
```

The final gate registers these public boundary suites:

- [`test_state_admin.py`](test_state_admin.py): real single/batch envelopes and
  DMLM v1 captures, completed/pre-mutation-failed/paused/unknown states, CLI-only
  lifecycle transitions, lost ACK, post-ACK tracking conflict, checksummed
  lifecycle tamper, exact content/identity guards, frozen reports, whole-parent
  foreign/corrupt blocking, links/hardlinks, invalid arguments and partial deletion.
- [`test_porcelain_readonly.py`](test_porcelain_readonly.py): no `data.mdb`
  extension/content changes and rejection before endpoint IO across DAG, merge,
  all ref/definition/tracking, sync and local/remote maintenance writes.
- [`test_porcelain_maintenance.py`](test_porcelain_maintenance.py): all 25 stats,
  detached frozen integrity/receipt/staging/GC reports, retained-tag/tracking GC,
  validated compact copies, deterministic all-parent history, exact receipt/age
  pruning, native-vs-CAS retention/guards, missing grants and real executable
  repository/CAS plus restricted-server subprocess dispatch.
- [`run_state_cleanup.py`](run_state_cleanup.py): **26** live observations
  checked by independent [Quint rules](../spec/state_cleanup_workflow_rules.qnt),
  with synthetic negative controls rejecting wrong classifications/statuses,
  deletion, native/foreign changes and unexpected endpoint execution.
- [`run_porcelain_maintenance.py`](run_porcelain_maintenance.py): **19** live
  public-API observations checked by independent
  [Quint rules](../spec/porcelain_maintenance_workflow_rules.qnt), including stats,
  integrity, local/remote GC, compact/history, receipts/staging and stale guards.

All repeat against the installed wheel in `check_packaging.py`; its payload audit
requires the two new runtime modules, forbids private replay/fault helpers and
requires empty core `Requires-Dist`. `dml-remote-s3` remains the sole Boto3 owner.
[`porcelain_spike2_smoke.py`](porcelain_spike2_smoke.py) includes local maintenance,
read-only compact copies and completed/unresolved state discard.
[`smoke_porcelain_backends.py`](smoke_porcelain_backends.py) and
[`smoke_remote_maintenance.py`](smoke_remote_maintenance.py) extend real OpenSSH
and SDK S3 loopbacks through public maintenance and state cleanup. They do not
establish live AWS/IAM/TLS or external deployment coverage.

```sh
nix develop .#quint -c meson test -C build/core-check-quint --print-errorlogs \
  test_state_admin test_porcelain_readonly test_porcelain_maintenance \
  workflow-state_cleanup workflow-porcelain_maintenance
```

See the owning [Python maintenance](../docs/spec/python.md#maintenance-and-history),
[state](../docs/spec/python.md#caller-state-inspection-and-cleanup), and
[CLI state](../docs/spec/cli.md#caller-state-inspection-and-cleanup) contracts.
Partial state deletion may invalidate envelope evidence and require manual
investigation; passing checks do not promise automatic recovery of such state.
The receipt workflow also observes exact changed state paths and checksummed raw
lifecycle evidence: explicit failed resume may change only `lifecycle.json`, while
lookup remains byte-identical. Negative controls reject intent changes, invalid
checksums, wrong retry classification and lifecycle writes during lookup.

## Guarded force push and receipt expiry

Before runtime edits, both reviewers independently ran pinned Quint **0.33.1**
with TLC/Java 21 on
[`force_push_and_receipt_expiry_design.qnt`](../spec/force_push_and_receipt_expiry_design.qnt):
**163,584 generated / 81,792 distinct states, depth 6, empty queue**. All thirteen
`bad*` negative actions produced genuine invariant violations. The finite model
bounds one head/tag, two operation IDs, abstract commit IDs/structure, two clocks
and disabled/5/10-second TTL; it is not a wall-clock, liveness or implementation
proof. Reproduce from a writable temporary directory with Java 21 on `PATH`:

```sh
quint verify /checkout/spec/force_push_and_receipt_expiry_design.qnt --backend=tlc --invariant=safety
# Expected failure, repeat for every bad* action in the model:
quint verify /checkout/spec/force_push_and_receipt_expiry_design.qnt --backend=tlc --invariant=safety --step=badStaleLease
```

Native one-call replay and fault/boundary tests cover DMLP v1 descriptors/timestamps,
force lease/non-fast-forward/damage rejection, timestamp-independent retry versus
exact-byte deletion, inclusive age prune, strict TTL boundaries/underflow,
malformed metadata, transaction poisoning and delete/put/commit rollback. The
installed C maintenance and receipt consumers use the public APIs. The separate
`native-receipts` check uses independent byte/digest goldens for validated views,
canonical cursors, copied info, malformed descriptors, dirty/aliased outputs and
256 full-length names. Valgrind covers receipts, native incremental boundaries,
integrity and transfer faults.

`force-receipt-expiry-workflow` checks **49** application observations across
filesystem, actual restricted-server pipe framing, executable native repositories
and CAS adapters. It covers force separation, stale/absent leases, tag and missing
capability rejection, age/duration CLI checks, expired lookup, and configured
`serve --receipt-ttl` pruning. `cas-receipt-expiry-workflow` checks **15**
deterministic policy cases with the real core and a disk-backed conditional store:
TTL off/strict boundary/new receipt survival, guard/CAS rollback, cached receipt
collisions, timestamp preservation across expiry boundaries (including same-tip),
payload-free historical identity despite unrelated published damage, inclusive
cutoff, and TTL GC with original-token/CAS checks. GC preserves every catalogued
pack even after ref deletion and receipt pruning. Test-only clock controls and faults
are not installed. Quint owns verdicts; native replay remains separate.

Both workflows also run against installed wheels. Public porcelain checks cover
force-only tracking leases, copied receipt inspection and age administration.
The opt-in real OpenSSH/SDK S3 porcelain smoke additionally exercises non-FF force,
timestamped inspection, exact prune and expired lookup without patched installed
methods. These loopbacks establish neither live AWS/IAM/TLS nor remote deployment.
`daggerml` retains empty `Requires-Dist`; only `dml-remote-s3` owns Boto3.

## Unified CLI

`cli-help` runs [`test_cli_help.py`](test_cli_help.py) against every help page,
checking command and argument descriptions, bounded formatting, explicit mode
usage and safety guidance. Subprocess checks request help with nonexistent
repository/runtime paths and semantically invalid options, requiring success
without creating files. Parser regressions cover accepted modes, incompatible
selectors, exact guards and runtime defaults; they do not execute commands.
The separate workflow suite below owns repository runtime behavior.

`cli-completion` runs [`test_cli_completion.py`](test_cli_completion.py) in the
`--quint` gate. It generates [static Bash completion](../docs/spec/cli.md#static-shell-completion)
from the current parser, saves and sources the output, then invokes its registered
hook in real Bash with an empty `PATH`. The full suite requires Bash 4.3+ (it does
not skip when it is missing). It checks every parser path/option and fixed choice,
nested/global/value contexts, attached and split `=` forms, multiword option
arity, file/directory paths with spaces and special characters, malicious input,
parser-driven future additions, usage errors and generation without repository
access. A process-substitution check exercises the real module entry point. Unix
PTY checks exercise actual Readline insertion for quoted paths, repeated ambiguous
Tabs and commands that also name local directories. Reduced-mode checks cover the
pre-4.3 version gate and disable `compopt` in the system Bash (including macOS 3.2
when available), requiring command/option/choice completion without paths,
diagnostics or external command fallback.
Packaging repeats the suite against the installed wheel and compares installed
console-script/module output. These checks exercise the available interpreters,
not every supported Bash version. Only the Unix PTY case is skipped on Windows.

`cli-workflow` runs [`dml` commands](../docs/spec/cli.md) in separate
processes. The [workflow histories](../spec/cli_workflow_histories.qnt) and
[independent Quint rules](../spec/cli_workflow_rules.qnt) check deterministic
JSON, exit/status discriminators, all datum/object decoder shapes, bounded
ordered-parent history, explicit guards and transactional rollback. The runner
observes native heads/tracking/remotes, independent LMDB inventories and data-file
hashes rather than trusting CLI success output. Damaged fixtures and transport
fault injection live only in tests.

The same runner additionally checks **45** explicit
[merge/pull histories](../spec/cli_merge_workflow_histories.qnt) against
[independent rules](../spec/cli_merge_workflow_rules.qnt): local head/tag/tracking/
commit source selection, no-op/fast-forward/divergent output, strict clean/conflict/
unrelated rejection, stale guards (including a no-op), guarded local tag deletion,
and six pull cases on each of the four transports. Pull defaults to fast-forward
only; default/strict conflicts and stale destination guards preserve successfully
fetched tracking. Paused pull state resumes only its guarded fetch, and retargeted
remote definitions reject resumed receive without changing tracking or the head.
Desired IDs are constructed from independently declared fixture
Trees and ordered parents, never command results. Synthetic controls reject wrong
JSON, effects, local heads, tracking, definitions, statuses and incomplete coverage.
The native merge and public binding suites independently exercise genuine LCAs,
criss-cross consensus, bounds, graph damage and transactional fault rollback.
[`_merge.py`](../python/daggerml/_merge.py) only adapts the shared native plan/apply
service; it contains no graph or Tree policy.

The transport matrix uses filesystem, the actual `dml serve` entry through a
portable SSH pipe fixture, and the existing `dml-remote-testrepo` and
`dml-remote-testcas` subprocess adapters. It covers saved and one-shot push,
piece-budget pause/new-process resume, tracking-only fetch, separate offline
apply, historical payload-free lookup and ambiguous-publication recovery. This
does not establish real OpenSSH authentication, AWS/IAM/TLS, or maximum-scale
behavior. Existing transport/conformance suites remain independent gates.

The same runner accepts `--dml /absolute/venv/bin/dml` to exercise an installed
console script. For an installed wheel, invoke it with that venv's Python and
`PYTHONPATH` unset, supplying the built `lmdb_inventory`, `dml-remote-testrepo`,
`dml-remote-testcas` and `cli-ssh` fixture paths as in the Meson test definition.
The final gate is `scripts/check.sh --quint`; the parallel
[Packaging matrix](#installed-wheel-packaging) repeats this workflow against the
installed wheel.

## Local statistics and compact copies

`quint-maintenance-core` replays [one-call core histories](../spec/maintenance_histories.qnt)
against the public binding. Its [independent rules](../spec/maintenance_rules.qnt)
check committed versus aborted detached rows, transaction-local counts, active
transaction rejection, exact cloned inventories and read-only handle behavior.
The [native maintenance check](repo_maintenance.c) covers engine/fault boundaries.
The separate [installed C consumer](installed_maintenance.c) uses only public
installed headers and the archive, including local tags, typed tracking,
index create/update/get/list/expected-delete, ERROR datum/ERROR node round trips,
aggregate root accounting, schema 1, validated-copy/read-only
retention and successful guarded release.
After [installing the C library](../README.md#install-and-link-the-c-library),
a Unix compiler driver accepting `-pthread` can run it as follows:

```sh
run_dir=$(mktemp -d)
cc -std=c11 -Ibuild/install/include tests/installed_maintenance.c \\
  build/install/lib/libdml.a -pthread -o "$run_dir/maintenance"
"$run_dir/maintenance" "$run_dir"
```

`workflow-maintenance` runs the [public binding and CLI observer](run_maintenance_workflow.py)
with [Quint rules](../spec/maintenance_workflow_rules.qnt), separately from core
replay. It checks JSON/text schemas, Python path/handle/thread boundaries,
key-only accounting on damaged metadata, occupied/source/sidecar path rejection,
intact detached payload and metadata preservation, independent source/clone
integrity checks, and large rooted/detached writes followed by guarded head/tracking
release, explicit GC and actual compact-file shrinkage. Raw inventories, `data.mdb` hashes, external
sidecar hashes and destination files are observed independently; no fixed page
size or platform-specific file size is assumed. The Packaging job repeats the
same suite against the installed wheel and `dml` executable on every OS.

Before implementation, Quint 0.34.0 with TLC/Java 21 completely explored the
[core design](../spec/maintenance_design.qnt) (523,536 distinct states, depth 10)
and initial [workflow ordering design](../spec/maintenance_workflow_design.qnt)
(12,413 distinct states, depth 9). After adding explicit ref release during
implementation, the workflow design was rechecked completely (44,101 distinct
states, depth 12). Five core and three workflow negative controls found expected
counterexamples. Bounds and exclusions are stated in the models:
two object rows, bounded metadata/generations, one source-handle transaction and
one destination; the workflow permits other-process source changes between copy,
validation and publication. These are finite safety checks, not implementation,
crash-durability, hostile-filesystem-race or liveness proofs. Reproduce with:

```sh
quint verify spec/maintenance_design.qnt --backend=tlc --invariant=safety
quint verify spec/maintenance_workflow_design.qnt --backend=tlc --invariant=safety
# Expected counterexample, not a passing implementation check:
quint verify spec/maintenance_workflow_design.qnt --backend=tlc --invariant=safety \\
  --init=controlInit --step=badLiveSourcePublication
```

## External staging administration

`staging-admin-workflow` runs [`run_staging_workflow.py`](run_staging_workflow.py)
against the public CLI, with independent
[`staging_workflow_rules.qnt`](../spec/staging_workflow_rules.qnt) verdicts.
Its 63 observations cover exact completed/temporary counts, byte lengths, report
schemas, issue paths/reasons, full file-removal inventories, stale/missing guards,
quiescence, local transport-option rejection and undefined-remote selection. Full raw native inventories,
`data.mdb` bytes, lock bytes, neighboring files and caller state are observed
independently. Paused filesystem and restricted-SSH pushes survive destination
cleanup and retransmit, including a filesystem receiver with a retained native
base closure. A local filesystem fetch reconstructs the exact saved native
selection even after the source head moves. A paused SSH fetch reconstructs its
live-reachable selection after source cleanup; a subsequent fresh fetch uses the
updated exact tracking guard. Changed-ref keys and values are
checked exactly, including tracking-only fetch. Historical receipt lookup works
after sidecar/caller payload removal and source retirement. Test-only method
patches inject deletion failure and interruption after one unlink; no success
output appears, and reinspection plus a fresh token permits cleanup of the subset.
A patched native-open boundary and non-LMDB marker fixture establish that staging
commands do not open LMDB.

`staging-admin-boundaries` separately runs
[`run_staging_boundaries.py`](run_staging_boundaries.py) with
[`staging_boundary_rules.qnt`](../spec/staging_boundary_rules.qnt). Its 45
observations include digest-valid malformed frames/manifests, name/type grammar,
opaque foreign directories, sidecar/permanent/completed/temporary/ancestor link
containment, path-bound guards and absent/empty no-ops. A real held file handle
exercises POSIX unlink semantics or Windows deletion denial followed by explicit
close/reinspection/retry; Linux results do not count as Windows evidence. These
are observations of the real filesystem, not emulated cleanup. Synthetic controls
also reject unsafe observations. Both suites run in `scripts/check.sh --quint`
and repeat against the installed wheel in `tests/check_packaging.py`.

Before implementation, Quint 0.34.0 with TLC/Java 21 explored the initial
[`staging_admin_design.qnt`](../spec/staging_admin_design.qnt) safety design
(6,700 distinct / 24,480 generated states, depth 11), reaching all 13 observations;
ten independently selected negative actions each produced a counterexample.
After clarifying the then-local-only native recovery with no SSH/adapter wire privilege,
the revised model explored 13,000 distinct / 46,944 generated states, depth 11,
reaching all 14 observations, with all eleven negative controls rejecting
(including complete-but-wrong-current-tip recovery).
Bounds are two pieces, one manifest/temp tree/unsafe-entry class, two path
identities, one cleanup and saved operation, optional historical receipt and
intact/missing/damaged native source. Tokens abstract exact path-bound scans;
validated atomic native publication and operator quiescence after accepted
preflight are assumptions. Interrupted deletion may remove an owned subset.
These finite safety checks do not prove implementation correctness, hostile
filesystem-race resistance, ABA generation identity, crash durability or liveness.

```sh
# Quint 0.34.0+ and Java 21, from a separate temporary evidence directory:
quint verify /path/to/spec/staging_admin_design.qnt --backend=tlc --invariant=safety --search-observations
# Expected counterexample (choose each bad* action independently):
quint verify /path/to/spec/staging_admin_design.qnt --backend=tlc --invariant=safety --step=badPartialPublish
```

Those historical staging-design results predate M4's separately modeled
[reachable-only wire recovery](#reachable-recovery-and-remote-native-maintenance).
For current operation safety and limitations, use the owning
[external staging contract](../docs/spec/incremental-sync.md#external-staging-administration).

## Packed CAS and delta import

The current contracts are [DMLF caller-transaction import](../docs/spec/transfer.md#caller-transaction-dmlf-import)
and [native packed CAS](../docs/spec/cas.md). Repository DMLL/DMLM/pieces remain
separate; old CAS layouts/intents are rejection vectors, not another runtime.
These checks are registered in `scripts/check.sh --quint`:

- `quint-frames-core` runs [`run_frames_core.py`](run_frames_core.py) and
  [`frames_replay.c`](frames_replay.c). Each step observes one public C call;
  [independent Quint rules](../spec/frames_rules.qnt) decide transaction state,
  exact status, committed contents and rollback. `native-file-transfer-boundaries`
  covers every immutable kind, all parents, composite/ERROR dependencies, exact
  framing/EOF, duplicate reuse, maximum records, many-frame streaming and real
  spill/map-full rollback; `native-transfer-faults` adds instrumented failures.
  `frames-python-binding` checks PathLike conversion and the distinction between
  pre-C conversion errors and native failures that poison a usable writer.
- `native-cas-pack-vectors` runs [`pack_vectors.py`](pack_vectors.py) against
  ordinary, fault-instrumented, reduced-map and reduced-index/tail C binaries.
  Independent stdlib zlib vectors check both interoperability directions, raw
  and compressed chunks/indexes, malformed streams and hashes, index/frame
  cross-checking, bounded zip-bomb rejection, exact policy limits, 64-bit offsets,
  verified default/override cache replacement and no-clobber output cleanup.
  Python here is a test oracle, not an installed semantic codec.
- `packed-sync-core-replay` runs [`run_packed_sync_core.py`](run_packed_sync_core.py)
  and [`packed_sync_replay.c`](packed_sync_replay.c) against
  [independent Quint rules](../spec/packed_sync_core_rules.qnt). One-public-call
  histories cover fresh/existing immutable staging, wrong events/counts,
  original-ETag rejection and read-only historical reclassification, missing
  indexes, clean budget pause and sticky stage/close uncertainty. Broader native
  driver, binding, adapter and installed workflows cover fetch and recovery.

Installed-C consumers call DMLF import, codec/index access, source validation and
native planned-pack enumeration through public headers/archive. Wheel checks
repeat the binding/driver/workflow boundary without importing checkout runtime
modules. Package audits require the exact miniz MIT notice, no compression
runtime dependency or vendor symbol exports, no production SQLite and the exact
reviewed native/host surface. Fault hooks remain outside installed libdml.

## Online packed CAS repack

`native-cas-repack` uses [`cas_repack.c`](cas_repack.c), including the public-only
installed CAS fixture, with test-only allocation, LMDB, disk and upload faults.
It checks tag/all-parent reachability, duplicate typed-ID reuse, dead catalog
removal, small-pack coalescing, no-op zero writes, original-ETag conflict and old
snapshot readers. Resource vectors cover byte-for-byte retention of a live large
singleton and compressed all-live pack with at least 8 MiB decoded frames,
explicit import-map exhaustion and many dead-pack indexes without body fetch.

`packed-repack-workflow` runs [`run_packed_repack.py`](run_packed_repack.py) through
real public CLI subprocesses and executable fixtures. Separate
[Quint workflow rules](../spec/packed_repack_workflow_rules.qnt) decide catalog,
reachability, old-reader, count/outcome and wire-order observations. It verifies
zero list/delete calls, at most one metadata CAS, preserved physical packs and
non-catalog metadata, no-op behavior, damaged/missing live packs, failed-close
uncertainty and rejected repository/budget/quiescence operands. Packaging repeats
it against the installed CLI; binding/porcelain and real SDK loopback checks
cover the other public surfaces. Repack needs no quiescence or deletion grant;
physical reclamation remains a separate guarded GC operation.

The finite [packed remote design model](../spec/s3_packed_remote_design.qnt)
checks publication, explicit recovery, online repack/old readers and quiescent GC.
Its source records finite assumptions and bounds. With Quint 0.33.1 and Java 21,
run exhaustive TLC `safety` and each of its six `bad*` transition controls as
specified in the [acceptance architecture](../docs/plans/packed-cas-v1/architecture.md#10-design-safety-evidence).
A negative control must reach an actual invariant violation, not a tooling error;
a positive search with queued states is not complete. This is design safety,
not codec/runtime, liveness, real AWS/IAM/TLS or hostile-filesystem proof.

## Explicit guarded CAS GC

The [native GC service](../docs/spec/cas.md#guarded-gc-planning-and-execution)
also has a C-only installed consumer in `installed_cas.c`/`cas_gc_cases.h`, native
allocator/LMDB/cleanup fault sweeps in `native-cas-metadata`, and
`cas-gc-core-replay` against independent
[`cas_gc_core_rules.qnt`](../spec/cas_gc_core_rules.qnt). Each replay step makes
one public C API call; the dispatcher reports observations and Quint decides
whether they satisfy the contract. `test_cas_gc_binding` independently constructs
canonical token inputs and all-parent fixtures, distinguishes nonretaining
receipts from catalog retention, exercises callback ownership, partial evidence,
strict TTL boundaries and guards, and checks the thin Python endpoint. `cas-gc-binding-allocation` and `cas-gc-binding-memory`
exercise Python allocation failures, retained memory and owned-scratch cleanup.
The wheel audit rejects production SQLite imports.

`cas-gc-workflow` runs [`run_cas_gc_workflow.py`](run_cas_gc_workflow.py) against
real CLI subprocesses, executable CAS sessions and the native core. Separate
[`cas_gc_workflow_rules.qnt`](../spec/cas_gc_workflow_rules.qnt) rules decide
statuses, schemas, logical byte/count reports, exact removed/preserved keys,
local repository bytes and unchanged metadata. Its 62 observations cover complete
catalog retention after head/tag deletion and receipt pruning, explicit
fixture-only catalog removal, orphan-pack reclamation, initialization, legacy
families/foreign/malformed keys, default/deep depth-bound tokens, exact HEAD
size/SHA checks, index/root corruption and independently encoded DMLK data with
an absent external parent. Shallow audit is not closure certification; deep
validation rejects that closure. Pagination covers duplicate/unordered keys,
invalid sizes, empty truncation, repeated cursors and cross-page duplicates.
Real executable faults change/disappear metadata during scanning and after the
first acknowledged delete; denied, partial, lost-ACK and failed-close paths emit
no false success counts. Fresh inspection and a new guard report the remainder.
Historical lookup never lists/deletes. Independent Quint controls reject altered
outcomes, retention sets, counts, depth or mutation ordering. No production repack
API or implicit catalog replacement is exercised. This suite runs in the final
Quint gate and against the isolated installed core wheel.

The [black-box adapter runner](#standalone-black-box-adapter-conformance) adds
independent bounded wire list/delete checks and live-preserving guarded CAS
collection followed by a native fetch/readback; old optional capabilities reject.
The installed split-venv S3 loopback exercises real Boto3/Botocore SigV4
`ListObjectsV2` and one-key `DeleteObject`, denied listing/deletion, lost DELETE
acknowledgement, literal-percent foreign key escaping and adjacent-prefix
containment. Routine operations are audited to make no list/delete calls and
remain usable with deletion denied. Standalone SDK-shaped unit controls cover
continuation/truncation/size/order/duplicate/escape rejection, exact immutable
operands and definite versus ambiguous deletion failures. These are hermetic
observations, not real AWS, IAM, TLS or arbitrary concurrent-administrator evidence.

The following is **historical pre-packed design evidence**, not the current
retention contract or packed acceptance model. Before that runtime implementation,
[`cas_gc_design.qnt`](../spec/cas_gc_design.qnt) was checked with Quint 0.34.0 and
TLC/Java 21: **197,775 generated / 78,895 distinct states, depth 22**, all 15 observations reached. Bounds are three closures with
seven immutable keys (including a shared piece), two heads, a historical receipt,
one publisher/head update/delete, one pruner and an inspected one-key sweep with
partial/unknown interruption. Strong ETags, SHA-256/size validation and truthful
operator quiescence after the final check are assumptions, not locks. All eleven
synthetic `bad*` safety controls found counterexamples. Two mechanistic controls
also found counterexamples: an in-flight publisher in the check/delete gap
without quiescence (`badRaceStep`, `currentPinsPreserved`), and publication after
inspection when the original ETag check is omitted (`badETagStep`, `originalETag`).
The positive model and both mechanistic controls were independently rerun during
cross-review. This is finite safety evidence, not an implementation proof,
liveness/ABA/crash-durability guarantee or versioned-object purge.

```sh
# Quint 0.34.0+ and Java 21, from a separate temporary evidence directory:
quint verify /path/to/spec/cas_gc_design.qnt --backend=tlc --invariant=safety --search-observations
# Expected counterexamples, not passing implementation checks:
quint verify /path/to/spec/cas_gc_design.qnt --backend=tlc --invariant=currentPinsPreserved --step=badRaceStep
quint verify /path/to/spec/cas_gc_design.qnt --backend=tlc --invariant=originalETag --step=badETagStep
# Repeat with --invariant=safety for badNoQuiescence, badToken, badForeign,
# badAbsent, badIncomplete, badLivePin, badReceiptPin, badETag,
# badConcurrentPublish, badPartialSuccess and badDamagedPin.
```

Operational authority is the [CAS retention/quiescence contract](../docs/spec/incremental-sync.md#explicit-cas-garbage-collection),
[bounded adapter IO/IAM contract](../docs/spec/remote-adapters.md#optional-collection-io)
and [CLI schemas/exit codes](../docs/spec/cli.md#guarded-remote-cas-garbage-collection).
The LMDB diagram distinguishes external CAS objects, temporary native LMDB indexes
and scratch repositories from native persisted repository entities.

## Installed C consumers

[`check_installed_c.py`](check_installed_c.py) builds and installs a separate
C-only Meson configuration (`python_bindings=false`, `quint_tests=false`). It
copies maintained C fixtures into a temporary workspace **outside the checkout**
and discovers the installed library with `dependency('dml', method:'pkg-config',
static:true)`. Consumer binaries do not import or link the Python binding;
Python and Quint orchestrate checks only.

With the build tools, `pkg-config` and Quint available:

```sh
python -B tests/check_installed_c.py "$(command -v quint)"
# Or use Node and the explicit Quint entry point:
python -B tests/check_installed_c.py /path/to/node --quint-script /path/to/cli.js
```

The runner verifies the exact C install inventory (archive, public headers,
`dml.pc` and four vendor license notices, including exact pinned miniz MIT bytes),
matching pkg-config/header/library versions, prefix paths containing spaces, public-only metadata and no
checkout/build paths or private vendor-header leakage. It clears
inherited include/link/pkg-config paths. Empty discovery directories, a removed
installed header and a removed archive must fail; restored artifacts must build
successfully. Reused [`installed_maintenance.c`](installed_maintenance.c) exercises
maintenance, native bounded snapshot export against independent scalar/shared-union/
empty stream bytes, no-clobber/selection failures, copied digest lifetime,
native-export-to-batch-import round trips, and single/batch
transfer/receipt boundaries; installed
provenance/fixture binaries run the nine-history Quint process handoff.
[`dependencies.c`](dependencies.c) also runs through installed headers/archive:
all immutable kinds, ordered typed references and all commit parents, truncation
and decoder-status parity, names, copied-ID lifetimes and million-member/parent
records. `native-dependencies` additionally injects allocation failures into a
test-only copy of `object.c` and checks constant cursor state/allocation-free
iteration. Python binding/consumer checks run in `test_native_primitives`.

[`installed_guarded_refs.c`](installed_guarded_refs.c) verifies the additive
[guarded-ref services](../docs/spec/repository.md#selected-raw-reads-and-guarded-updates)
through public-only installed headers and pkg-config: explicit raw absence,
head/index guards, same-name typed isolation, atomic definition/tracking plans,
poisoned-writer rollback and cleared error outputs. `native-guarded-refs` adds
stored-row/proposed-target damage, original-guard precedence, allocation and
storage/cursor/commit faults, complete rollback and allocation-free 256-row
namespace inspection. `quint-guarded-refs` uses
[`run_guarded_refs.py`](run_guarded_refs.py) for one-native-call-per-step live
observations and [independent Quint verdicts](../spec/guarded_refs_rules.qnt);
packaging repeats it against the installed wheel. The bounded
[TLC model](../spec/guarded_refs_design.qnt) abstracts two typed rows, one
serialized caller writer and definition, with each write/commit fault; it is a
design check, not an implementation or transport proof. Binding tests additionally
exercise reentrant integer conversion and bounded host iterable conversion;
`test_native_primitives.py --allocation-faults` sweeps test-only CPython allocator
failures through dependency results and the new batch operand conversion.

[`installed_history.c`](installed_history.c) exercises the
[native history service](../docs/spec/history.md) through installed headers:
first/all-parent order and deduplication, detached rows, zero/finite/unbounded
limits and invalid options. `quint-history` observes the direct binding with one
semantic C call per step; [independent Quint rules](../spec/history_rules.qnt)
distinguish limit from exhaustion, copied rows and missing roots. Packaging
repeats this replay against the installed wheel. `native-history` runs separate
fault-instrumented native objects with allocation/LMDB failures, deep/wide graphs,
visited cycles and damage, limits before unvisited damage, reduced-map/byte
ceilings and owned temporary-directory cleanup. These hooks are not installed.
Porcelain tests additionally compare native copied rows with public Python IDs
and subprocess CLI output; the CLI workflow checks zero without root access.

[`installed_builtin.c`](installed_builtin.c) independently constructs every
builtin profile through the installed generic codecs and exercises all four
fixed handlers, strict graph inspection, named source identity, repeated trace
positions, copied lifetimes, reduced profile limits, recomputation and poisoned
unsupported execution. The [native builtin contract](../docs/spec/builtin.md)
owns limits and diagnostics; recorder and closure authoring remain separate.
`native-builtin` adds test-only allocation/codec/scratch/write faults, corrupt
normal/ERROR dependencies, computation-versus-profile diagnostics, all five
budget classes and poisoned-writer rollback. `test_builtin_binding` checks raw
C/Python-description parity for every handler; `builtin-allocation-sweep` injects
CPython output-allocation failures and verifies copied inspection recovery and
uncommittable evaluate/recompute writers. `builtin-memory-sweep` separately
measures live Python-managed bytes with `tracemalloc`: each raw-inspect,
hydration, evaluate and recompute case warms up 16 times, then runs four batches
of 64 with results released and garbage collected between samples. It permits
at most 32 KiB total live growth and a late-half slope of 32 bytes per iteration.
This complements native Valgrind; it is not an interpreter-wide Memcheck result.
Packaging repeats the binding tests against the isolated installed wheel.

[`installed_calls.c`](installed_calls.c) exercises the installed
[native recorder and closure API](../docs/spec/calls.md) with short per-operation
transactions and application execution outside LMDB. It checks exact named
sources, sorted argument sources/values, repeated ordered positions, returned
nodes, origin captures, closure slots and copied lifetime. `native-calls` adds
independent malformed-profile, cross-scope, duplicate, poison, null/dirty/alias,
read-only-write and budget checks, plus test-only allocation/codec/write/scratch/
cleanup/commit rollback faults. `test_calls_binding` checks native delegation,
Python rollback and creating-thread ownership. `calls-allocation-sweep` injects
CPython result-allocation failures across node/ID/closure outputs;
`calls-memory-sweep` measures 100 warmed-up recorder/closure cycles with at most
64 KiB live Python growth. These scoped checks complement native Valgrind, not
an interpreter-wide leak claim. Packaging repeats the binding tests.

[`installed_manifest.c`](installed_manifest.c) exercises the installed
[native manifest API](../docs/spec/manifest.md): parse/build/iteration,
split/assemble round trips, typed native inventory, deterministic union/per-root
capture and empty delete-only union, without Python or a disposable repository.
`test_native_manifest.py` compares independent byte vectors, every immutable
kind, strict reader/handle boundaries and no-import host adapters; separate
`--allocation-sweep` and `--memory-sweep` modes check copied-result cleanup,
iterator retry and bounded host allocations. `native-manifest` uses test-only
allocation/short-I/O/LMDB fault objects and reduced ceilings; no fault state is
installed. Its separate `manifest_memory` binary supports unsuppressed Valgrind
runs with a reduced test-only map, not a production map-policy change.

[`installed_operation.c`](installed_operation.c) exercises the installed
[`dml/operation.h` services](../docs/spec/operation.md) without Python: complete
intent, seal, binding, state and CAS receipt documents, canonical round trips,
SHA-256 identity, owning lifecycle handles, new-process reload and unchanged
failure outputs. `native-operation` adds
allocation failures across every document and digest, null/dirty/overlapping
outputs and document bounds; its fault hooks are absent from the installed
library. `native-operation-state` separately exercises native lifecycle
allocation, write/fsync/rename and post-install durable-prefix faults, copied or
replaced paths, incomplete/altered evidence and sticky unknown/terminal states.
`test_operation_binding` compares native bytes and digests with independent
stdlib vectors, normalized descriptor/root/pointer/guard arrays, strict saved
spelling, malformed identities and resource limits. It also checks owning Python
handles, new-process reload, no-follow identity, copied/replaced state rejection
and independent POSIX opened-handle identity vectors. The separately
registered `operation-binding-allocation` and `operation-binding-memory` modes
exercise CPython allocation failures/recovery and repeated codec/lifecycle calls
with at most 4096 bytes of retained Python-managed growth. These complement
native Valgrind, not an interpreter-wide leak claim. Packaging repeats the
binding vectors against the isolated installed wheel.

[`installed_admin.c`](installed_admin.c) exercises installed
[`dml/admin.h`](../docs/spec/admin.md) staging and caller-state inspection and
exact-token cleanup without Python, including completed, paused, unknown and
pre-mutation-failed state. `native-admin` exercises no-follow identities,
foreign/corrupt rejection, reduced resource bounds and test-only partial
unlink/handle/allocation/close faults. `test_admin_binding` independently checks
current-v1 token bytes, frozen Python report projection and guarded cleanup;
`admin-binding-allocation` allocates host return storage before mutation, and
`admin-binding-memory` checks scoped retained Python-managed growth. Workflow
faults invoke the instrumented native test binary, not Python deletion policy.
Fault controls are absent from installed libdml and wheels. Linux evidence does
not establish Windows/macOS runtime behavior.

[`installed_cas.c`](installed_cas.c) exercises the installed
[native CAS publication API](../docs/spec/cas.md), copied original-ETag identity,
bounded typed roots, callback scratch validation, absent-only staging and atomic
single/batch/delete-only publication without Python. Its real C-only M22 action
loop invokes native prepare/stage/publish against a separate disk-backed remote,
including actual-write attempt events and clean-close acknowledgment.
It checks exact nonretaining receipts, TTL crossing, selected-source validation,
verified index membership and native planned-pack enumeration, lost original ETag
and uncertain PUT/CAS failures. `native-cas-metadata` adds parser/publication
allocation sweeps, scratch LMDB faults, aliased outputs and reduced-map exhaustion
through test-only objects. `test_cas_binding` uses independent stdlib
packed metadata/receipt vectors, callback failure/cleanup, repository-owner
borrowing and busy-handle checks. Separate `cas-binding-allocation` and
`cas-binding-memory` modes check both snapshot and publication CPython allocation recovery and bounded retained
Python growth; native Valgrind is separate. Packaging repeats the binding vectors.
`test_sync_driver_binding` also checks the live M22/CAS publication bridge,
immutable PUT timeout, original-ETag conflict without refresh and failed close.

[`cas_publication_design.qnt`](../spec/cas_publication_design.qnt) is a historical
pre-packed finite M26 design recheck, separate from current implementation replay
and the [packed design model](../spec/s3_packed_remote_design.qnt). It bounds one
retained root, one candidate piece and one rival metadata writer, distinguishes immutable
staging attempts from metadata-publication markers, and checks no repair before
preflight, original ETag, sticky uncertainty and no staging-only publication ACK.
Strong immutable checksums and native all-parent validation are assumptions;
it establishes no crash-durability or liveness result. Run with Quint 0.33.1:

```sh
quint verify spec/cas_publication_design.qnt --backend=tlc --invariant=safety
# Each negative control must produce an invariant counterexample:
for step in badRepair badRefresh badStageAck; do
  quint verify spec/cas_publication_design.qnt --backend=tlc --invariant=safety --step="$step"
done
```

[`installed_endpoint.c`](installed_endpoint.c) exercises strict protocol
validators and native repository dispatch/publication/receipts through the
[public endpoint API](../docs/spec/endpoint.md), without Python. `native-endpoint`
adds test-only allocation sweeps for creation/request/payload advance and reduced
listing bounds; those controls are absent from installed libdml.
`test_endpoint_binding` checks lifetime, grants, canonical/envelope/payload bounds,
64-KiB streaming and native no-follow reads. `endpoint-binding-allocation` and
`endpoint-binding-memory` check scoped host allocation recovery and retained
Python growth. Maintenance transport tests independently check exact native
receipt projection and two-process pending-upload ownership. Native Valgrind is
separate. Packaging repeats the binding suite and public-only C consumer.
[`installed_sync_outcome.c`](installed_sync_outcome.c) exercises the installed
[session-outcome API](../docs/spec/sync.md) without Python. `native-sync-outcome`
adds test-only native allocation failure; `sync-outcome-core-replay` reports one
C call per step across independent native/Python histories for Quint verdicts.
`session-outcome-workflow` checks real SSH/executable subprocess closure,
timeouts, cancellation and fault cleanup against separate Quint workflow rules.
`test_sync_outcome_binding` checks capsule/thread lifetime and native protocol
projections; scoped allocation and memory sweeps are separate tests. Packaging
repeats the public binding/workflow and installed-C consumers. Native Valgrind
remains separate; no process or fault-control state enters installed libdml.
[`installed_sync_driver.c`](installed_sync_driver.c) exercises the installed
[transport-neutral driver](../docs/spec/sync.md#transport-neutral-driver) with an
actual shared multi-root capture, repository/CAS push ordering, 256-row probes,
missing-piece fetch, pause/resume and native assembly. `native-sync-driver` adds
test-only allocation and scratch failures. `sync-driver-core-replay` checks
independent native/Python histories against Quint, one public C call per step.
`test_sync_driver_binding` independently checks copied/repeatable actions, strict
progress, exact source selection, receipt-only recovery, true first-write hooks,
failed-close uncertainty and thread/handle lifetime; allocation and
retained-memory sweeps are separate.
Existing scalar, batch, filesystem, SSH and CAS workflow suites exercise the same
native action interpreter. Packaging repeats the public binding and installed-C
consumer. Native Valgrind remains separate; no transport or injected fault state
enters installed libdml.
The installed-C runner requires the exact 20-header/26-artifact manifest and
34 checks on POSIX (33 on Windows, where the `nm` symbol audit does not run).
The archive audit rejects exported miniz/mz_/tinfl_/tdefl_ and installed fault
symbols; public repack entry points must be present. Installed `dml.pc` must expose
neither miniz/zlib dependencies nor private headers/defines/checkout paths.

`installed-c-consumers` and `installed-c-harness-controls` are registered in the
Quint Meson suite, so `scripts/check.sh --quint` and its complete-inventory audit
include both automatically. Packaging repeats the installed-C runner and requires
its success report, separately from wheel consumers. Logs, the generated `dml.pc`
and `result.json` are retained under `build/installed-c-logs/` for direct runs
(or the caller's `--log-dir`); temporary install/consumer trees are removed.
Both installed-consumer runners accept `--work-parent DIR` (or
`DML_CONSUMER_WORK_PARENT`) to place their disposable external workspaces under
an explicit existing directory. Private workspace roots are canonicalized before
building (including macOS `/tmp` and `/var` aliases); native API no-follow checks
are unchanged. Checkout-local consumer workspaces are rejected.
A failed rerun removes any previous success report. No relocation guarantee is
claimed for pkg-config metadata. POSIX execution does not establish Windows
runtime verification; disabled Windows CI remains a reported gap.

## Installed wheel packaging

[`check_packaging.py`](check_packaging.py) is the separate CI Packaging job on
active Linux/macOS runners; Windows jobs are currently disabled, although portable
checks are retained. It does not rerun the full C core suite, but does run the
installed-C consumers above. With pip, a C compiler, Python development headers,
Meson/Ninja, `pkg-config` and
[Quint 0.33.1](../README.md#quint-behavior-checks) available:

```sh
python -B tests/check_packaging.py
# Existing log directories are not overwritten; select a new one for a rerun:
python -B tests/check_packaging.py --log-dir build/packaging-rerun-logs
```

The runner accepts `--quint /absolute/path/to/quint`, or `--quint /path/to/node
--quint-script /path/to/cli.js`; `DML_QUINT_SCRIPT` supplies the latter by default.
It configures `build/packaging-check/` with `quint_tests=true` but compiles only
`lmdb_inventory`, `dml-remote-testrepo`, `dml-remote-testcas`,
`dml-remote-testnative`, `cli-ssh`, `dml-test-process-tree` and `admin`. Wheel builds use pip's isolated build
backends by default. For MSYS2 UCRT64, install its toolchain, Python/pip,
Meson/Ninja, meson-python, setuptools, wheel and Node packages as listed in
[CI](../.github/workflows/ci.yml), then pass `--no-build-isolation` to use those
backends instead. Boto3 and its dependencies are still installed into a clean
adapter venv, not supplied by the host.

Checks run outside the checkout with `PYTHONPATH` unset:

- Build both wheels and audit ZIP metadata/payload with
  [`packaging_audit.py`](packaging_audit.py): core has **no `Requires-Dist`
  headers**, exactly its `dml` entry point, reviewed current host modules and
  native extension, and no C development files, tests or extra aliases. Empty
  modules, duplicate private client grammar, same-wheel native feature fallbacks
  and production SQLite inventories reject. The independent adapter declares
  bounded Boto3, not daggerml, and includes its module and console entry point.
  `wheel-audit-controls` in the Quint Meson gate runs
  [`test_check_packaging.py`](test_check_packaging.py) with synthetic
  positive/negative wheels and verifies source/install-manifest agreement.
- Venv A installs only the core wheel with `--no-deps`; every current host
  module must import without Boto3. Native methods must match the exact current
  surface. An obsolete module alias cannot import or execute; private sync
  module execution (`--help`, `push`, `serve`) rejects with public CLI guidance.
  Public console/module help shares one grammar. Installed `dml --json version`
  must match canonical installed package/library versions.
- A also runs all nine porcelain unittest suites (Spike 1 and Spike 2 local
  tags/tracking/remote descriptors), all nine smokes (including M3 native tag,
  M4 executable/CAS tag and M5 descriptor-only consumers), named-remote and public
  descriptor workflows, and one-call public binding replay against installed
  `daggerml`, without importing runtime code from the checkout.
- Venv B installs only the adapter and its dependencies; both adapter/Boto3
  imports must originate there and daggerml must be absent. On **every OS**, the
  installed executable rejects arguments, bad handshakes and invalid targets,
  returns canonical capabilities using offline dummy credentials, and closes
  with the exact frame, EOF and successful exit.
- On **every OS**, A runs the complete installed `run_cli_workflow.py --dml`,
  `run_maintenance_workflow.py --dml`, staging workflow/boundaries, and receipt workflows with Quint verdicts,
  then `check_remote_adapter.py` through the
  native/CAS fixture driver (single/two-target, current batching and strict-v1
  rejection, plus the opaque repository fixture). The migrated incremental
  filesystem/protocol drivers also run through the installed public CLI grammar.
  SSH is a portable executable fixture, not OpenSSH.
- On Unix, A also runs the migrated [`smoke_incremental_sync.py`](smoke_incremental_sync.py)
  for filesystem and installed SDK S3 endpoints, including pause/resume,
  native reuse, source-integrity and exact historical-receipt recovery. Packaging
  passes `--record-bytes 262144`: each of nine payloads spans four native 64-KiB
  blocks. All transfer, reuse, integrity and receipt assertions remain enabled;
  the standalone consumer retains its 8-MiB default.
  A runs [`smoke_adapter_conformance_s3.py`](smoke_adapter_conformance_s3.py)
  against B's installed adapter and the SigV4 HTTP loopback, requiring every
  configured check to pass for both two-target and single-target arrangements. Windows
  explicitly skips this check because its test wrappers need Unix shebangs and
  symlinks; it still runs all portable installed checks above.

Temporary venvs/workspaces are removed; wheels, command/stdout/stderr logs, CLI
observations and Unix S3 reports are retained in the selected log directory. CI
uploads these plus helper Meson logs even on failure. This provides neither
coverage measurement nor real AWS, IAM, TLS or OpenSSH authentication evidence;
real OpenSSH and the full all-backend manual consumer below remain opt-in.
Packaging includes the multi-block filesystem/SDK S3 incremental consumers, their CLI
workflows and public Python synchronization for both endpoint modes.

## Spike 2 M3 explicit native tag transport

[The finite preimplementation model](../spec/tag_transport_design.qnt) bounds one
equal-named head/tag pair, absence/two IDs, one operation ID, serialized atomic
publication or tracking CAS, exact receipt identity and a write fault. The old
closure-validity bit abstracts graph validation; this is not a schema/codec,
crash, ABA, concurrent-reader or liveness proof. Run TLC serially from a temporary
directory with Java available:

```sh
quint verify /path/to/spec/tag_transport_design.qnt --backend=tlc --invariant=safety
# Each must report an invariant violation, not merely an infrastructure failure:
for step in badKindAlias badLostGuard badPartialPublish badReceiptAlias badTagOverwrite badLegacyTag; do
  quint verify /path/to/spec/tag_transport_design.qnt --backend=tlc --invariant=safety --step="$step"
done
```

`quint-tag-transport` replays [one-C-call histories](../spec/tag_transport_histories.qnt)
against actual native tag publication, tag receipt lookup and tracking-tag import;
[rules](../spec/tag_transport_rules.qnt) own exact effects and status verdicts.
Existing native file/incremental boundaries and transfer faults additionally check
actual map exhaustion after partial insertion, allocation/put/commit rollback,
damaged closure/no repair, no-write same-tip tracking, absent-only publication,
shared operation-ID collisions and version-4 absent-field validation. Fault state
is test-only. The standalone installed-header/archive maintenance consumer also
uses all three new native entry points.

`tag-transport-workflow` runs [32 filesystem and 36 deterministic restricted-SSH
subprocess cases](run_tag_transport.py), checked by [independent Quint rules](../spec/tag_transport_workflow_rules.qnt).
It covers same-name kind isolation, exact source pins, full all-parent retention
through GC, no local tag adoption, stale/concurrent tracking CAS, native reuse,
source corruption, paused tag staging inspection/cleanup/resume, old capabilities,
mixed saved identities, wrong-kind manifests, missing executable negotiation and lost reply
with payload-free exact recovery. The [SSH fixture](tag_ssh_fixture.py) is an
explicit deterministic wrapper around the actual installed server, not OpenSSH
or external-host evidence. Packaging repeats this workflow and the
[M3-only installed filesystem smoke](tag_transport_smoke.py), alongside all prior
94 porcelain cases, six smokes and named-remote/binding baselines. No M4–M6 or
full-Spike-2 acceptance follows.

[Real local OpenSSH conformance](smoke_tag_openssh.py) is an additional opt-in Unix
check against an installed wheel, with an external byte relay for lost replies;
no installed method is monkeypatched. It checks actual restricted OpenSSH, not
an external server, AWS, IAM or TLS:

```sh
installed_python -EB tests/smoke_tag_openssh.py --dml /venv/bin/dml \
  --evidence /tmp/tag-openssh.json
```

## Spike 2 M4 executable/CAS typed tags

The historical pre-packed [finite design](../spec/cas_tags_design.qnt) bounds one
equal-named head/tag pair, absence/two IDs, an exact typed receipt, one competing
metadata writer and complete-closure validity. A second scenario checks explicit
GC over three closures sharing a piece, with independent live heads/tags and
retained receipts. Exact capabilities/layout/clean close, strong ETags/checksums,
native complete validation and truthful GC quiescence are assumptions, not
proofs of codecs, crash durability, unbounded concurrency, ABA or liveness.
Both reviewers independently checked TLC safety: **11,233 generated / 175 distinct
states, depth 2, empty queue**. All nine incorrect controls violated safety:

```sh
quint verify /path/to/spec/cas_tags_design.qnt --backend=tlc --invariant=safety
for step in badKindAlias badTagOverwrite badReceiptAlias badPartialPublication \
  badLostCAS badLegacyLayout badDroppedTagPin badDroppedReceiptPin badUnguardedGC; do
  quint verify /path/to/spec/cas_tags_design.qnt --backend=tlc --invariant=safety --step="$step"
done
```

`cas-tags-workflow` executes the unchanged native core and shared CAS engine
against [disk-backed conditional IO](run_cas_tags.py); [Quint rules](../spec/cas_tags_rules.qnt)
judge 31 observations with closed coverage and synthetic rejection controls.
It checks incompatible old metadata untouched, malformed/mixed/foreign-target
retained receipts and pointers, equal-name isolation, absent-only fresh tags,
typed receipt collisions/projection/pruning, original-ETag conflict after a real
competing publication, and packed dedup kind identity. A hot verified index never
certifies or repairs remote bodies: routine publication can reuse the index while
GC independently detects a missing catalogued pack. Every catalogued pack is
retained; receipts retain nothing. Explicit fixture-only catalog removal releases
a pack while historical receipt lookup stays payload-free. Native tracking-tag
receive reads every selected record through both parents without head/tag
adoption. An independently encoded missing-parent DMLK passes shallow membership
but fails deep native closure validation.

`adapter-tags-workflow` checks [72 real executable cases](run_adapter_tags.py)
(36 native-backed repository and 36 packed-CAS) using [independent Quint rules](../spec/adapter_tags_workflow_rules.qnt)
and synthetic controls. Executable head/tag prepare uses a capabilities-only
child with zero metadata/payload HTTP requests and no cache writes; filesystem/
SSH head preparation remains offline. Cases cover malformed local operands,
unsupported native fetch, malformed/old capabilities, old CAS metadata rejection
on execution, and failed prepare close before capture/state/cache writes.
Paused/new-process publication, absent-only same-tip rejection, same-name typed
listing, all-parent/native dedup, wrong-kind manifests/receipts, concurrent tracking
CAS, selected-source corruption, lost committed replies and payload/source-free
historical recovery all execute through real subprocesses. Final native GC retains
only tracking tags. The [M4-only smoke](adapter_tags_smoke.py) repeats 23 selected
attempts against both modes, not full Spike 2 acceptance. Both use portable test
launchers; fixture fault state remains outside installed runtime. The reusable [black-box checker](check_remote_adapter.py)
adds typed tag publication/fetch, exact payload-free recovery, receipt kind,
equal-name head deletion isolation and tag-only full-closure GC retention.
Installed packaging repeats these consumers and the real SDK/SigV4 S3 loopback.
The opaque head-only repository fixture is not native tag evidence. No external
AWS, IAM, TLS, real-host SSH, M5 descriptors or M6 sync-porcelain claim follows.

## Named remotes

`quint-named-remotes` replays [core histories](../spec/named_remotes_histories.qnt)
against the public binding, one native API call per step. Independent
[rules](../spec/named_remotes_rules.qnt) check exact requests, packed metadata
bytes, owned get/list results, committed inventory, uncommitted reads, rollback,
strict orphan/tracking guards, atomic prune/delete/recreate, and metadata-aware
collection. A raw LMDB fixture supplies malformed metadata and a dangling orphan
tracking row. Native `repo_check` additionally covers malformed key/value shapes,
UTF-8/NUL/size boundaries, visitor stop/error propagation, allocation/cursor/delete
faults, real map exhaustion, and transaction poisoning. Fault hooks instrument
only test copies, never the installed library.

`named-remotes-workflow` separately observes the installed
[`daggerml.remotes`](../python/daggerml/remotes.py) helpers. Its
[Quint rules](../spec/named_remotes_workflow_rules.qnt) check canonical built-in and
plugin JSON, duplicate/non-object/runtime/credential rejection, atomic explicit-tip
pruning/removal/retargeting, a fetch committed after inspection, unchanged adjacent
namespaces, DMLL bytes unchanged by definitions, no definitions on import,
and collection with no remote retention roots. These workflows are not disguised
core API steps. Public binding histories additionally check wrong types/handles,
thread/consumed-handle misuse and copied remote results after deletion and close.

The finite [ordering model](../spec/named_remotes_design.qnt) bounds two remotes,
two endpoints and two tips per endpoint, with one tracking name each. Fetch in
that model resolves a saved definition; explicit-label low-level imports are
outside this workflow and orphan labels have their own transition. It checks
`noMixedTrackingHistory`, `noDeleteWithTracking`, `noCreateOverOrphanTracking`,
`remoteNeverRetainsObjects`, and `atomicRetargetOrRollback`. Four independently
runnable bad transitions are negative controls. TypeScript simulation preceded
implementation validation; a subsequent TLC check with Quint 0.33.1 and Java 21
completed with 15,153 distinct states (13,877,441 generated, depth 11), no violation;
each negative control produced a counterexample. These finite-model results are
not exhaustive implementation evidence.

```sh
quint typecheck spec/named_remotes_design.qnt
quint run spec/named_remotes_design.qnt --backend=typescript --invariant=safety \
  --max-samples=1000 --max-steps=30 --seed=2
quint verify spec/named_remotes_design.qnt --backend=tlc --invariant=safety
# Each bad step must fail with a counterexample, not a tooling error:
quint verify spec/named_remotes_design.qnt --backend=tlc --invariant=safety \
  --init=controlInit --step=badRetarget
```

For an installed-wheel replay, use the outside-checkout setup below and also run:

```sh
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/named_remotes_histories.qnt" "$source/spec/named_remotes_rules.qnt" \
  --remote-inspection-fixture --quint-module "$source/spec/ref_histories.qnt" \
  --quint-module "$source/spec/ref_rules.qnt" \
  --quint-module "$source/spec/named_remotes_histories.qnt"
"$consumer_python" -EB "$source/tests/run_named_remotes.py" "$(command -v quint)" \
  "$source/spec/named_remotes_workflow_rules.qnt"
```

## Guarded remote head deletion

`remote-head-delete-workflow` runs 107 public CLI subprocess observations against
filesystem, restricted-SSH pipe, opaque repository, real-native repository and
shared CAS endpoints. Quint owns exact JSON/status/exit verdicts and checks that
only the selected remote head disappears: local heads/tracking, unrelated remote
rows, receipts and immutable staging remain unchanged. Cases include missing and
mismatched heads, malformed/uppercase/absent/omitted guards, optional capability
fallback, raw native dangling-head cleanup, a paused fetch completed after remote
deletion, and retained receipt lookup/resume that does not recreate the head.
Test-only endpoint faults cover lost replies before/after commit, malformed
replies and nonzero close after success/rejection. No fault state is installed.

`remote-head-delete-cas` adds 27 real executable-CAS observations: one original-ETag
write, unrelated receipt/prune races, selected-head advancement/deletion, definite
CAS rejection, failure/close ambiguity, invalid guards, last-head `heads:{}`
preservation, post-delete index-membership rejection for an uncatalogued live
head, and receipt-only validation requiring zero payload. Packed receipts are
nonretaining; metadata-only deletion does not read or repair bodies. Both suites run in the Quint gate and
against the isolated installed wheel during Packaging. Synthetic Quint controls
reject false success, hidden retry, local mutation, receipt/object loss and
unprotected repair.

Before implementation, [the finite Quint design](../spec/remote_head_delete_design.qnt)
was checked with Quint 0.34.0/TLC/Java 21 (171818 generated states, 50404 distinct).
This is a historical pre-packed design check, not the current CAS retention
contract. Its final audit restricted then-existing all-published head/receipt
preflight pins to CAS; M04 replaces those pins with complete pack-catalog
retention and nonretaining receipts. Native GC is outside this historical model. The final model was rechecked: 139348 generated states, 39960 distinct,
depth 11, no safety violation, all 10 reachability observations found. Bounds:
two heads, three immutable closures, two receipts, one publisher/pruner/fetch and
one delete, native-transaction or CAS mode. It assumes atomic storage, strong
ETags and trusted immutable content; this is not unbounded verification or a
liveness proof. All eight negative steps (`badBlindDelete`, `badOverwrite`,
`badLostCAS`, `badRetry`, `badKnownFailure`, `badTracking`, `badObjectDeletion`,
`badRepair`) produced the intended invariant counterexamples. Reproduce with:

```sh
quint verify spec/remote_head_delete_design.qnt --backend=tlc --invariant=safety --search-observations
# Expected failure; repeat --step for each negative action listed above:
quint verify spec/remote_head_delete_design.qnt --backend=tlc --invariant=safety --step=badLostCAS
```

The independent black-box conformance runner covers guarded deletion for native
repository and CAS modes, including absent/mismatch, empty heads, unchanged
receipts/tracking, selected fetch continuation and rejection of missing optional
deletion permission without fallback.
Two new negative controls catch receipt loss and lost mutation acknowledgement.
Installed S3 SigV4 loopback adds success, original-ETag conflict, an unrelated
writer and lost ACK; its wire audit allows only existing GET/HEAD/conditional PUT
and unchanged create-only immutable writes, never DeleteObject/ListObjects.
It uses the unmodified separately installed SDK adapter, not a mocked SDK, and
does not establish real AWS, IAM, TLS or SSH authentication coverage.

## Guarded remote tag deletion

`remote-tag-delete-workflow` checks 78 CLI subprocess observations across
filesystem, restricted SSH, executable native-repository adapters and CAS.
[Explicit histories](../spec/remote_tag_delete_histories.qnt) and
[independent Quint rules](../spec/remote_tag_delete_workflow_rules.qnt) require
exact statuses/output and deletion of only the selected tag row. Same-name heads,
other tags, local heads/tags/tracking, receipts and immutable staging remain
unchanged. Cases cover absent/stale/malformed/missing guards, missing
`tag_delete`, physical filesystem self-target rejection, historical receipt
lookup/resume, and lost replies before/after
commit, malformed replies and failed close after success/rejection.

`remote-tag-delete-cas` adds 24 real executable-CAS observations with unavailable
payload: one original-ETag write, unrelated receipt/prune races, concurrent tag
replacement/removal, definite conflict, invalid guards, last-tag `tags:{}` and
write/close ambiguity. Its [Quint rules](../spec/remote_tag_delete_cas_rules.qnt)
check exact operation order and preserved heads, receipt values and immutable
inventory. Both suites run in the full gate and isolated installed-wheel checks.
Synthetic controls reject cross-kind deletion, hidden retries, local mutation,
receipt loss and immutable deletion. Public porcelain unit/smoke checks cover
tracking-only guards, stale definitions, self/open-target rejection and retained
receipts. The opt-in installed porcelain backend smoke exercises actual OpenSSH
and SDK S3 loopback tag deletion; it does not establish external AWS/IAM/TLS coverage.

Before runtime edits, both teammates independently checked the
[finite design](../spec/remote_tag_delete_design.qnt) with **pinned Quint 0.33.1**,
TLC and Java 21: 2168 generated states, 976 distinct, depth 6, empty queue and
no safety violation. Bounds are four endpoint modes, two tags, a same-name head,
one receipt, three immutable closures, one guarded deletion and one competing
metadata update. Atomic native transactions, strong ETags and trusted immutable
storage are assumptions; this is finite safety evidence, not an unbounded or
liveness proof. All ten negative actions produced genuine invariant counterexamples.
Reproduce serially in a directory outside the checkout (Java must be on PATH):

```sh
nix develop .#quint
quint --version # 0.33.1; Java 21 must also be on PATH.
source_root="$PWD"
cd "$(mktemp -d)"
quint verify "$source_root/spec/remote_tag_delete_design.qnt" --backend=tlc --invariant=safety
for control in badMissingGuard badBlindDelete badRetryUnknown badOverwrite badCrossKind \
  badCapabilityBypass badLostETag badKnownFailure badTrackingDelete badImmutableDelete; do
  # Expected invariant violation / counterexample, not a tooling error:
  quint verify "$source_root/spec/remote_tag_delete_design.qnt" \
    --backend=tlc --invariant=safety --step="$control"
done
```

## Interpreter conformance

`interpreter-conformance` checks the replay tooling itself. The
[independent Node driver](check_interpreter.mjs) runs Quint directly and reads
its ITF output without the replay runner's ITF reader or verdict checker.
[Dispatch cases](../spec/interpreter_dispatch.qnt) specify requests and compare raw
observations from a scripted binding and scanner, including exact calls and
handle identities, cleanup, and parsing valid and malformed bundle bytes.
The normal replay suites still check behavior against the live C library.

[Transport cases](../spec/interpreter_transport.qnt) compile and evaluate the actual
encoder output to check ordering, snapshot multiplicity, defaults, and types.
Generated Quint names and source formatting are not a contract. The Node
process separately checks that the real runner accepts a complete verdict and
rejects a missing step verdict even when coverage and controls both pass; see
[requests](../spec/interpreter_verdict_histories.qnt) and
[rules](../spec/interpreter_verdict.qnt).

To rerun just this test after configuring the opt-in build:

```sh
meson test -C build/core-check-quint --print-errorlogs interpreter-conformance
```

## Push receipt inspection and guarded pruning

`push-receipts-workflow` observes the public CLI against local/filesystem,
restricted SSH fixture, opaque repository adapter, real native repository adapter
and shared CAS adapter. Quint checks exact independently constructed tokens,
JSON/exit contracts, selected-row-only deletion, unchanged heads/unrelated
metadata/immutable files, stale/omitted guards, unknown outcomes before and after
mutation, inspection recovery, repeated pruning, lost historical lookup and
refusal to infer original failure. CAS cases exercise an actual concurrent
metadata writer, near-1-MiB capacity exhaustion/reclamation, historical preflight
pin release and continued live-head damage rejection without staging repair.
Synthetic rule controls reject blind tokens, extra row/head changes and unsafe
post-prune acknowledgement. Packaging repeats this complete workflow against
the installed wheel on every OS; black-box adapter conformance also checks
historical receipt administration without payload/source access.

Core receipt replay remains one C API call per step in
`incremental_native_{histories,rules}.qnt`; application workflows remain separate.
Native boundary/fault checks cover owned output/callback lifetime, malformed
values/keys/unsupported database flags, exact guard mismatch, snapshot isolation,
write poisoning/abort/commit failure, allocation/deletion faults and GC isolation.
No fault state is installed.

Before implementation, Quint 0.34.0 with TLC/Java 21 checked
[`push_receipt_pruning_design.qnt`](../spec/push_receipt_pruning_design.qnt):
127,059 distinct states / 23,084,379 generated, depth 22, no safety violation;
all five observations reached, and `badPrune`, `badCommit`, `badGc` each produced
a counterexample. Bounds are two IDs, two valid exact values plus malformed
metadata, one read snapshot and one serialized staged writer with poison/rollback.
[`push_receipt_cas_design.qnt`](../spec/push_receipt_cas_design.qnt) checked
754 distinct / 2,540 generated states, all seven observations reached;
`badGuard`, `badOverwrite`, `badRepair`, `badAbsence` each produced a counterexample.
Its bounds are two IDs/intent identities, two live closures, one concurrent writer
and one pruning CAS. Strong atomic ETags and immutable validated content are
assumptions; out-of-protocol deletion after preflight and liveness are not claimed.
Pruning is value-CAS, not cancellation/tombstones/generation identity or ID reuse.

```sh
# Quint 0.34.0+ and Java 21, from a separate temporary evidence directory:
quint verify /path/to/spec/push_receipt_pruning_design.qnt --backend=tlc --invariant=safety --search-observations
quint verify /path/to/spec/push_receipt_cas_design.qnt --backend=tlc --invariant=safety --search-observations
# Negative controls: add --step=badPrune (native), --step=badGuard (CAS), etc.
```

These finite design checks complement, not replace, the pinned Quint 0.33.1
TypeScript replay gate and installed-consumer checks.

## Replay the public binding against the installed wheel

After [installing the binding](../README.md#install-the-python-binding) in a
clean virtual environment and building the opt-in suite, run from outside the
checkout with no `PYTHONPATH`. Set `source` to the absolute checkout path and
`consumer_python` to the virtual environment's Python. Use the scanner
executable for the platform (`lmdb_inventory.exe` on Windows).

```sh
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/ref_histories.qnt" "$source/spec/ref_rules.qnt" \
  --init init --init changedInit --ref-inspection-fixture
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/python_binding_histories.qnt" "$source/spec/python_binding_rules.qnt" \
  --python-boundary --quint-module "$source/spec/python_binding_fixture.qnt" \
  --quint-module "$source/spec/python_binding_histories.qnt"
```

The [binding histories](../spec/python_binding_histories.qnt) pass exact Python types to
`daggerml.core`. The adapter passes typed operands such as a two-item tuple as
`py`, `tuple:2`, and its two operands on a `datum_encode` request. Single
operands can use `py:` followed by one token, such as `py:float:1.5`. Quint
checks exception class, native status and diagnostic, Python result shape and
values, and committed effects. Public inspection cases cover schema reads,
head/tracking lists and exact remote filters, guarded tracking deletion, both
integrity result forms, URI canonicalization, all datum kinds (including SET
members and F64 canonicalization), and DAG binding/view metadata access.

For lifetime checks, the history can retain a capsule after close, commit,
or abort (`py:keep:txn`) or dispatch one of those calls to the history's worker
thread (`py:worker:txn`). Binding-only steps create a tracked bytes subclass
(`track_packed`), attach a view backreference (`link_view`), or drop the caller's
reference (`release`, also with a worker operand). These steps do not invoke a
core function; any automatic cleanup comes from the public binding's destructor.
`retain_result` retains an inspection result, and `retained_refs` or
`retained_integrity` observes that same Python object after the transaction and
repository end. Quint checks copied list/ID ownership, finalizer observations,
worker placement, and readback after the owner resumes.

## Exercised behavior

- **Refs:** create-only refs, successful atomic snapshot publication, explicit
  abort, poisoned rollback, and conditional publication. Enumeration covers empty
  and ordered heads/tracking rows, exact remote filters, uncommitted changes,
  rollback, and nonpoisoning filter errors. Guarded tracking release covers matching
  deletion, stale/missing/invalid guards, isolation from local heads, and explicit
  garbage collection after the final tracking root is released. Quint's histories show
  two callers reading the same tip, one moving it and the stale caller aborting.
  Readback closes and reopens the repository before resolving commits and parents.
  With `--ref-inspection-fixture`, the scanner's explicit setup mode seeds a separate
  `ref-damage` repository before applicable histories: canonical schema, dangling
  head/tracking rows, and one wrong-width tracking row. This is external test
  setup, not a replay API step or installed-library injection. Quint independently
  declares the fixture bytes and checks raw-ID visibility/deletion, malformed-row
  read failures, poisoning deletion failures, rollback, and head isolation.
- **Transfer:** golden complete DMLL streams, dependency ordering, malformed
  and thin inputs even over existing objects, unpinned/staged import, absence,
  same-tip retry, stale expectations, non-first-parent fast-forward and rewind
  rejection. Tracking receives permit rewind without changing heads. Local apply
  checks both inspected guards, head creation, no-op and exact inventory changes.
  Typed record exports and version-1 DMLP receipts have separate replay and native
  checks. `test_stream_grammar.py` independently constructs sole-v1 DMLL/DMLM
  bytes for single/shared/empty-delete roots, canonical syntax and resource bounds,
  typed/hash lies and native closure rejection; packaging repeats these checks.
  The [provenance example](../examples/provenance_handoff.c) retains
  request/result execution, return, inspection and guarded publication as a
  separate process workflow, not composite core replay steps.
- **Staged import and collection:** import with or without a retention ref, exact
  rollback of distinct staged results on duplicate refs, stale publication,
  and last-root collection. The histories exercise ref edits before and after
  collection, partial and full sweeps, explicit abort and poisoned commit.
- **Native boundary checks:** separate focused tests exercise raw LMDB corruption,
  map exhaustion, DMLL bounds and exclusive typed-frame output. They inject allocation,
  short reads/writes, ref write, commit and deletion failures. These aren't replay requests and do not emulate core
  operations in the adapter.

## Add a history or operation

Compose existing requests in a `*_histories.qnt` module under [`spec/`](../spec/).
Add a thin Python binding and an argument/result mapping to the shared adapter
only when exposing a new **core function**. Do not add an adapter or a native
replay executable for a new suite. Keep application workflows (such as
publication) as separate requests within Quint histories.

Each `*_rules.qnt` exports `Observation`, `historyVerdicts(observed)`,
`verdictAccepted(verdict)`, `coveragePass(evidence, verdicts)`, and `controlsPass`.
Check exact changes rather than counts where practical, require the histories
that exercise rejection, and retain synthetic controls that reject fabricated
success. Meson can pass local rule imports with `--quint-module`. Encode
arbitrary bytes as lowercase hex in evidence.

## Process integration

### Provenance handoff

Start with [the Quint handoff histories](../spec/handoff_histories.qnt) for the
expected workflow and [the evidence rules](../spec/handoff_rules.qnt) for how a
run is judged.
The histories cover request selection, transfer and restart, no-clobber export,
publication guards and their precedence, and retention through cleanup and
collection. Inspection must report the expected checkpoint and request, and
leave the LMDB data file unchanged even when it rejects a staged result. A
fixture result with a matching lineage but a deliberately wrong scalar shows
that these checks do not recompute the output.

The [process runner](run_provenance_handoff.py) executes the requested steps and
records exit codes, report lines, diagnostics, and filesystem observations. The
[C fixture](handoff_fixture.c) uses public APIs to seed and observe committed
refs and lineage independently of the report. Only bundle paths pass between
handoff roles. Quint—not the runner—checks the observations and requires the
inspection scenarios to be exercised. This is a separate workflow suite; the
core replay above still dispatches one public API call per step.

`provenance-handoff` runs in the opt-in Meson suite. To verify the installed
boundary, [install the C library](../README.md#install-and-link-the-c-library)
and run the same test using only the installed headers and archive. Use the
Python and Quint from the [opt-in environment](../README.md#quint-behavior-checks).
For example, with a Unix compiler driver:

```sh
run_dir=$(mktemp -d "$PWD/build/handoff-test.XXXXXX")
cc -std=c11 -Ibuild/install/include examples/provenance_handoff.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/provenance_handoff"
cc -std=c11 -Ibuild/install/include tests/handoff_fixture.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/handoff_fixture"
python3 -B tests/run_provenance_handoff.py "$(command -v quint)" \
  "$run_dir/provenance_handoff" "$run_dir/handoff_fixture" \
  spec/handoff_histories.qnt spec/handoff_rules.qnt
```

### Recorded transport workflows

Path and SSH request/result handoff use DMLL capture and the current incremental
transport. Generic repository push/fetch/apply are exercised by the unified CLI
and incremental workflow suites, not separate compatibility commands.

#### Recorded scale request by filesystem path

`recorded-scale-path` replays the [path-based workflow](../README.md#hand-off-a-saved-scale-request-by-filesystem-path)
without an SSH process or relay. Its [history](../spec/recorded_scale_path_histories.qnt)
and [rules](../spec/recorded_scale_path_rules.qnt) check that the portable request
can be worked without the requester's plan or private main. A fetch offered the
wrong result must fail before opening its destination, even when the tracking
expectation would admit a write or the destination does not exist. The replay
also checks stale guards, unchanged committed bytes on rejection, and that a
successful fetch changes tracking without moving same-named local heads.
After the worker path is removed, the runner discards the first publication's
stdout, checks refs and the receipt, then retries without any writes.

To replay against the installed wheel, use the
[public binding replay setup](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_recorded_scale_ssh.py" "$(command -v quint)" \
  "$source/examples/recorded_calls.py" "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/recorded_scale_path_histories.qnt" "$source/spec/recorded_scale_path_rules.qnt" \
  "$source/spec/recorded_transport_histories.qnt" "$source/spec/recorded_transport_rules.qnt" \
  "$source/spec/recorded_scale_ssh_histories.qnt" "$source/spec/recorded_scale_ssh_rules.qnt"
```

The [bounded TLC design](../spec/recorded_scale_path_design.qnt) checks result
selection before opening the receiving repository, replacement of the tracking
ref, and rollback. It models one export snapshot and concurrent ref edits,
not LMDB storage or process failures beyond an aborted import. Run it outside
the CI gate with Quint 0.34.0 and Java:

```sh
mkdir -p build/recorded-scale-path-tlc
(cd build/recorded-scale-path-tlc && quint verify \
  ../../spec/recorded_scale_path_design.qnt --backend=tlc --search-observations)
```

#### Recorded scale request over SSH

`recorded-scale-ssh` uses a subprocess pipe relay launching current `dml serve`
to replay the
[recorded scale workflow](../README.md#hand-off-a-saved-scale-request-over-ssh).
The [runner](run_recorded_scale_ssh.py) reports process output, native ref and
object readback, and complete LMDB inventory comparisons. The
[Quint history](../spec/recorded_scale_ssh_histories.qnt) and
[rules](../spec/recorded_scale_ssh_rules.qnt) check the portable closure,
exact selection and staging isolation, successful offline publication, and
unchanged state after wrong request, stale main, plan and tracking selections.
The [bounded TLC model](../spec/recorded_scale_ssh_design.qnt) explores
competing ref edits before the local publication writer lock; it is separate
from replay and is not a model of the network.

`recorded-scale-tracked-receipt` uses the same runner with separate
[histories](../spec/recorded_tracked_scale_receipt_histories.qnt) and
[rules](../spec/recorded_tracked_scale_receipt_rules.qnt). After fetch it moves
the worker offline. It discards the first publication's actual stdout and uses
native reads to check the committed refs and the receipt DAG before retrying.
It checks unchanged inventory and committed bytes on retry and rejection,
including stale guards, each changed receipt operand, malformed receipts, and
mixing receipt kinds. A retry must still acknowledge the original result after
ref replacement and confirmed collection of the old plan, saved main, and
result. A one-shot publication cannot acquire a receipt retroactively.

To replay the receipt history against the installed wheel, use the
[public binding replay setup](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_recorded_scale_ssh.py" "$(command -v quint)" \
  "$source/examples/recorded_calls.py" "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/recorded_tracked_scale_receipt_histories.qnt" \
  "$source/spec/recorded_tracked_scale_receipt_rules.qnt" \
  "$source/spec/recorded_transport_histories.qnt" "$source/spec/recorded_transport_rules.qnt" \
  "$source/spec/recorded_scale_ssh_histories.qnt" "$source/spec/recorded_scale_ssh_rules.qnt"
```

The separate [TLC model](../spec/recorded_tracked_scale_receipt_design.qnt) starts
after fetch with one plan slot, one tracking slot, and one optional receipt key.
It checks atomic first publication and retry safety as other writes replace
refs and collection removes objects. It abstracts away the wire protocol,
immutable object bodies, and manual changes to a retained receipt. Run it
separately from CI:

```sh
mkdir -p build/recorded-tracked-scale-receipt-tlc
(cd build/recorded-tracked-scale-receipt-tlc && quint verify \
  ../../spec/recorded_tracked_scale_receipt_design.qnt --backend=tlc --search-observations)
```

### Native DMLL transfer

- `quint-transfer` and `quint-file-transfer`: one public C call per step,
  golden DMLL inputs, malformed/thin/unrelated closure rejection, unpinned and
  staged import, all-parent guarded publication, tracking rewind and local apply.
- `native-file-transfer-boundaries`: framing/ID errors, map exhaustion after
  forced dirty-page spill, rollback/reopen/retry, and old-history no-repair.
- `quint-snapshot-export`: one native call per step, independent static stream
  hashes/root order/frame counts, empty/scalar/shared union, head/tag selection,
  original guards before target lookup, missing/wrong-type roots, live ancestry,
  non-live retention denial, no-clobber, cleanup and native-import round trip.
- `native-snapshot-export`: bounded private-LMDB traversal, all-parent shared
  closures, deterministic copied roots/hash/counts, cycle/missing/damage rejection,
  scratch/dependency-cursor/allocation/short-write/disk-full/file-and-directory-fsync
  faults, reduced map/count/byte ceilings, 1024-deep graphs and 256-root/wide-parent
  exports. Fault state is compiled only into separate test subjects.
- `test_snapshot_export`: independent exact DMLL vectors, frozen binding shapes,
  copied result lifetime, original selection guards, concurrent source movement,
  live-head/tag-only recovery, reentrant path conversion and closed native scratch
  administration grammar. Packaging repeats it against the installed wheel.
  Its optional `--allocation-sweep` injects CPython failures across argument/result
  conversion, including failures after native file creation; output/scratch cleanup
  and unchanged reader state are checked before recovery. Host-only `tracemalloc`
  compares scalar and 4098-record/256-root capture; it does not measure native
  LMDB maps, resident pages or OS cache.
- `quint-incremental-native`: typed record export, no-clobber/mode/type rejection,
  exact version-1 DMLP metadata bytes, intent collisions and historical lookup/replay
  after collection. Quint owns the inventory and contract verdicts.
- `native-incremental-transfer-boundaries`: byte-exact typed frames, old-reader
  snapshot after concurrent collection, external file survival, oversized records,
  record-local export despite missing/oversized children, corrupt requested IDs,
  exact version-1 receipt layout, and rejection of receipt versions 0, 2, 3 and 4
  by lookup/import, integrity reporting and garbage collection.
- `native-transfer-faults`: allocation failures during file staging and local apply,
  receiver object/ref/receipt write and commit failures, complete rollback, and
  write-free matching receipt/same-tip apply retries. Faults are test-only.

These suites run in `scripts/check.sh --quint`. Golden files are framed from
independently specified bytes outside the native request sequence, never by
calling a removed exporter. DMLB and M1 compatibility suites are removed.

### Incremental repository sync

The current [incremental contract](../docs/spec/incremental-sync.md) is covered by:

- `incremental-sync-filesystem`: new CLI processes, actual frame-body counters,
  cold native inventory after deleting fixture-owned external cache, changed
  snapshot push/fetch, source-independent pause/resume, same-tip no payload,
  stale guards, tracking-only fetch, offline apply and historical receipts.
- `incremental-sync-protocol`: lying availability, deletion/corruption after
  probing, forged typed manifest identity, a thin stream despite native records,
  second-parent ancestry, divergent rejection, M1/capability refusal, cache-option
  applicability and bounded SSH inventory acknowledgment/exit failures. Real
  LMDB head lists exercise exact sorted replies above 1 MiB, clean server
  `invalid_bounds` above the 10-MiB reply bound, and oversized rogue-wire replies
  classified `transport_error` with child reaping. Scalar requests/replies remain
  4096 bytes and batches 64 KiB; CAS metadata remains separately bounded to 1 MiB.
- `incremental-sync-s3`: counted conditional/checksum disk fixture and 29 native
  packed SDK-fixture histories. Independent Quint rules check selected-record
  deltas, same-tip zero payload, cold exact index ranges/hot verified-cache reuse,
  no old-body repair/preflight, nonretaining historical receipts, fresh PUT with
  zero readback and create-conflict PUT with exactly one size/SHA HEAD, checksum/
  absence faults, original-ETag races and lost-ACK recovery after payload/source
  loss. Fetch checks damaged/missing required packs with atomic local rollback;
  complete local closures skip remote bodies. The test-only
  [`incremental_s3_bridge.py`](incremental_s3_bridge.py) supplies byte transport
  to installed `ObjectStoreEndpoint`, not a host planner or manifest bridge. It
  is absent from both wheels; production S3 sessions use `dml-remote-s3`.

The native single-C-call and boundary suites listed above cover the bounded
record exporter and version-1 DMLP receipts. Quint judges replay observations;
application histories do not replace native API replay. Historical pre-packed
finite TLC checks are [incremental_sync_design.qnt](../spec/incremental_sync_design.qnt)
and [incremental_s3_design.qnt](../spec/incremental_s3_design.qnt). Their
[evidence record](../docs/incremental-sync-validation.md) owns historical assumptions,
negative controls and results, not current packed retention or request budgets.
The [packed acceptance model](#online-packed-cas-repack) is checked separately.

For the installed large consumer, build both wheels and install them in **separate
clean virtual environments**. Environment A needs only `daggerml`; environment B
needs `dml-remote-s3` and its declared Boto3 dependency. The main wheel has no
`Requires-Dist` entries and A must not contain Boto3. For example, after building
the wheels into an external `$wheels` directory:

```sh
python3 -m venv /tmp/dml-consumer-a
python3 -m venv /tmp/dml-adapter-b
/tmp/dml-consumer-a/bin/pip install "$wheels"/daggerml-*.whl
/tmp/dml-adapter-b/bin/pip install "$wheels"/dml_remote_s3-*.whl
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_incremental_sync.py" /tmp/dml-incremental-evidence \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3)
```

Use fresh evidence paths outside the checkout and disposable `build/`. The harness
imports shared test helpers from `tests/`; its consumer and adapter children use
`-IB` and installed packages. The test-only PATH wrapper selects B's interpreter
from the console-script shebang (including pip's long-path shell trampoline),
then imports the installed adapter. It does not assume A has the SDK. It patches
the child SDK only: path-style loopback endpoint, dummy credentials, no proxies,
nonloopback SDK egress rejection, and out-of-band assertions checked by the parent.
No fault or endpoint override is installed in either wheel. `--s3-adapter` defaults
to the installed executable found on PATH.

The default first closure exceeds 64 MiB. A changed value adds six frames totaling
1452 bytes to 45 shared frames. The installed filesystem/restricted OpenSSH/SigV4
Boto3 loopbacks independently verify exact all-parent contents and count actual
record/pack body bytes both directions. S3 uses native source-backed packed
plans and exact index ranges, never manifests or mandatory PUT readback. Fresh
SELECT is metadata-only; missing records require verified whole packs, while
complete native local closures skip remote bodies. Source-damage cases use a
receiver actually missing records and require zero local mutation; separate
cases prove complete-local skip. Every prepare makes zero S3 HTTP requests.
The packed fixture independently decodes native output to check 45 initial
records and six new records (1452 decoded frame bytes), then verifies all parents
and payloads through the installed binding. It checks exact created=false PUT/
one-HEAD/no-GET behavior, created=true no post-PUT readback, cold index-only GETs,
warm zero-payload same-tip operations, and explicit low-capacity MAP_FULL without
auto-growth followed by source-free recovery with the caller's larger capacity.
All metadata/pack HTTP bodies and GET/HEAD/PUT counts are recorded. The runtime
`--pack-cache PATH` contains only natively reverified index tails.

The script covers new-process interrupted push/fetch and lost piece/final replies,
selected source changes, no early refs, cold native reuse, corrupt completions,
S3 no-repair/source-damage rejection and metadata-only historical lookup without
source/payload. It does not exercise real AWS/IAM/TLS, remote GC, maximum profile
size, Windows/32-bit large transfers, or constant total RSS. Evidence is retained
outside disposable `build/`; no unrelated data is cleaned up.

#### Installed named-remote CLI loopbacks (opt-in)

With the same split venvs, a normal unprivileged Unix account and working local
OpenSSH prerequisites, run the installed `dml` console script end to end:

```sh
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_cli_loopback.py" /tmp/dml-cli-evidence \
  --dml /tmp/dml-consumer-a/bin/dml \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3 --sshd /usr/sbin/sshd)
```

`--backend {ssh,s3,all}` selects the transports (default `all`). SSH runs a real
private `sshd` with generated host/client keys, pinned known-hosts, disabled
forwarding and a forced command launching **installed `dml serve`**. A test-only
byte relay records actual piece bodies and can discard a durable publication's
reply; it does not monkeypatch the endpoint. Unknown host key, unauthorized client
key and unexpected original command are negative checks. This temporary setup
uses `StrictModes no`; it is not a production SSH configuration recipe.

Both transports cover init and named remote add/list/show, prepare (offline for
SSH, capabilities-only/zero-HTTP for S3),
paused push/resume after source retirement, tip/ls-remote, paused fetch/resume,
tracking inspection, offline guarded apply, changed push/fetch with exactly
**1452 new decoded frame bytes** in the changed closure, and payload-free
historical lookup. S3 transfers immutable packs and metadata-only SELECT, with
whole-body verification only for missing reachable records. The CLI fixture uses
nine 64-KiB values; the separate default incremental smoke above checks a closure
over 64 MiB spanning multiple packs. S3 additionally compares cold/warm verified index tails,
forces overlapping real HTTP HEADs at default 8 and explicit 16/32 workers, checks
serial 1-worker operation, and rejects runtime-option persistence in saved intent
and native remote metadata. Pool sizing supports all 32 allowed HEAD workers.
The shared store checks SigV4 HMAC signing, conditional checksums, service checksum
HEADs and actual request/response body counts. It injects redirect, unrelated CAS,
explicit conditional 409, lost final ACK, stale guards and missing/corrupt
required pack failures; rejected attempts never repair remote bodies. Faults remain strictly in `tests/`.
The stdlib helper's own signature-tampering, atomic competing-writer, body-count,
shebang and swallowed-egress-assertion regressions run in the Unix gate and can
also be checked directly:

```sh
python3 -B tests/test_s3_loopback_support.py -v
```

Optional `--s3-endpoint-url http://127.0.0.1:PORT` repeats the positive CLI workflow
against an extra externally managed local service, such as Floci. Precreate bucket
`dml-full-fixture`; a unique prefix avoids collisions. The wrapper still restricts
SDK requests to that exact loopback HTTP endpoint. This supplementary run does not
infer/check that service's wire bodies, concurrency, signature enforcement or
fault behavior. It is not real AWS/IAM/TLS coverage. The full real-OpenSSH run is
opt-in, not part of the portable Quint gate; Unix packaging runs the filesystem
and in-process SDK S3 variants. The separate reusable adapter checker
is described [below](#standalone-black-box-adapter-conformance).

### Executable remote adapters

[The normative adapter contract](../docs/spec/remote-adapters.md) separates
repository mode from CAS-store IO. `remote-adapters` replays subprocess transport
and shared native CAS workflows against test-only stdlib fixtures, with portable
C launchers for executable discovery. Quint owns the behavior verdicts; Python
reports status, repository changes, wire operations and child reaping. Negotiated
batching requires zero scalar piece probes across preflight, copy, publication
and fetch. Scalar-only peers reject before staging; no unbatched fallback exists.
Scalar manifest probes remain allowed. Repository head enumeration covers exact
replies above 1 MiB within the 10-MiB limit, clean `invalid_bounds` overflow and
raw-wire overflow with child reaping; the independent black-box checker's framing
self-tests cover the same reply limit and unchanged 4096-byte request bound.
CAS metadata retains its independent 1-MiB limit. Quint negative controls reject
regressions in both modes.
`remote_adapter_histories.qnt` owns the selected history set and
`remote_adapter_rules.qnt` owns acceptance. Standalone SDK request/framing tests
are independent of daggerml:

```sh
python3 -m unittest discover -s adapters/dml-remote-s3/tests -v
```

For the installed-wheel boundary, use the clean consumer setup above, run
outside the checkout with no `PYTHONPATH`, and select the platform's launcher
suffix (`.exe` on Windows):

```sh
"$consumer_python" -EB "$source/tests/run_remote_adapter.py" "$(command -v quint)" \
  "$source/spec/remote_adapter_histories.qnt" "$source/spec/remote_adapter_rules.qnt" \
  --testrepo-exe "$source/build/core-check-quint/dml-remote-testrepo" \
  --testcas-exe "$source/build/core-check-quint/dml-remote-testcas"
```

#### Standalone black-box adapter conformance

`tests/check_remote_adapter.py` accepts an arbitrary adapter executable and JSON
target, without fixture trace files, runtime fault knobs or remote filesystem
inspection. It requires an installed `daggerml` consumer (or the build's binding
environment) and no SDK in that consumer environment. For example:

```sh
"$consumer_python" -EB "$source/tests/check_remote_adapter.py" \
  --backend s3 --executable /path/to/dml-remote-s3 \
  --target-json '{"bucket":"disposable-test-bucket","prefix":"conformance","region":"us-east-1"}' \
  --runtime-option head_workers=4 --alt-runtime-option head_workers=2 \
  --mode cas-store --json --report /tmp/adapter-report.json
```

**Use fresh, disposable targets.** The checker writes immutable objects,
`metadata.json`, heads and historical receipts. It explicitly deletes guarded
test heads/receipts and, when optional CAS GC is supported, unreachable test
immutable keys; selected/live and retained history remain protected. It does not
restore remote data. Target JSON omits `backend`. Optional `--wire-target-json` separates
low-level wire probes from workflow publication. If omitted, both layers share
one target; the CAS wire layer finishes with canonical empty incremental metadata
before the workflow starts. `--executable` is optional when the trusted executable
is already on PATH. An explicit executable is exposed through a private child-only
PATH directory, including `.exe` discovery on Windows; it is never run via a shell.
`--mode auto` is the default. Runtime options are repeatable `KEY=JSON` values;
alternative options must retain the same endpoint identity.

The low-level layer checks capabilities/identity, strict canonical frames, binary
payloads/checksums, immutable writes, ordered full-size batches, invalid bounds,
framed rejections and clean close. CAS mode additionally checks absent/current/
stale metadata conditions, bounded whole-prefix pagination and exact one-key
immutable deletion when advertised. The workflow adds inspected/quiescent
collection, live preservation, exact logical counts and post-GC native fetch.
All routine workflow calls are audited to perform no list/delete IO. Its strict
conditional-store profile intentionally
requires `{"published":false}` for a non-null expectation against absent metadata,
followed by independent proof of continued absence. This is stronger than the
[wire contract](../docs/spec/remote-adapters.md#cas-store-mode), which also
permits `write_rejected` for a definite unretried recognized 4xx. Such a rejection
fails this suite's stricter profile; it does not alone establish a wire-protocol
violation. The workflow layer uses fresh consumer processes for
paused/resumed push and fetch, verifies exact all-entity contents independently,
checks guarded and all-parent fast-forward publication, head enumeration (when
supported), historical exact lookup, local-head preservation and offline apply.
`--opaque-repository` visibly skips only divergent-publication rejection for the
transport-only repository fixture; it is not appropriate for a native repository
adapter. Unsupported optional features are reported, not silently assumed.

The portable gate runs `remote-adapter-black-box` against the native LocalEndpoint
wire fixture, the shared CAS fixture (each with separate and shared targets),
current profiles with optional native maintenance permissions denied or CAS
collection capabilities absent, and the explicitly opaque repository fixture.
Separate protocol/workflow controls reject omitted mandatory declarations and
scalar-only peers before staging. `remote-adapter-black-box-controls`
requires broken framing/checksum/immutability/batching/close/identity/CAS adapters
and malformed/denied optional-GC controls to fail (18 negative configurations); `remote-adapter-fixtures` independently checks fixture rejection,
bad-upload preservation and truncated-upload temporary cleanup. Existing Quint
adapter histories remain independent.
These bounded cases do not prove arbitrary adapters, maximum-size transfers,
cloud IAM/TLS or concurrent administrator safety.

##### CI orchestration and process watchdog

The negative-control parent uses [`process_watchdog.py`](process_watchdog.py):
the unchanged 30-second watchdog bounds **inactivity between completed semantic
checkpoints**, not the sum of a late fault's many healthy setup sessions. Only
completed Wire cleanup, validated client workers and passed cases emit timestamped
checkpoints; at most 256 are accepted per checker. Malformed, stale, future, late
or excess progress fails. The checker still uses `--timeout 10` per Wire/session,
its unchanged 30-second worker watchdog, and the unchanged Meson suite deadline.
All 18 faults, exact diagnostics, framing/mutation/lost-reply assertions and
Windows child/HANDLE/staging audits remain active. Reports include elapsed/cleanup
times, worker child exit status and captured stdout/stderr byte counts. The
existing `delete-head-lost-reply` slot runs through a test-only
[`slow_checker_fixture.py`](slow_checker_fixture.py): 1.25 seconds of synthetic
scheduling delay after each passed case makes its healthy prefix exceed the old
aggregate 30-second bound deterministically, without delaying any open session
or worker. Its original exact lost-reply diagnostic must still be observed.

Private capture files prevent inherited stdout/stderr handles from hanging the
parent's pipe readers. A test-only native JobObject launcher assigns a suspended
Windows child before resuming it; POSIX supervision owns a fresh process group.
Watchdog failure terminates and verifies the tree under a separate bounded cleanup
budget, reaps the direct child and retains captured diagnostics. Windows verifies
an empty JobObject within five seconds; the supervisor allows six seconds for
cleanup, with a bounded one-second last-resort wait (Unix process-state probes
also have one-second limits). Cleanup failure is reported, not relabelled clean.
A normally exiting checker with surviving descendants fails; cleanup never turns
a failure into success. Windows distinguishes signaled process handles from live
job members, verifies membership against PID reuse, and releases the reaped root's
handles before waiting for empty job accounting. Unknown membership/access fails.
Unix zombie-only `killpg` EPERM is accepted only after independent proof that no
non-zombie member exists, followed by direct-child reaping and another live-tree
check; a denied live group still fails.
[`test_process_watchdog.py`](test_process_watchdog.py) exercises real slow,
stalled, orphaned and malformed-progress children, including Unix zombie cleanup.
[`test_process_tree_windows.c`](test_process_tree_windows.c) compiles the actual
Windows launcher branch against deterministic API observations: 14 controls cover
retained-root accounting, exact exits 0/1/7, genuine orphans, stale/reused PIDs,
sticky access/query errors, cancellation and bounded teardown. These API stubs
are not substitutes for the real Windows hosted checks. These helpers are not
installed; the runtime adapter protocol and lifecycle assertions are unchanged.

[CI](../.github/workflows/ci.yml) currently runs complete C-core and Packaging
jobs on `ubuntu-24.04`, `ubuntu-24.04-arm` and `macos-15`, each with a 30-minute
job budget. Windows shards, the `windows-core` aggregate and Windows Packaging
are disabled; retained Windows steps and sharding tooling are not runtime evidence.
Core/Packaging artifact names include the workflow attempt number.
[`check_ci_inventory.py`](check_ci_inventory.py) compares Meson's actual slice
listings against the full configured inventory, proves a disjoint exact union
and checks the selected job's completed JSON log for every expected name exactly
once and `OK`. Its retained aggregate mode can cross-check a complete same-attempt
Windows pair when those jobs are restored; no current aggregate job invokes it.
Empty/missing/extra/duplicate/skipped/failed results reject. Every configured
slice must pass; no vendor/test filtering or timeout multiplier is applied. New
suites automatically enter the partition. The default `scripts/check.sh --quint`
runs and audits the full unsliced inventory.

Before implementation the finite
[`ci_reliability_design.qnt`](../spec/ci_reliability_design.qnt) checks cleanup,
finite progress, no false timeout success and complete disjoint sharding. Bounds
are three checkpoints, two idle ticks, one descendant and three tests/two shards,
with separate exit, reaping, reference-release and delayed-accounting states plus
conditional permission denial;
termination assumes weakly fair scheduling and working OS termination. This is
not a Win32, crash, resource-exhaustion or arbitrary-adapter proof. Run safety and
scheduler-conditional termination with Java 21 and the pinned Quint 0.33.1:

```sh
quint verify spec/ci_reliability_design.qnt --backend tlc \
  --invariant safety --temporal terminates
```

Each `--step badUnlimitedHeartbeat`, `badOrphanSuccess`, `badTimeoutSuccess`,
`badShardOverlap`, `badMissingTest`, `badStaleAccounting`, `badPermissionBypass`
and `badHoldingReferences` control must violate `safety`.

For the real installed S3 adapter, reuse the clean split environments above:

```sh
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_adapter_conformance_s3.py" \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3 \
  --work /tmp/dml-adapter-conformance-evidence)
```

This driver (also run by the Unix Packaging jobs) checks both target arrangements against the SigV4 conditional
HTTP fixture using the unmodified installed adapter in environment B, with
`head_workers=4` and alternate `head_workers=2`. Add
`--s3-endpoint-url http://127.0.0.1:PORT` to repeat against an external loopback
service such as Floci; first create bucket `dml-full-fixture`. Unique prefixes
avoid collisions. Both target arrangements are attempted even if one fails;
reports and captured stdout/stderr are retained under `--work`. External-service
wire/signature enforcement is not inferred from the in-process fixture's
observations. No fault/endpoint hooks are installed
in either package, and this is not real AWS/IAM/TLS evidence.

##### Earlier pre-GC S3 validation

The following evidence predates optional CAS GC; its counts and external Floci
result do not validate the new collection profile. D2 evidence is recorded
[separately above](#explicit-guarded-cas-gc); no external service was run for D2.

Local Linux/aarch64 validation used fresh CPython 3.13 split environments: A had
only `daggerml` (no Boto3 or `Requires-Dist`), and B had `dml-remote-s3`/Boto3
1.44.19 (no `daggerml`). Seven installed fixture arrangements, 12 rejection
controls, four fixture regressions, 13 standalone adapter unit tests, six
loopback-support unit tests and the 63-test `scripts/check.sh --quint` gate
passed. Both real-adapter SigV4 loopback arrangements passed all 25 reported
checks, including AWS S3's HTTP 404 `NoSuchKey` response for `If-Match` against
an absent `metadata.json`.

Floci 2.6.0 (`floci/floci@sha256:8e4febf54c41...`) also passed all 25 reported
checks in both two-target and single-target arrangements after `dml-remote-s3`
mapped unretried `404 NoSuchKey` on `IfMatch` metadata CAS writes to
`{"published":false}`. This establishes end-to-end interoperability against that
local emulator only, not emulator signature enforcement, wire byte accounting,
fault injection or real AWS/IAM/TLS behavior.

#### Earlier executable-adapter validation

The slice's local Linux/aarch64 validation passed all 59 adapter cases, 13
standalone SDK/framing unit tests and the complete 58-test `scripts/check.sh
--quint` gate. A clean installed CPython 3.13 wheel repeated public ref/binding
replay and all 59 adapter cases outside the checkout; its METADATA contained no
`Requires-Dist` entries. A supplementary installed CLI smoke covered generic
`--backend`/`--target-json`, ephemeral runtime options and explicit pause/resume.
macOS/Windows, real AWS/IAM/TLS and maximum-size payloads were not verified here.

Before implementation both peers reviewed
[`remote_adapter_design.qnt`](../spec/remote_adapter_design.qnt). Quint 0.33.1 /
TLC / Java 21 checked 834 distinct states (1732 generated), depth 10, with no
safety violation. Bounds: two modes, one head/candidate, two **complete** intent
identities, batches 0–3 against bound 2; checksum/native validation is abstracted,
and trusted immutable-store writers never delete/overwrite completed data.
Each independently runnable negative control produced its intended invariant
counterexample, including the extra batch bound:

```sh
quint verify spec/remote_adapter_design.qnt --backend=tlc --invariant=safety
# Repeat for each action:invariant pair:
# badHandshake:noMutationBeforeHandshake badAtomic:atomicPublishOrNoChange
# badUnknown:postPublishCrashIsUnknown badFetch:fetchNeverCorruptsLocal
# badReceipt:exactReceiptRecovery badBatch:boundedBatch
quint verify spec/remote_adapter_design.qnt --backend=tlc \
  --step=badHandshake --invariant=noMutationBeforeHandshake
```

EOF/crash/timeout/malformed/nonzero after sending publication remain ambiguous,
including after an apparent acknowledgment; explicit exact receipt lookup uses
a new negotiated session. These finite-model results are design evidence, not
proof of the subprocess implementation or real AWS/IAM/TLS behavior. Fixtures
and fault injection are not installed in daggerml or the standalone adapter.
The LMDB diagram was reviewed: no persisted entity/key/retention or depicted
native validation boundary changes in this slice.

### Recorded calls

The [Python example](../README.md#record-two-composed-calls-in-python) uses the
public binding. The [workflow runner](run_recorded_calls.py) launches separate
CLI processes and observes their reports, diagnostics, repository presence, and
changes to `data.mdb`. The [Quint histories](../spec/recorded_calls_histories.qnt)
also request individual native reads and fixture writes on the same repositories.
The [rules](../spec/recorded_calls_rules.qnt) compare CLI reports to independent
native reads of commit parents, tree entries, and producer DAG edges.

On Linux, the 13 wide `recorded-calls-*` entries beginning with `reuse` share four
build-local process-released slots; Meson's outer worker limit still applies.
`DML_RECORDED_CALLS_LIMIT=1`, `2` or `4` selects the slot limit for an invocation.
The nested history pool uses at most four workers and is conservatively divided
by that limit. Waiting counts against each unchanged Meson deadline. Slot files
must remain in place while runners live; do not run concurrent Meson invocations
against the same build directory. [Slot controls](test_recorded_call_slots.py)
exercise real contention, failure, interruption and Meson deadline cleanup.
macOS and Windows retain the original serial registrations pending measurements;
`recorded-calls`, `recorded-calls-durable` and `argument-map-trace` do not opt in.
Every suite still checks its complete histories, Quint verdicts and controls.

For split recording, the runner passes an explicit immutable ID, never the
current pin target. CLI steps can name a prior receipt or use `native:<alias>`
for a native ID. Native ID operands can use `sum:<ref>`, `scale:<role>:<ref>`,
or `plan:<alias>` for prior CLI receipts. Quint checks that two equal-valued
sums remain distinct producers and that read-only reports stay the same after their
pins move or are deleted. For failed writes, Quint distinguishes stale and
missing pins, occupied refs, overflow, and out-of-range input. It checks file
preservation where applicable and uses native reads to verify that candidate
values and refs were not left behind.

The [stored-evidence histories](../spec/recorded_calls_stored_histories.qnt) build a
producer that stores `-17` for `2 + 3`. Inspection preserves that result and a
stored scale result of `-98`; fresh execution with factor 6 instead computes
`-102`. The histories also exercise an unsupported implementation, a result
whose input DAG does not match its equal-root parent, and a literal input used
in place of a sub-DAG edge. The workflow runs in the opt-in Meson gate.

The [one-way bundle handoff](../README.md#compose-from-a-producer-in-another-repository)
exercises the same caller on a second repository through the public binding.
The [outbound histories](../spec/recorded_calls_outbound_histories.qnt) check no-clobber
export, create-only staging, and release guarded by the exact parent and input
DAG. They check that both links survive collection while an unpinned decoy is
swept, and that transferring the stored sum does not change the value consumed.
A separate history truncates a copy of a bundle by one byte, checks that it
publishes neither the staging ref nor any object from its closure, and then
imports the intact bundle. The runner only performs the requested file edits
and reports observations; Quint checks the outcomes.

The opt-in Meson gate runs [durable plans](../spec/recorded_calls_plan_histories.qnt)
and [receipt histories](../spec/recorded_calls_receipt_histories.qnt) under a separate
`recorded-calls-durable` entry, using the same replay runner.

The [return and publication history](../README.md#return-and-publish-a-recorded-scale)
checks exact result export and staging, rejection of a same-valued wrong producer,
and conditional publication to either an absent or an existing `main`. Two scales
of a zero sum share an output node but record different factors. Even when the
exact result is staged and `main` matches, publication rejects the wrong factor
and accepts the same result with the matching expectation. Any rejection must
leave committed bytes unchanged. Success releases the staging ref and leaves both
calls readable after a sweep. The stored-result return history checks that
publication preserves the worker's `-98` and exact report, and that both physical
links survive collection without a source producer pin. The late-guard history
checks that moved and missing staging pins roll back `main` changes and that a
staging alias of `main` is rejected.

The [durable-request history](../README.md#save-a-scale-request-before-sending-it)
starts separate processes for planning, dispatch, work, staging, and publication.
It checks two requests with the same zero-valued sum and different factors, and
rejects a wrong request, stale plan, stale staging selection, and stale `main`
without changing committed bytes. `recorded-calls-durable` verifies that the
captured tip is not exported when unrelated to the request and resumes
publication without the bundles or producer pin. It rejects a future
implementation at work time, and a forged factor or input edge under the
right request parent. Native reads check exact lineage after collection.

The [publication retry history](../README.md#retry-bundle-file-publication-if-its-acknowledgment-was-lost)
checks first publication, a matching retry, rejection under a missing or occupied
key, and a retry after a second publication and collection. The retry must return
the first result ID without changing committed bytes or the newer tip.
`recorded-calls-durable` reads the native receipt DAG, checks each key field
independently, and verifies rollback of tentative receipts. It retries with
all original guards satisfied, then after ref reuse and actual reclamation
of the old commits.

The [abandonment history](../README.md#abandon-a-scale-request-without-publishing)
checks that a late staged result cannot publish after abandonment, no receipt or
`main` appears, and a stale ID cannot delete a replacement plan under the same
name. Removing the replacement leaves the exact staged result intact. The
publication retry history covers the opposite order: a consumed plan cannot be
abandoned, and the publication receipt still acknowledges success.
`recorded-calls-durable` checks abandonment with a moved `main`, invalid and
non-plan selections, exact ref preservation, and explicit collection.

The [reuse history](../README.md#reuse-an-explicitly-selected-local-scale-result)
retains one worker result locally and publishes that same commit through two
exact plans without dispatching more work. Replay rejects stale selections,
a wrong request for a zero-valued sum, and an occupied staging ref even at the
same ID. It also checks that a moved `main` blocks publication but not staging,
that abandonment blocks both commands, and that the original result and
receipt survive unchanged.

The [recorded reuse publication history](../README.md#publish-reuse-with-a-durable-record)
publishes the same result ID first from a freshly staged bundle, then by explicit
reuse. Only the reuse path leaves an inspectable record. Replay also checks
that stale `main` and abandoned plans cannot leave a record, that the result pin
survives, and that `main` still reports the original graph. The separate
[`recorded-calls-reuse` entry](../spec/recorded_calls_reuse_histories.qnt) stages and
publishes a stored result whose execution would overflow. It checks the exact
`main` move and stored proof graph, sweeps an unpinned alternate, and verifies
rollback even when the occupied ref holds the proof the caller would create.

The [implementation selection history](../README.md#select-a-current-scale-implementation)
checks that the default and explicit direct plans have the same ID, then runs
`example.scale.direct@1` and `example.scale.decomposed@1` in separate worker
commands. The recorded calls share arguments and an output node, not request,
call, or result IDs. Replay checks rejection without writes for unsupported
implementations and cross-implementation publication and exact-request reuse,
then publishes and reuses the matching decomposed result. The durable entry
preserves an unknown selector through native transfer but rejects its execution.
The reuse entry checks an exact request parent with the wrong implementation
in the body. The Python boundary suite rejects obsolete `example.scale@1` and
`example.scale@2` and an unknown selector before opening a repository.

The [durable selection history](../README.md#save-a-result-selection-before-publication)
checks that selection works with stale `main`, and that publication through a
new plan still uses the original result after its pin disappears and collection
runs. It distinguishes two selection IDs for the same request and result,
rejects cross-implementation reuse and occupied outputs without writes, and inspects
both the selection and the completed reuse record. The
[`recorded-calls-selection` entry](../spec/recorded_calls_selection_histories.qnt)
transfers a choice without its private plan or prior tip, publishes without
the old result pin, and checks which exact commits the proof keeps after
collection. It also runs select, inspect, and publish against malformed
persisted records with a valid counterpart.

The [execution attempt history](../README.md#distinguish-two-executions-of-the-same-request)
executes the same saved decomposed-scale request twice in separate worker processes and
transfers the two distinct attempt commits. Both retain the same result ID
printed by `work-scale`. The runner uses exact native ref deletions as fixture
steps to simulate another writer. Quint checks rejection without writes after
the attempt or selection pin is replaced by a same-result occurrence and checks
publication from the surviving choice after collection. The selection entry
checks that reusing the same UUID produces the same attempt, reads the ordered
native parents and literal fields, distinguishes malformed nested records and
UUIDs, and checks reachability with the proof as the sole root. The
[`recorded-calls-python` histories](../spec/recorded_calls_python_histories.qnt) call the
example functions directly with values the CLI cannot pass. Quint checks the
exception and diagnostic, that the function never converts the path, and that
the repository is not created or changed.

The [versioned attempt selection history](../README.md#record-a-new-version-of-an-attempt-selection)
executes new attempts after the initial choice, adopts independently on two
branches, and explicitly reselects the original attempt on a descendant.
Replay checks exact version matching even when two versions select the same
attempt, rejects an occupied ref without writes, and reads reuse records for
the different choices after the attempt pins are removed and collection runs.
The separate [`recorded-calls-adoption` entry](../spec/recorded_calls_adoption_histories.qnt)
checks adoption after abandoning the plan, native parent order, and retention
through the adopted version after collection. It runs adopt, inspect, and
publish against malformed stored chains and inspects a valid chain of 1,025
alternating adoption links.

The [intent policy history](../README.md#set-a-reuse-default-for-the-scale-intent)
checks both defaults and overrides using the real CLI. It distinguishes a
missing selection from a moved selection, checks that fresh routes ignore a
moved slot, and verifies that reuse reports the original attempt and leaves no
live plan. Replay checks atomic rejection and decision readback after
collection. The separate [`recorded-calls-policy` entry](../spec/recorded_calls_policy_histories.qnt)
reads the captured prior `main` and ordered policy decision parents natively,
checks distinct decision IDs for equal intent, and exercises malformed
persisted policies and decisions.

The [implementation default history](../README.md#choose-an-implementation-from-a-pinned-intent-definition)
checks that pinned versions choose independently, an explicit implementation
can still reuse, and an exact but incompatible selection cannot satisfy a
request. It exercises atomic rejection and offline decision inspection. The
separate [`recorded-calls-intent` entry](../spec/recorded_calls_intent_histories.qnt)
checks definition ancestry and malformed stored decisions, and distinguishes
fresh routes that omit selection fields from explicit reuse that publishes the
selected attempt's exact result.

The [supersession history](../README.md#record-advisory-implementation-supersession)
checks that declaring and promoting are separate, that the predecessor can
still reuse its exact selection, and that a supplied knowledge version does
not change the historical decision. The separate
[`recorded-calls-supersession` entry](../spec/recorded_calls_supersession_histories.qnt)
checks exact pins, rollback on occupied output, and historical and supplied
views after transferring decisions and sibling knowledge to a replica without
origin refs. The [`recorded-calls-supersession-invalid` entry](../spec/recorded_calls_supersession_invalid_histories.qnt)
checks malformed stored declarations both directly and as knowledge, and
rejects invalid knowledge operands without writes. The Python boundary suite
retains the short raw knowledge-ID check.

The [multi-input history](../README.md#keep-reusable-results-for-multiple-scale-requests)
checks that exact request keys coexist and one-key adoption preserves the other
entry and the old branch. It covers routing, rollback, and pinned inspection
after collection and after transfer to a replica without input refs. The
[`recorded-calls-table-capacity` entry](../spec/recorded_calls_table_capacity_histories.qnt)
checks a full table, a one-row adoption, and rejection of result-only and
cross-implementation selections. It builds oversized and mismatched table deltas with
native writes, then checks reader rejection and explicit fresh bypass. The
[`recorded-calls-table-scope` entry](../spec/recorded_calls_table_scope_histories.qnt)
distinguishes intent ancestry from equal fields, tests when a table is
consulted, and checks a forged decision whose historical table lacks the key.

The [intent-scoped history](../README.md#share-selected-scale-results-across-implementations-of-one-intent)
checks requested and producing identities independently, exact producer and
signed-factor matching, cross-implementation adoption, and one-key removal. Replay
checks historical inspection on a replica without the original refs. The
[`recorded-calls-intent-table-edit` entry](../spec/recorded_calls_intent_table_edit_histories.qnt)
checks that removal frees capacity without changing the previous table, that
adoption must change the attempt and insertion rejects result-only selections,
and that later removal cannot hide a malformed ancestor. The
[`recorded-calls-intent-table-route` entry](../spec/recorded_calls_intent_table_route_histories.qnt)
reads the exact decision and result parents, rejects swapped plan and table
parents, and checks rollback on occupied decision and table-edit outputs.

The [recorded argument maps example](../docs/recorded-argument-maps.md) uses a
[separate Quint history](../spec/argument_maps_histories.qnt). The same typed map from
literal `42` and returned `42` reuses the original `double.multiply@1` result for a new
`double.add@1` request. Changed keys, types, values, and stale pins are tested
separately. The runner collects CLI reports and an independent LMDB inventory;
Quint checks request, result, attempt, and getter counts, exact ref effects,
and both constructions on a replica containing only the transferred hit ref.
A late decision-ref collision must report the exact `ref already exists`
diagnostic without changing the full native inventory. The fresh request leaves no pending
ref; the selected hit leaves `main` absent. Retrying each with the same
invocation ID and a free decision ref publishes the pending request or the reused result.
The same history then adopts a `double.add@1` attempt for the `42` map. Its getter
reads the returned `42`, not the literal read by `double.multiply@1`. Quint checks both
rows before and after adoption. An attempt to re-adopt the current selection
must fail without changing the native inventory. Removing `42` leaves a pending miss on that key; `43`
still routes to its original producer. After both edits and `main` updates,
inspecting the old hit must reproduce its complete pre-edit report.

Pending requests then exercise `work` failures. `double.multiply@1` rejects a missing
or STRING `x`, or a result outside the signed I64 range. `add@1` reads a valid
`a` before encountering a missing or STRING `b`. Quint checks each diagnostic
and the unchanged full native inventory: the pending request, its decision, and
`main` retain their targets, with no partial attempt, result, or getter record.

Three `add@1` requests separate key spelling from insertion order. `a=13, é=29`
produces the same MAP ID with composed or decomposed `é`, in either tested order.
Changing only the spelling preserves the construction ID; reversing the inserts
changes it. The history spells UTF-8 key bytes in hex, and the runner decodes them
only for the CLI arguments. Supplying both spellings together, with equal or
conflicting values, must report `request: duplicate canonical argument key` and
leave the full native inventory unchanged. The conflicting request starts with a
new singleton map so a partially committed first insert would be visible.

A returned argument pins an attempt, not its value or result commit. Two `add@1`
requests (`13 + 29` and `12 + 30`) return `42`; executing the first request twice
also yields two attempts with the same result commit. Neither alternative attempt
can pin the original ref. Both stale pins must report the exact mismatch and roll
back the preceding literal insert without changing the full native inventory.
Changing only the pin to the original attempt lets the request succeed. Quint checks
that the inspected `x` argument and the subsequent `double.multiply@1` getter name that attempt.
The same history rejects obsolete `double@1` and `double@2`, unknown double
implementations, and unsupported `add@2` without changing objects or refs.

At the request-size boundary, a fresh `add@1` decision retains all sixteen named
literal arguments and points to the published pending request. Adding a new
seventeenth argument must report `request: expected up to sixteen named arguments`
without a receipt, new refs, or any change to the full native inventory. The extra
argument is first in the CLI list so even a partial insert would be visible.

The live-table boundary uses seventeen distinct MAP keys backed by returned
attempts. Quint checks all sixteen key-to-attempt pairs in the full table.
Inserting the seventeenth key must report
`update-table: insert requires an absent key and room in the table` without a
receipt, new refs, or any change to the full native inventory. After removing
one row, the same insert and output ref succeed against the reduced version.
Quint checks the exact mappings in both new versions and confirms the earlier
full version remains unchanged.

The [budget replay](../spec/argument_map_budget_histories.qnt) uses the same CLI
runner in a separate suite. It reaches 63 distinct attempts through four
disjoint groups of pinned returns. An `add@1` request pins all four group attempts and uses the
first one twice, so work adds exactly one more reached attempt. Quint checks
the pending source pins and the resulting getter links. A new request cannot
use that 64-attempt result as a source. Replacing the repeated pin with a
sibling that shares its request and result also reaches 64 distinct attempts
and leaves no slot for new work. Both requests must report
`request: too many reached argument-map attempts for a new invocation`, with
no receipt, new refs, or changes to the full native inventory. Each starts with
an unused new literal so a partial insert would be visible.

The [poisoned-table replay](../spec/argument_map_poison_histories.qnt) first confirms
that `42` is a hit against a clean table. A test-only native fixture then
inserts the distinct `43` MAP key with the attempt for `42`, and records a
later removal of the `43` key. Quint checks the recorded edits and their
parents. Lookup of `42` against either version must report
`request: selected attempt does not match the table intent and argument MAP`,
with no receipt or change to the full logical LMDB inventory. `fresh` ignores
both an exact and a stale pin to the poisoned history: each decision publishes
a pending request without a table parent or a change to `main`.

The [request integrity replay](../spec/argument_map_request_integrity_histories.qnt)
inspects two valid requests for `x=42` and `x=43`. A test-only native fixture
copies the first request, replacing only its root with the second request's
well-formed MAP. Quint checks both MAPs and the preserved construction,
bindings, and parents. CLI inspection must report
`inspect: request argument MAP differs from its construction`, with no
standard output and no changes to the full logical LMDB inventory. The
original request still returns the same inspection report.

The [returned-source replay](../spec/argument_map_returned_source_histories.qnt)
records two `add@1` attempts with distinct result DAGs that both return I64
`42`. A test-only native fixture copies a request pinned to the first attempt,
replacing only the construction's source link with the second result DAG.
Quint checks that the stored attempt parent, origin and MAP stay the same. CLI
inspection must report `inspect: returned source does not match the selected attempt result`,
with no standard output and no changes to the full logical LMDB inventory.
The original request still returns the same inspection report.

The [trace replay](../spec/argument_map_trace_histories.qnt) follows a linear 64-deep
returned-source chain, reading the ordered native parents at every link before
inspecting the tip. It also copies a getter trace to a request with the same
MAP but a different construction, then requires `inspect` to reject the
stored mismatch without changing the native inventory.

The [current scale identity replay](../spec/recorded_calls_identity_histories.qnt)
checks both direct and split-factor decomposed implementations against literal
independent expectations. It retains a deliberately non-arithmetic sum record
(`a=2`, `b=3`, stored result `-17`), signed-I64 bounds, zero/negative factors,
and overflow rollback. Matching result nodes do not erase distinct exact
request and result commits.

The [current built-ins replay](../spec/builtins_histories.qnt) runs the
[installed-module workflow](../docs/internal-builtins.md): the immutable choice
pins the sole keyed `map/get/v1`, equal MAPs with different source nodes reuse
only the original ordinary result, and a changed MAP runs a new attempt. Quint checks native
commit counts, full-inventory rollback on late ref collisions, and distinct
requested and producing edges. A read-only CLI verifies the transferred hit
closure and rejects an equal-value source-trace graft. Unit controls reject
the removed promotion and compatibility commands and historical ordinary
implementation pairs without creating aliases.

The separate [built-in primitives replay](../spec/builtin_primitive_histories.qnt)
requests Recorder, NodeOperations and Inspector calls on the public Python
binding. It checks sole keyed-handler entry, rejection of `map/get/v2` and
unknown executable pairs while preserving inspectable URI data, exact stored and reported
edges, and independent profile forgeries written by single-call native steps.
The handler-entry observation now records the native `builtin_evaluate` boundary;
offline inspection forbids evaluate/recompute and Python authoring calls.
Other histories check typed argument rejection, canonical keys and NaN bytes,
transaction rollback, and distinct profile IDs versus repeated call positions.
The separate [live scope replay](../spec/live_scope_histories.qnt) uses the same
runner. It checks built-in handle opacity, value access after exit, rejection
of foreign and fabricated sources, and rollback after recorder reentry.

The [finite design model](../spec/recorded_builtins_design.qnt) checks routing and exact
source/trace association separately from native encoding and arithmetic:

```sh
mkdir -p build/recorded-builtins-tlc
(cd build/recorded-builtins-tlc && quint verify ../../spec/recorded_builtins_design.qnt \
  --backend=tlc --search-observations)
```

Use Java and Quint 0.34.0 or newer for this standalone design check. Confirm
that all observations were reached; a checker exit alone is not coverage.

The [composed node calls replay](../spec/composition_histories.qnt) validates a
[recorded add-to-double workflow](../docs/composed-node-calls.md) with eight
requests and six published attempts. It checks that repeated and swapped adds
converge on the same downstream MAP value, that reused work retains its original
producer and trace, and that changed inputs cause fresh work. Work with an occupied attempt ref
reports the exact collision and leaves the full native inventory unchanged,
both before `main` exists and after it points to a previous result. Each retry
uses the same request and attempt ID at a free ref, publishes the result and
both getter calls, and creates or updates `main`. The replay also checks
read-only inspection of a transferred hit and rejects inconsistent producer
pins and input source edges. On the original composition, `request-double`
rejects reuse with the invocation ID that would recreate the producing request.
Separately, `inspect` rejects a copy of a valid transferred hit whose first
parent was replaced with the selected attempt's producing request. Both commands
must report the identity error and leave the full native inventory unchanged.
A separate history checks I64 overflow in add
(`MAX_I64 + 1`) and double (`MAX_I64 * 2`). Each work command must fail with
`work: int too big to convert` and leave the full native inventory unchanged.
The rejected add leaves `main` absent. The rejected double leaves `main` at the
successful `MAX_I64 + 0` add result and leaves the double decision pending.
A separate history replaces the first getter's literal key with a named
source of the same STRING value. Quint checks the stored source and return
value, requires `compose` to reject the wrong path without changing the native
inventory, and retries with the genuine attempt at the same output ref.

The [finite composition model](../spec/recorded_composition_design.qnt) covers producer
pins, atomic decisions, rollback, and requested versus producing history. It
models IDs and fixture values, not the native encoder or Python arithmetic.
Run it with Java and Quint 0.34.0 or newer; confirm all 18 observations are reached:

```sh
mkdir -p build/recorded-composition-tlc
(cd build/recorded-composition-tlc && quint verify ../../spec/recorded_composition_design.qnt \
  --backend=tlc --search-observations)
```

The [closure-bound dependency replay](../spec/closure_histories.qnt) checks eight
requests and four successful fresh attempts in the [scaled-sum example](../docs/closure-bound-dependencies.md).
It distinguishes captured scale-source origins from the full-MAP reuse
key, while both captures retain the sole keyed getter, validates a selected attempt even on a miss, and inspects transferred
history while rejecting capture and original-history grafts. Replay rejects a
reuse request with the producer's invocation ID, work with an occupied attempt
ref, and separate I64 subtotal and product overflows. Each rejection leaves
native storage unchanged. After the collision, replay retries with the same
attempt ID at a free ref and checks the result and getter trace. For overflow,
replay checks the exact stored operands and the distinct CLI diagnostics.
A separate history checks two stored records: invocation arguments that
try to override the captured scale, and a producing trace for swapped inputs
that uses the same current getter. The trace mismatch must reject even on a capture-key
miss; the genuine selection gives a pending request at the same output refs.
The no-bind history observes the binder and logical callable enter during
work, then inspects the same attempt. Inspection returns the stored 84
without entering either one or changing the native inventory.
Direct Python steps reject bool, float, and out-of-range I64 values in captured
scale and invocation arguments before path conversion, with inventory unchanged.

The [finite closure design model](../spec/recorded_closures_design.qnt) checks three
captures, two equal-sum MAPs, one historical attempt, and at most one new
request and execution per path. It treats arithmetic values and IDs as
fixtures and does not model the native encoder or process lifecycle. Run it
with Java and Quint 0.34.0 or newer; confirm all 22 observations are reached:

```sh
mkdir -p build/recorded-closures-tlc
(cd build/recorded-closures-tlc && quint verify ../../spec/recorded_closures_design.qnt \
  --backend=tlc --search-observations)
```

The [captured ordinary call replay](../spec/ordinary_histories.qnt) exercises the real
[synchronous example](../docs/captured-ordinary-calls.md): captured targets
survive changing defaults; an outer hit skips both children; an inner hit
keeps the new request's add source and the old producer's original add source.
It also checks retained prefixes after failure and read-only transferred
inspection. A separate pinning history moves the double selection with a native
write transaction after add commits and before double starts. Quint checks that
the live call still uses the original producing attempt. The execution history
records in-process adapter entries and object identities. Quint checks one
outer call, add on the original arguments node, and double on the exact MAP
made from add's returned node. An outer hit executes no adapters. On an inner
hit, add runs once and the outer callable invokes double's slot with the new
MAP, but the double adapter does not run. Inspection of either hit executes no
adapters and leaves storage unchanged. If the required double selection is
pinned to an absent ref, the call stops at the double slot without running the
double adapter, retains add's result, and leaves `main` unchanged. An
overflowing add never reaches double, keeps only the start phase, and leaves
`main` on the earlier successful call. Replay checks these live observations
alongside native records and inspection. A separate history rejects an outer
reuse request that repeats the producer's invocation UUID: storage stays
unchanged, the output ref stays absent, and `main` stays on a later call.
Retrying at the same output ref with a different UUID succeeds, moves `main`
back to the selected producer, and reports distinct requested and producing
provenance. The ref-alias history rejects an output that shares the capture
ref, `main`, or an absent double-selection ref. Each rejection leaves native
storage unchanged. Retrying at the same output with a distinct absent selection
records fresh add and double attempts and publishes a new result. The
callback history passes a distinct equal-valued node to the guest callback,
checks that the caught error poisons the live session, and calls escaped
callbacks after exit from both poisoned and previously healthy sessions.
The rollback history observes two failed writes after real ref updates in
the writer: the double-phase output update and the final `main` update.
Each failure restores the full inventory at the last committed phase.
Direct Python invocation rejects bool, float, and both out-of-range I64 values
before path conversion, with inventory unchanged.

The [finite ordinary call model](../spec/recorded_ordinary_design.qnt) bounds each
path to one new outer request, two call slots, two capture origins, four MAP
values, and one historical success. It checks pinning, ordered publication,
rollback to the last committed phase, and requested versus producing history.
It uses symbolic IDs and an overflow sentinel; it does not model encoding,
Python handles, or processes. Run with Java and Quint 0.34.0 or newer and
confirm all 15 observations are reached:

```sh
mkdir -p build/recorded-ordinary-tlc
(cd build/recorded-ordinary-tlc && quint verify ../../spec/recorded_ordinary_design.qnt \
  --backend=tlc --search-observations)
```

The [implementation-bound replay](../spec/implementation_bound_histories.qnt) opts in
through the same CLI. Quint checks exact A and B closure links and distinct
origin captures with the same keyed getter, B reusing A despite new input
sources, B running fresh, B requesting double but reusing A's double, and A
still running after defaults move. It verifies
actual entries into the common facade and adapters, exact pin and MAP-miss
rejections, rejection of a grafted equal-value source, and identical read-only
inspection of the transferred hit without its source repository.
The [live scope replay](../spec/live_scope_histories.qnt) checks the same facade
through public Scope and Recorder calls. Quint compares object identities and
adapter entries, checks poisoned and ended scopes, and matches the recorded
call to the exact prepared argument DAG and pinned getter binding.

The [finite routing model](../spec/recorded_implementation_bound_design.qnt) covers two
capture origins of the current implementation, three MAP values, two source ledgers, one retained A
success, and one new call with two leaf positions. It assumes atomic batches
and validated native histories, and does not model native encoding or resource
limits. Run with Java and Quint 0.34.0 or newer and confirm all nine observations
are reached:

```sh
mkdir -p build/implementation-bound-tlc
(cd build/implementation-bound-tlc && quint verify ../../spec/recorded_implementation_bound_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the split-call design with TLC

The [design model](../spec/committed_calls_design.qnt) has two same-valued producer
commits with distinct DAGs, two movable producer pins, one disjoint create-only
result ref, and two classes of factor (valid or overflowing). It models each
workflow write as one transaction and allows other writers to change pins only
between transactions. It checks safety, not liveness, and abstracts away
native writes, malformed records, garbage collection, and ref-name aliases.
The replay and focused tests check those parts of actual behavior relevant to
this example, including the case where a result ref aliases a producer pin.

Run this design check separately from CI, with Java and a Quint CLI supporting
TLC observation search (for example, Quint 0.34.0):

```sh
mkdir -p build/committed-calls-tlc
(cd build/committed-calls-tlc && quint verify ../../spec/committed_calls_design.qnt \
  --backend=tlc --invariants pinsRetainProducers retainedAndConsistent scaleRefAndObjects \
  --search-observations)
```

Both producer selections, stale and missing pin rejection, overflow, duplicate
publication, and readback after pin release must be reachable. TLC checks this
finite design; [runtime replay](../docs/validation-policy.md#design-with-tlc-validate-implementation-with-replay)
checks the implementation on selected histories.

#### Check the one-way handoff design with TLC

The [handoff model](../spec/recorded_handoff_design.qnt) has one planned sum and one
same-valued decoy with distinct IDs, a fixed factor, distinct worker refs, and
abstract immutable closures. Source pin movement or collection can interleave
between pin selection and export; worker writes each use one transaction.
The model checks safety, not liveness. It abstracts away wire parsing,
filesystem errors and native corruption.

```sh
mkdir -p build/recorded-handoff-tlc
(cd build/recorded-handoff-tlc && quint verify ../../spec/recorded_handoff_design.qnt \
  --backend=tlc --invariants exactExport atomicStage exactScale guardedRelease retainedAndInspectable \
  --search-observations)
```

The observations include a decoy staging successfully but failing selection,
release rejecting a moved pin or mismatched result, and readback after the
producer pin is released and collection removes the decoy. The design check
runs separately from CI.

#### Check the return and publication design with TLC

The [return model](../spec/recorded_return_design.qnt) starts with immutable worker
fixtures: two scales of the selected producer with different factors, and three
results with incorrect parent, input DAG, or application shape. Each publication
chooses a request factor independently of the selected result. Worker pin changes
and collection can interleave between selection and export. Source writes are
serialized. The model checks main's conditional create or update and the expected
staging deletion as a single transaction, including modeled aborts after each
tentative write. It checks safety, not liveness, and abstracts away malformed
bundle bytes, filesystem errors, and native corruption.

```sh
mkdir -p build/recorded-return-tlc
(cd build/recorded-return-tlc && quint verify ../../spec/recorded_return_design.qnt \
  --backend=tlc --invariants exactExport stageOnly atomicPublish retainedAndReadable \
  --search-observations)
```

Observations include export despite pin movement, rejection after intervening
collection, isolated wrong-factor rejection with absent and existing `main`,
rollback after either tentative write, and readback through `main` alone after
collection. Run this design check separately from CI.

#### Check the durable-request design with TLC

The [request model](../spec/recorded_request_design.qnt) follows one selected plan from
creation through dispatch, worker execution, staging, and publication. It
covers absent or unrelated existing `main`, two same-valued sums, two factors,
and well-formed but mismatched results. Immutable closures abstract away the
record and bundle bytes. Each repository write is one transaction; concurrent
writers can move refs between commands. The model checks safety, not liveness,
and does not model storage corruption or recreating a consumed plan.

```sh
mkdir -p build/recorded-request-tlc
(cd build/recorded-request-tlc && quint verify ../../spec/recorded_request_design.qnt \
  --backend=tlc --search-observations)
```

Observations include restart after staging, equal-output substitution, a forged
factor under the correct request, rollback after each tentative ref write, and
readback after collection. Run this design check separately from CI.

#### Check the publication retry design with TLC

The [retry model](../spec/recorded_publication_retry_design.qnt) starts after staging.
It has one retained receipt key, two pairs of pin names, two exact plans with
different `main` expectations, and both matching and mismatching results.
Another writer may move `main` and recreate pins at the same or different IDs.
The model uses abstract immutable closures and treats first publication as one
transaction, independent of whether the caller observes the acknowledgment.
It checks safety only and does not model rewriting a retained receipt or
corrupting storage.

```sh
mkdir -p build/recorded-publication-retry-tlc
(cd build/recorded-publication-retry-tlc && quint verify ../../spec/recorded_publication_retry_design.qnt \
  --backend=tlc --search-observations)
```

Observations include a retry despite a moved `main` and collected objects, a
no-op retry with every original guard satisfied again, conflicts under the
same key, rejection when only `main` matches, and rollback without a receipt.
Run this design check separately from CI.

#### Check the request abandonment design with TLC

The [abandonment model](../spec/recorded_request_abandon_design.qnt) has one original
plan capturing an existing tip, an exact result that may arrive late, one
optional publication receipt, and a reused pin with a different target ID.
Other writers can move `main` between transactions. It checks safety, not
liveness, and abstracts away immutable closures, storage errors, byte-level
validation, and recreating the same name at the same ID.

```sh
mkdir -p build/recorded-request-abandon-tlc
(cd build/recorded-request-abandon-tlc && quint verify ../../spec/recorded_request_abandon_design.qnt \
  --backend=tlc --invariants exactAbandonment onlyPlanRemoved noWritesOnRejectionOrRetry \
  exclusiveConsumption publicationUnaffected --search-observations)
```

Observations include both transaction orders, a late stage, a moved tip, a
matching non-plan ref, `main` pointing to a valid plan, and stale rejection
against a reused pin. Run this design check separately from CI.

#### Check the explicit reuse design with TLC

The [reuse model](../spec/recorded_result_reuse_design.qnt) has two valid plans for one
portable request capturing different tips, two eligible result IDs, malformed
selections, and a vacant or occupied destination. It models ref changes only
between transactions and checks that reuse writes only the new destination,
while publication still checks the plan and captured tip. A receipt is passive
state. The model checks safety, not liveness, and abstracts away record bytes,
ref spellings, native failures, and receipt retry.

```sh
mkdir -p build/recorded-result-reuse-tlc
(cd build/recorded-result-reuse-tlc && quint verify ../../spec/recorded_result_reuse_design.qnt \
  --backend=tlc --search-observations)
```

Observations include a moved `main`, rejection after abandonment, publication
after removal of the original result pin, and separately malformed or stale
selections. Run this design check separately from CI.

#### Check the recorded reuse publication design with TLC

The [reuse publication model](../spec/recorded_reuse_publication_design.qnt) has one
slot for each ref role, three valid plans for the same request with distinct
`main` expectations, two eligible results, and separate malformed or mismatched
selections. Other writers may move or restore pins between transactions. The
model checks safety: atomic publication or rollback, competition for the plan
with abandonment and ordinary staged publication, and retention through both
ordered record parents. It abstracts record encoding and native errors, models
collection as a final readback, and does not model manually replacing the reuse
ref or retrying a publication receipt.

```sh
mkdir -p build/recorded-reuse-publication-tlc
(cd build/recorded-reuse-publication-tlc && quint verify ../../spec/recorded_reuse_publication_design.qnt \
  --backend=tlc --search-observations)
```

Observations include reuse without a change to the `main` target, rollback after
each tentative write, rejection under an occupied ref at the exact record ID,
and readback with the reuse ref as the sole root. Run this separately from CI.

#### Check the implementation selection design with TLC

The [implementation selection model](../spec/recorded_version_selection_design.qnt) bounds
planning and work to direct/decomposed current implementations and one unsupported
selector, with one ref per role. Its numeric labels 1/2 distinguish implementations,
not executable versions. It checks that dispatch uses the saved identity and that each
publication or reuse path requires both the exact request ID and its recorded
implementation. The model also covers stale selections, abandonment, and retry
of a retained receipt. It abstracts bundles, GC, native faults, and ref aliases,
and checks safety, not liveness.

Run separately from CI with Java and Quint 0.34.0 or a compatible release:

```sh
mkdir -p build/recorded-version-selection-tlc
(cd build/recorded-version-selection-tlc && quint verify ../../spec/recorded_version_selection_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the durable result selection design with TLC

The [durable selection model](../spec/recorded_durable_selection_design.qnt) has one
name per ref role, two current implementations, and valid and malformed selection
records. Other writers can move refs between transactions. The model checks
exact pin and request matching, separation of selection from publication,
and atomic publication or rejection. It fixes the historical result-ref name
and abstracts record encoding, transfer, GC, and native failures. It checks
safety, not liveness. The command first checks the invariants exhaustively,
then searches for witnesses to the declared observations.

```sh
mkdir -p build/recorded-durable-selection-tlc
(cd build/recorded-durable-selection-tlc && quint verify ../../spec/recorded_durable_selection_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the execution attempt design with TLC

The [attempt model](../spec/recorded_attempt_design.qnt) uses two current implementations,
two canonical UUID symbols, two worker outputs, and one origin ref per role
plus a second staged attempt. It checks that distinct occurrences can keep the
same result ID, that exact pins and nested request/implementation checks govern
selection and publication, and that occupied outputs or stale guards preserve
committed state. The model searches for publication after collection of the
unselected attempt as well as readback with only the choice or reuse ref. It
abstracts packed records and bundles, UUID syntax, arithmetic, and native
failures. This is a safety check, not liveness or proof of execution.

```sh
mkdir -p build/recorded-attempt-tlc
(cd build/recorded-attempt-tlc && quint verify ../../spec/recorded_attempt_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the versioned attempt selection design with TLC

The [adoption model](../spec/recorded_adoption_design.qnt) bounds the workflow to three
eligible attempts with the same result, a single selection history with two
output refs, and one exact-request plan at a time. It checks adoption and
publication guards, immutable forks, retention through collection, and no
implicit adoption on fresh work. It abstracts ref-name syntax, packed data,
transfer and native faults. This checks safety, not liveness.

With Java and Quint 0.34.0 (the 0.33.1 replay shell lacks observation search):

```sh
mkdir -p build/recorded-adoption-tlc
(cd build/recorded-adoption-tlc && quint verify ../../spec/recorded_adoption_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the intent policy decision design with TLC

The [policy model](../spec/recorded_policy_design.qnt) explores one portable request,
two eligible selection versions sharing an attempt, several unusable slot
states, and at most two decisions. It checks the route table, exact version
matching, rollback, and immutable decision history across policy changes. It
abstracts native framing, UUID generation, dispatch, and collection.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-policy-tlc
(cd build/recorded-policy-tlc && quint verify ../../spec/recorded_policy_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the implementation default design with TLC

The [implementation default model](../spec/recorded_implementation_default_design.qnt)
uses two implementations for a fixed producer and factor, two selection
slots, three valid definitions, and at most two sequential decisions. It
checks that a new definition leaves the old one usable, that implementation
choice precedes the reuse decision, and that rejection preserves repository
state. Ref names, native framing, ID generation, and worker execution are
outside this safety model.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-implementation-tlc
(cd build/recorded-implementation-tlc && quint verify ../../spec/recorded_implementation_default_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the advisory supersession design with TLC

The [supersession model](../spec/recorded_supersession_design.qnt) checks the separation
between declaring supersession, promoting a default, and deciding reuse. It
also checks that a separately supplied knowledge snapshot does not change what
was available at the request's pinned intent version. See the
[CLI example](../README.md#record-advisory-implementation-supersession) for
the on-disk convention. The model abstracts native framing, hashing, evidence
contents, and worker execution.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-supersession-tlc
(cd build/recorded-supersession-tlc && quint verify ../../spec/recorded_supersession_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the multi-input reuse design with TLC

The [multi-input model](../spec/recorded_multi_input_design.qnt) uses two current implementations,
separate intent lineages, exact request and attempt IDs, and a two-key cap to
check insertion, one-key adoption, atomic routing, rollback and pinned
inspection. It abstracts record framing, transfer, collection and worker
execution. Use Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-multi-input-tlc
(cd build/recorded-multi-input-tlc && quint verify ../../spec/recorded_multi_input_design.qnt \
  --backend=tlc --search-observations)
```

The [intent-scoped model](../spec/recorded_intent_reuse_design.qnt) uses two
implementations, three exact input keys, a two-key cap, and a history of up to
four deltas. It checks cross-implementation provenance, one-key updates and rollback,
pinned routing, and historical inspection independent of ref movement. Native
framing, transfer, collection, and worker execution are not modeled. Use Java
and Quint 0.34.0:

```sh
mkdir -p build/recorded-intent-reuse-tlc
(cd build/recorded-intent-reuse-tlc && quint verify ../../spec/recorded_intent_reuse_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the argument-map design with TLC

The [argument-map model](../spec/recorded_argument_maps_design.qnt) uses five
constructions, two active rows at most, and a one-edit, one-request, optional
inspection sequence. It checks that equal typed maps can share a result
without replacing provenance, that changed values/types/keys miss, and that
stale pins, poisoned rows, forged decisions, and late faults do not publish.
It abstracts native framing, execution, and transfer; it does not prove
liveness. Use Java and Quint 0.34.0 and check that all ten observations are found:

```sh
mkdir -p build/argument-map-tlc
(cd build/argument-map-tlc && quint verify ../../spec/recorded_argument_maps_design.qnt \
  --backend=tlc --search-observations)
```

# DML design decisions

This document records agreed direction. It does not specify current behavior or
approve a future API or release. See the [as-built
specification](spec/README.md) for current contracts and the [design discussion
archive](https://github.com/micha/dml/blob/archive/dml-design/discussion.md) for
historical context.

## Native semantic core v1 baseline

**Status:** Completed through M30. The [epic](plans/native-core-v1.md),
[architecture freeze](plans/native-core-v1/architecture.md) and
[source inventory](plans/native-core-v1/inventory.md) preserve the delivery plan
and original producer/consumer assignments. That baseline retained per-record
CAS; the completed packed-CAS successor below replaces it. Current behavior is
owned by the [as-built specification](spec/README.md), not historical target
contracts.

## Native packed CAS v1

**Status:** Implemented. The [completed epic](plans/packed-cas-v1.md) and its
[architecture](plans/packed-cas-v1/architecture.md) and
[handoffs](plans/packed-cas-v1/handoffs.md) preserve M00–M06 scope and acceptance
obligations. [Packed CAS](spec/cas.md) owns current remote metadata, DMLK codec,
verified index caching, native delta planning, online repack and GC contracts;
[transfer](spec/transfer.md) owns caller-transaction DMLF import.

`dml-cas-packed-v1` replaces the old remote layout without migration, fallback or
an old-layout reader. Native libdml owns compression, graph traversal and policy;
Python and the standalone S3 adapter own conversion and host/SDK I/O. Metadata,
packs, verified index tails and ephemeral LMDB scratch add no repository entities.
Packed receipts retain no objects. Online repack never deletes physical packs;
GC requires all endpoint users stopped and offers distinct default and deep
inspection. The core wheel still has no runtime dependencies; private miniz is
not an exported library dependency.

## Python plumbing and porcelain

**Status:** Initial public plumbing implemented. See the
[Python core binding contract](spec/python.md). Broader plumbing remains open;
the implemented authoring/sync/maintenance surface and remaining execution direction
are summarized in [python-porcelain-sketch.md](python-porcelain-sketch.md)
(non-normative). The installed [unified `dml` CLI](spec/cli.md)
now provides explicit local administration and named-remote incremental sync as
an application boundary, not new native repository semantics. Runtime transport
options stay external; `dml` is the sole public sync CLI.

- **C core:** Owns repository semantics. Supported storage primitives—such as
  ref/tag namespaces, guarded tracking-ref updates, and atomic commit/ref
  preconditions—belong in the core, including stale-ref handling and rollback.
  Keep the individual primitives available too. This does not make every
  application workflow a core operation.
- **Python plumbing:** Keep the public binding thin and expose core operations
  directly for debugging, repair, low-level tooling, and core replay. Private
  replay instrumentation does not define the public API.
- **Python porcelain:** Provide the agent-facing authoring API over explicit
  refs, DAGs, nodes, datums, and remotes so semantically invalid repository
  states (such as detached-HEAD commits, arbitrary non-merge multi-parent
  commits, or silent ref overwrites) are unrepresentable, without inventing
  hidden repo-wide `HEAD` state or bypassing C-core transactional guards. See
  the [Python porcelain sketch](python-porcelain-sketch.md) for the current
  spike scope.
- **Validation:** As the public binding grows, use it for Quint core replay.
  Use focused Python tests for Python-specific presentation and lifetime
  behavior. See the [validation policy](validation-policy.md) for current
  testing practice.

The atomic publication example illustrates where semantics belong; it is not
a promise of a new core function or signature.

## LMDB as DML's persistent heap

**Status:** Implemented for the [Python porcelain](spec/python.md#intrinsic-collection-calls).
Calls and provenance-recording projections allocate immediately; inspection stays
read-only. Extrinsic functions remain separate design direction.

Treat LMDB as DML's persistent, content-addressed heap. Its memory-mapped
[packed records](spec/records.md#packed-representation) are the authoritative
object graph. A Python `Node` refers to a repository and a stored object by ID.
Python can use temporary memory for conversion, but does not keep a second graph
of cached datums, provenance edges, predicted IDs or plans for later writes.

- **Inspection** reads existing records. For a LIST node `x`, `x.value[0]`
  decodes the value and indexes the resulting Python list. It creates no DML node.
- **Authoring** stores or reuses a complete node before returning it. `x[0]`
  constructs a projection with edges to the container and selector. Like any
  function application, it returns a fulfilled node with a real identity, not
  an expression awaiting a later `put` or `commit`.
- **Retention** is separate from allocation. An active builder's
  [index ref](spec/repository.md#index-refs) keeps its work reachable. Outside a
  builder, `y = x[0]` is valid in a writable repository but creates no retention
  root. The projection references `x`, not the other way around. Keeping `x`
  reachable or holding the Python handle `y` does not protect the projection.
- **After collection**, dereferencing a missing node (for example, `y.value`)
  raises `NotFoundError`, even if its result datum still exists. Use the normal
  repository lookup; do not reconstruct the node or return a cached value.

An explicit way to temporarily prevent GC could be considered later. This
model does not require a GC lock.

## Callable nodes and collection identity

**Status:** [Intrinsic collection calls](spec/python.md#intrinsic-collection-calls)
include MULTISET. Extrinsic calls and reuse below are design direction, not a
public API. See the [session handoff](funcs-and-multiset-handoff.md) for the
original examples and open questions.

A `func` is an ordinary, immutable, first-class callable node. A literal is a
constant, not a recorded constructor call. An application is an expression
whose stored node records its result and provenance.
Intrinsic functions are pure, deterministic and synchronous. DML defines their
semantics; they need no implementation binding or ordered execution trace.
Publication, retention and ref updates are repository operations, not functions.

### Multisets

Add a native **MULTISET** datum: unordered like SET, but retaining every
occurrence like LIST. Canonicalize values by sorting **datum IDs** with
repetition. Independently canonicalize construction edges by sorting **source
node IDs** with repetition. Thus permutations share an expression identity,
while two different sources of the same value remain distinguishable from two
references to one source. A multimap can be a MAP of MULTISETs; it does not need
another native datum kind. A frequency map records counts, not source edges.

### Extrinsic calls and reuse

- Separate **definition** (computational intent), **binding** (implementation
  and captures), **naming** (how the caller finds a node) and **application**.
  Aliasing or rebinding does not redefine intent. Binding derives a new value;
  a moving default does not retarget an existing binding. Descriptive metadata
  is not part of the mathematical contract.
- Extrinsic calls are asynchronous and use an execution adapter, even for local
  work. Inputs are already fulfilled nodes. The host language manages ordering
  and concurrency; DML retains computational dependencies, not every step the
  host took. A pending request is not a mutable value node.
- Use an isolated per-invocation context exchanged through a DML remote.
  Prefer a dedicated `refs/calls/<uuid>` namespace over sharing the caller's
  live index or using ordinary branches. This namespace does not exist yet.
- Record each request separately from its execution attempts. Reuse matches
  computational intent and the full canonical argument value, not source history
  or implementation identity. Same-intent equivalence is a user declaration,
  not a proof. Result-affecting variation belongs in arguments or a new intent.
  Retain both the requested binding and sources and the actual producer's
  binding, inputs, attempt and result.
- Keep in-flight coordination separate from historical reuse. An atomic claim
  can let compatible concurrent requests share one attempt. A versioned
  selection chooses a completed attempt in a particular snapshot. Fresh work
  and adopting its result as the new selection are distinct decisions.

## Local storage maintenance

**Status:** Implemented: [repository statistics and explicit copy compaction](spec/repository.md#repository-statistics)
through C, the thin Python binding and the unified CLI. Logical `gc` and physical
compaction remain separate operator choices. Compaction creates and validates a
new storage snapshot; it never swaps files beneath live handles, implicitly
collects objects, or copies external incremental-sync state. Source opens for
CLI `stats` and `compact` are read-only so Windows does not extend `data.mdb`.
Statistics classify key shapes and are not an integrity audit or free-space
promise. In-place replacement, automatic maintenance and remote GC are not
provided by these operations. Explicit [external staging administration](spec/incremental-sync.md#external-staging-administration)
is a separate filesystem operation, also available through privilege-gated native
remote endpoints: closed entry grammar, no-follow containment, exact inspected
token and operator-asserted quiescence, without an LMDB open by the sidecar operation. Caller-owned saved state remains separate. Interrupted deletion may
leave a subset and requires reinspection, not rollback or hidden retries.

The [maintenance porcelain](spec/python.md#maintenance-and-history) now provides
frozen native/CAS reports, deterministic history, validated compact copies,
read-only repositories, and explicit local/remote receipt, GC and staging
administration. A read-only Repository rejects mutations before authoring or
transport; it is not a filesystem-read-only environment. The separate
[caller-state administrator](spec/python.md#caller-state-inspection-and-cleanup)
classifies single/batch saved operations offline and requires exact inspection
tokens. Paused/unknown state needs explicit acknowledgement; foreign/corrupt
entries block cleanup. Discarding state never cancels or retries remote work.
Interrupted deletion can invalidate its envelope and require manual investigation.
These Python additions change neither native storage nor dependencies.

## Remote push and fetch

**Status:** Implemented: native record-stream handoff and
[typed incremental sync](spec/incremental-sync.md) over filesystem/restricted
SSH/executable CAS adapters,
[LMDB named remotes](spec/repository.md#named-remotes),
[two-mode executable adapters](spec/remote-adapters.md), and the
[unified `dml` CLI](spec/cli.md). Incremental S3 uses the separately packaged
`dml-remote-s3`; `daggerml` has no third-party runtime dependencies or S3 extra.
DMLB and older bundle/M1 commands have been removed under the
[entry-point lifecycle policy](spec/README.md#transfer-entry-points-and-compatibility).

Explicit [receipt inspection and guarded pruning](spec/cli.md#push-receipt-inspection-and-guarded-pruning)
is implemented across native metadata and sync endpoints. Guards identify exact
values, not generations; no tombstones are added. Pruning relinquishes historical
acknowledgement, does not cancel in-flight publication, and never permits ID reuse.
CAS prune reclaims bounded acknowledgement metadata, not historical object pins;
it does not itself collect objects. Timestamped DMLP v1/packed CAS receipts,
explicit age pruning, opt-in TTL and exact-lease heads-only force push are now
implemented; see [their owning contract](spec/incremental-sync.md#guarded-force-push-and-receipt-expiry).
TTL defaults off; force relaxes ancestry, never structural validation or CAS.

Explicit [guarded remote head deletion](spec/incremental-sync.md#guarded-remote-head-deletion)
is implemented over filesystem, restricted SSH, executable repositories and CAS
(including isolated S3). It compares an exact expected ID, removes only one remote
head and never retries after ambiguity or CAS conflict. Native deletion uses the
existing expected-delete transaction; CAS uses one original-ETag metadata write.
Local tracking, immutable data and historical acknowledgements remain separate.
It creates no tombstone, deletion receipt, cancellation or remote-GC authority.
[Guarded remote tag deletion](spec/incremental-sync.md#guarded-remote-tag-deletion)
now applies the same exact-ID discipline to the separate tag namespace. Explicit
[CLI merge/pull](spec/cli.md#guarded-merge-and-pull) shares the porcelain's bounded
genuine-LCA merge engine; pull defaults to fast-forward-only and preserves fetched
tracking on a local merge rejection. These are explicit operator actions, not
automatic synchronization.

Local filesystem fetch resume can reconstruct absent sidecar staging from its
exact saved native root. Restricted SSH/repository adapters now expose
[reachable-only recovery](spec/incremental-sync.md#reachable-only-wire-fetch-recovery):
every saved single/batch root must remain reachable from a live head/tag in the
same read snapshot used for export. Saved client state never authorizes arbitrary
unreachable commits or substitution of a moving tip.

[Remote native maintenance](spec/incremental-sync.md#remote-native-maintenance)
is implemented for filesystem endpoints and separately privilege-gated SSH/repository
adapters. `serve --allow-gc` and `--allow-staging-cleanup` default off. GC pairs
read-only integrity/statistics with explicit atomic native collection; sidecar
cleanup retains exact-token/quiescence and partial-failure reinspection. Native
and packed CAS receipts retain no objects. These administration APIs do not add
repository storage entities or Python runtime dependencies.

Explicit [guarded CAS GC](spec/incremental-sync.md#explicit-cas-garbage-collection)
is implemented separately from routine sync. It retains every catalogued pack;
receipts are not retention roots. Default inspection verifies indexes, head/tag
root membership, exact pack HEADs, listing and metadata stability. Deep inspection
additionally verifies every pack body and complete head/tag closure. Collection
requires the same depth, an exact inspected inventory/metadata token and operator
quiescence. Foreign keys, missing metadata and detected damage block collection. Optional
bounded list/one-key delete IO belongs to CAS adapters; routine publishers need no
delete authority. Partial/unknown sweeps require reinspection, never automatic retry.
No lock, generation identity, version purge or physical-space promise is added.

[Atomic typed batches](spec/incremental-sync.md#atomic-typed-batches) now publish
mixed head/tag puts and exact deletes with one receipt in one native writer or
original-ETag CAS. All-ref fetch advances tracking atomically after clean source
close; missing capability or a single conflict never falls back to per-ref writes.
Remote publication and local tracking remain separate transactions.

The five-milestone [remote-operations spike](remote-ops-and-maintenance-handoff.md)
is complete. Still deferred: additional remote adapters; automatic pull/merge; and
the historical execution-snapshot protocol.
These are not part of the completed tooling slices in the
[repository/sync delivery record](archive/repo-sync-tool-design.md#delivery-slices).
The [remote push and fetch epic](archive/epics/remote-push-fetch.md) records the earlier
bundle scope and evidence, not the complete current interface. The
[as-built ownership map](spec/README.md#concept-ownership) owns current contracts.

# DML: as-built specification

## Authority boundary

This document owns navigation, implemented scope, and transfer entry-point
compatibility policy. Technical contracts belong to the documents below.
This `docs/spec/` suite is the canonical as-built specification.
[Agreed direction](../design-decisions.md) and the
[historical archive](../archive/README.md), including the
[earlier draft](../archive/spec/overview.md), do not define implemented behavior
or current validation gates.

## Concept ownership

| Topic | Authority |
| --- | --- |
| Datum kinds, canonical records, content identity, buffers, errors | [Records and datums](records.md) |
| Nodes, DAGs, trees, commits, names, borrowed views, checked typed dependencies | [Snapshot and history objects](objects.md) |
| Initialization, storage keys, transactions, heads/local tags/index/tracking refs, named remotes, receipt administration, retention, integrity, GC, statistics, compact copies | [Local repository and transactions](repository.md) |
| Bounded native commit history, copied cursor rows, history service diagnostics and scratch bounds | [Native history](history.md) |
| Guarded native merge plans/apply, genuine LCAs, Tree policy and merge resource bounds | [Native merge](merge.md) |
| Exact porcelain role inspection, root resolution, selection, single/batch provenance and copied datum graphs | [Native profiles](profile.md) |
| Operation-local native datum/node-forest plans, captured-base WIP append, guarded finalization/promotion/abort/failure retention, exact profile construction and canonical porcelain Error payload construction/inspection | [Native authoring](author.md) |
| Canonical JSON, bounded structured validation and built-in/plugin remote-target schemas | [Native structured data](structured.md) |
| Native bounded snapshot/record export, DMLL streams, caller-transaction DMLF delta import, atomic single/multi-ref import, guarded single/batch receipts, local apply | [Commit transfer](transfer.md) |
| Canonical DMLM v1, native typed pieces, split/assembly, per-root/union capture and native inventory | [Native manifests](manifest.md) |
| Native saved-operation identity, durable lifecycle, portable filesystem identity, local envelopes, seals, bindings, marker schemas and CAS receipt-intent codecs | [Saved-operation identity and lifecycle](operation.md) |
| Native DMLK v1 codec/copied index and verified tail cache, packed CAS metadata, selected-source validation/delta planning, copied original-ETag publication/admin plans, online repack, nonretaining receipts, guarded typed-ref deletion and bounded default/deep pack GC/token authority | [Native CAS](cas.md) |
| Offline staging/caller-state classification, exact-token cleanup plans, OS no-follow containment and partial-deletion diagnostics | [Native administration](admin.md) |
| Strict current protocol validators, native transport-neutral repository endpoint dispatch, copied options/identity and borrowed IO actions | [Native endpoints](endpoint.md) |
| Native transport-neutral sync actions/events, bounded missing-piece/pack planning, original-snapshot publication ordering, shared session outcomes, first attempted mutation and final close/EOF/exit aggregation | [Native synchronization and session outcomes](sync.md) |
| Incremental publication, staging/recovery, local/remote sidecar administration workflows, guarded remote ref deletion, native remote maintenance, online CAS repack and GC retention/quiescence, native reuse, restricted SSH, CAS index/cache workflows | [Incremental sync](incremental-sync.md) |
| Executable adapters, process lifecycle, shared CAS publication/administration and bounded list/delete IO, S3 IO/IAM/deployment | [Remote adapters](remote-adapters.md) |
| Public `dml` commands, selection, output schemas, exit status, static shell completion | [Unified CLI](cli.md) |
| Current/removed transfer entry points and compatibility | [Transfer entry points and compatibility](#transfer-entry-points-and-compatibility) |
| Current scale implementation identities, exact request/result handoff, offline publication and receipts | [Tracked scale handoff](recorded-scale-transfer.md) |
| Stored-identity Python Nodes, immediate intrinsic/projection authoring, local/remote maintenance porcelain, immutable caller-state administration wrappers, typed remote descriptors/lazy selectors, guarded synchronization/SyncOperation recovery, CPython arguments/results/errors/lifetime, named-remote helpers | [Python APIs](python.md) |
| Native fixed builtin evaluation/recomputation, strict inspection, copied results and budgets | [Native built-ins](builtin.md) |
| Native recorder/profile/trace authoring, exact argument-source associations, lifecycle, closure put/inspect and bounds | [Native recording and closures](calls.md) |
| Fixed built-in handler arguments, value nodes and recorded call profiles | [Internal built-ins](../internal-builtins.md) |
| Implementation closures and synchronous call scopes | [Implementation-bound calls](../implementation-bound-calls.md) |
| Working vocabulary | [Glossary](glossary.md) |
| Documentation conventions | [Writing guidelines](../documentation-guidelines.md) and [agent guide](AGENTS.md) |

## What exists today

The [C core](../../src/) implements twelve datum kinds, deterministic record encoding
and content IDs, literal/sub-DAG/error nodes, rooted DAGs with named bindings, named
trees and ordered-parent commits. LMDB stores objects and refs under local transactions, with mutable local heads,
create-only local tags, local staging index refs and separate head/tag tracking refs. Read-only integrity/reachability checks, key/page accounting,
explicit GC and validated compact copies are separate operations; compaction
never replaces a live source repository. Native transfer exports complete bounded
dependency-first DMLL snapshots using private disk-backed traversal, and individual
validated record frames. Caller-transaction DMLF import inserts validated missing
records and reuses identical local records alongside guarded tracking changes in
one writer, resolving local dependencies without a whole-repository export. Native DMLM parsing/building,
typed split/assembly,
per-root/union capture and local inventory share bounded external staging. Complete native imports are
atomic, unpinned or staged, guarded to a head, create-only tag or typed tracking ref, or a mixed atomic head/tag put/delete
batch with one receipt and definition-guarded atomic tracking receive; incremental push
receipts retain historical acknowledgment without retaining objects, with explicit
exact-value inspection, age pruning, opt-in TTL and lease-checked head force push.

The [`dml` CLI](cli.md) combines local administration, inspection, guarded refs,
named remote lifecycle and explicit incremental sync. Filesystem, restricted
SSH and executable adapters negotiate missing typed records across snapshots
while preserving complete all-parent closure validation and guarded publication.
Explicit filesystem/restricted-SSH and safely negotiated executable/CAS tags have
kind-bound create-only publication and tracking-tag-only fetch. Shared CAS metadata
uses the sole incompatible packed layout with raw typed ref IDs and DMLK packs;
old layouts reject untouched. Native code owns verified index/cache membership,
selected-record planning and dependency-first DMLF extraction, not Python. Fetch only
changes tracking refs; inspected head-only local apply is separate and offline.
Explicit exact-ID remote head deletion preserves local heads/tracking, immutable
remote data and historical receipts; it is neither cancellation nor remote GC.
Online native repack rewrites only the pack catalog under one original ETag,
without deleting physical packs or requiring quiescence; old readers can finish.
Separate explicit CAS GC retains every catalogued pack and requires an inspected
metadata/inventory/depth token and quiescence. Default audit checks indexes,
roots, exact HEADs and stable complete listing; deep independently verifies all
bodies and head/tag closure. It blocks foreign keys and deletes only recognized
packs absent from the catalog, never metadata. Receipts retain zero objects.
Routine sync/metadata administration never invokes list/delete IO or needs S3
delete permission. [Native remote maintenance](incremental-sync.md#remote-native-maintenance)
uses native integrity-checked transactional GC and separate sidecar administration;
SSH/repository servers require explicit grants. Local and native remote
[sidecar work](incremental-sync.md#external-staging-administration) never opens LMDB
or deletes caller-owned saved state; named-remote resolution and capability
negotiation are separate. Filesystem fetches can
reconstruct exact retained source staging; SSH/repository adapters permit only
[reachable-only recovery](incremental-sync.md#reachable-only-wire-fetch-recovery)
of every saved root from live head/tag ancestry.
The [tracked scale example](recorded-scale-transfer.md) adds application-level
selection and optional offline publication receipts. The separately packaged S3
adapter owns its SDK dependency; daggerml remains runtime dependency-free.

[Public headers](../../include/dml/) define the C API. The
[entity diagram](../lmdb-entity-diagram.html) depicts implemented storage.
The optional [Python APIs](python.md) expose native operations, local head/tag administration, offline typed tracking inspection/pruning, typed descriptor CRUD and lazy remote-ref
selectors, guarded synchronization and sealed recovery, DAG authoring,
provenance-preserving collections, guarded local merge, read-only open, maintenance/history
reports and [offline guarded caller-state cleanup](python.md#caller-state-inspection-and-cleanup); built-ins
and implementation closures use ordinary DAGs, not additional native types or
a general evaluator. The [feasibility checkpoint](https://github.com/micha/dml/tree/feasibility-complete)
is historical evidence, not current scope or coverage.

## Transfer entry points and compatibility

`dml` (also `python -m daggerml`) is the sole public repository sync CLI.
`daggerml._incremental_sync` and other underscored modules are private host
plumbing, not alternate executable clients. Restricted serving uses `dml serve`.
The [host-surface contract](python.md#installed-host-surface) assigns each module
its retained responsibility; wheel audits assert the reviewed current surface.
Non-filesystem/non-SSH backends resolve separately installed
`dml-remote-BACKEND` executables; `dml-remote-s3` alone owns its Boto3 dependency.
The embedded-client S3 replay bridge remains test-only and is not installed.

No historical module, command or native-method aliases are installed. Complete
multi-root DMLL v1 imports, caller-transaction DMLF v1 delta import, bounded
snapshot/record exports and timestamped DMLP v1 complete-descriptor receipts are the current transfer surface.
Other transfer/receipt formats reject; no compatibility reader is installed. DMLM v1 is the sole canonical manifest grammar;
repository head/tag identity belongs to explicit operations and pointers. CAS
metadata requires the sole `dml-cas-packed-v1` version-1 raw-ID/catalog layout and
[complete saved-operation v1 receipt intents](operation.md), without migration. Mixed artifacts
and missing tag capabilities reject, never downgrade or migrate. Older saved state, remote layouts and receipt
identities are not silently migrated. Start fresh operation state and use dedicated initialized
repositories/empty authorized CAS prefixes; do not delete unrelated resources.

## Development policy

Until `v1.0.0`, repositories and development state are ephemeral. Format/schema
numbers describe current implementation, not a migration promise. This does not
authorize deleting unrelated data or unmanaged resources.

Document implemented behavior, distinguish normative contracts from examples,
and follow the [validation policy](../validation-policy.md).

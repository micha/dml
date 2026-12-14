# Native synchronization and session outcomes

## Authority boundary

This document owns installed `dml/sync.h`: transport-neutral action/event
ordering, bounded transfer planning, provisional replies, final close and local
integration. [Native CAS](cas.md) owns packed metadata/planning/publication;
[endpoints](endpoint.md) own validators/repository dispatch; [saved operations](operation.md)
own durable identity/markers. [Incremental sync](incremental-sync.md) and
[remote adapters](remote-adapters.md) own host transport workflows.

<a id="transport-neutral-driver"></a>
<a id="arguments-and-ownership"></a>

## Driver ownership

`dml_sync_create/next_action/accept_event/destroy` expose one synchronous native
machine. Options copy intent, directory/state/scratch/cache paths, protocol,
destination identity and runtime budget; an optional `repository` is borrowed
and must outlive the driver. A repository may have transactions **between**
service calls, never spanning one. Neither repository nor scratch transaction
spans an I/O action. Destroy closes owned scratch/handles only, never transport,
caller saved artifacts, caches or remote objects.

One pending action has a monotonically increasing sequence. Repeated next calls
return it unchanged. Wrong sequence/count/payload/completion events reject
without advancing; accepted file completion can discover a terminal work error.
Action bytes, rows, descriptors and paths borrow until the next accepted event,
advance or destruction. Outputs start zero/NULL, remain unchanged on failure and
must be disjoint from inputs, handles and error storage. Copy payloads for async
I/O.

## Actions and events

Repository actions retain negotiation, lookup, selection, manifests/pieces,
inventory, guarded publication and separate local integration. Repository
`PROBE`/`STAGE` use explicit `manifest` rather than path inference. Packed actions
have `packs` and no manifest `rows`; repository actions have rows and no packs.
Never both.

Packed additions are `GET_PACK_INDEX`, `GET_PACK`, copied runtime `pack_cache`
and `import_map_size`, and borrowed `repository` options. `import_map_size` is a
`size_t` scratch-import capacity: zero selects 64 MiB; nonzero must be at least
1 MiB. It is copied, never persisted or automatically grown, and applies to all
packed scratch reconstruction/import paths. CLI/porcelain forwards explicit
`map_size`; insufficient capacity reports `map_full` before remote publication. Pack GETs carry one descriptor and a fresh
native-owned destination. Index GET has `ranged=true,range_start=index_offset,
range_end=size-1`; full GET has no range. A completed GET lets native code verify
actual bytes/digests/structure before ingestion/cache/progress installation.
`PROBE` accepts exactly one availability Boolean per descriptor. Packed `STAGE`
requires `ATTEMPT` and then `COMPLETE(created=bool)`; created=false emits one
size/SHA verification probe, created=true none.

Packed `PUBLISH.metadata` is the complete native-built candidate and `etag` the
original attempt guard. Hosts perform only conditional byte PUT. Initial
`SNAPSHOT.recheck=false` copies the original attempt once. After false CAS,
`recheck=true` accepts a separate latest snapshot for read-only receipt/semantic
guard classification, never replacement of the original ETag/catalog or a
second CAS in that attempt. `NOT_FOUND` on publication reports definite rejection;
its optional diagnostic defaults to `conflict`. Lookup absence is not evidence
that publication failed.

## Ordering and publication

- Negotiate current capabilities before payload work. Packed drivers require
  `get_range` plus `head_batch`; repository payload mode and packed mode reject
  each other's intents before staging.
- Packed selection resolves fixed typed IDs from one metadata snapshot and
  emits sorted roots, null stream/manifest digests and `pointers:[]`. It performs
  no closure materialization or cache work. Results become usable after clean
  close. Repository selection retains its complete native manifest response.
- Packed push first checks exact historical receipt/collision. Operation load
  and read-only lookup do not open/probe captured source `data.mdb`; state-dir
  identity/seal/binding/evidence remain strict. Historical metadata succeeds
  despite missing/replaced/symlinked/unreadable source. After receipt absence,
  native code enforces captured source identity before planning/staging/
  publication: replacement/symlink/unreadability reject without fallback or
  adopting runtime `-R`. Only genuine captured-path absence plus complete
  verified saved-plan coverage bypasses attachment. Existing complete-plan
  recovery of an unavailable closure after valid attachment remains native;
  it does not certify source-record health. Guards/ancestry, indexes and deltas
  remain native checks. No Python graph/planner, old closure preflight or
  whole-local re-export is involved.
- Cold indexes use exact ranges; every cache hit is verified natively and needs
  zero network index requests. Fresh packs go straight to conditional PUT.
  Already-staged resumed packs can be probed and skipped. The existing
  `piece_budget` name counts **actually transferred missing packs** on packed
  paths and missing pieces on repository paths, not index I/O or already-present
  bytes. Clean pauses preserve verified progress without publication ACK.
- All staged packs and capacity checks precede one refs+receipt+TTL candidate and
  **one original-ETag metadata CAS**. Explicit resume after receipt absence may
  open a new attempt using current ETag only while original semantic guards stay
  fixed; there is no implicit retry/guard refresh. Plan rebinding follows
  [strict native freshness/closure validation](cas.md#saved-pack-plans-and-explicit-resume).
- `ATTEMPT` immediately precedes possible immutable PUT and metadata CAS.
  Immutable attempts affect session uncertainty but not saved ref-publication
  markers. Metadata ATTEMPT persists attempt/unknown evidence before I/O. A
  successful immutable stage cannot convert a later metadata rejection to ACK.
  PUT timeout or unclean close after mutation remains unknown.
- `CLOSED` supplies close ACK, EOF, zero exit and completed reaping; `FINISH`
  separately finalizes. Replies before this boundary are provisional. Historical
  or publication ACK is persisted only after clean finish. ACK-marker persistence
  failure is terminal work failure while preserving finalized remote ACK;
  INTEGRATED is not authorized and FINISH cannot be retried.

## Fetch and local integration

Packed fetch traverses all-parent selected missing reachability using bounded
native scratch, verified indexes/bodies and complete local reuse. It emits
only missing records in dependency-first DMLF, not a whole-local export.
Saved downloads are verified progress, never authority over a new metadata
snapshot; selected roots remain fixed.

`CLOSE` + clean `FINISH` precede `LOCAL_READY`. Packed fetch's path is the owned
DMLF and remains valid until driver destruction/integration. The host then opens
**one** local writer, checks pinned definition plus **all** tracking expectations
using guard-only rows, calls `dml_txn_import_frames_file` once, applies all tracking
updates through `dml_txn_remote_apply_expected` and commits. Any failure aborts
definitions/records/tracking together. No network action occurs inside that writer.
Fetch changes tracking only, not local heads/tags.

Saved fetch accepts a separate LOCAL_READY `ATTEMPT` immediately before local
mutation; it does not change remote outcome. `INTEGRATED` records local completion
after commit. Push LOCAL_READY performs only guarded post-ACK local tracking
integration. Before exposing a full push's named-definition tracking writer,
clean FINISH persists remote ACK then rechecks captured source identity; lookup
and definition-null CLI operations do not require that writer. Failure remains
terminal with remote ACK. A local conflict after remote ACK remains **ACK plus local failure**,
never remote rollback. Low-level CLI source attachments without a named local
remote do not manufacture tracking publication.

<a id="resource-bounds-and-transfer-only-use"></a>

## Bounds and transfer-only mode

At most one action and 256 probe rows are pending. `probe_max` can lower runtime
batch size without weakening the negotiated declaration. Membership/order/graph
work uses [fixed bounded LMDB scratch](cas.md#bounds-scratch-and-cache), never
record-count heap arrays or SQLite. Runtime cache/budget/credentials do not enter
identity, saved intent, metadata or receipts.

Repository `transfer_only` retains its manifest-path/direction planner and
optional full-source verification, without negotiation/publication/lifecycle
mutation. It is not a packed mode or a second host-language planner.

<a id="independent-outcome-and-failure"></a>

## Session outcome lifetime and event boundary

`dml_sync_outcome_create/event/request/reply/inspect/destroy` own a constant-size
observation reducer, not processes, files, repositories, timers, history or retry
queues. Hosts serialize calls and validate complete request framing before
reporting the first possible write. Request/reply projection does not replace
endpoint validation. Close accepts NULL; outputs are zero/NULL and disjoint.

Mutation attempts precede writes, even failed/partial writes. Replies remain
provisional. Transport, framing/noise, timeout, cancellation, premature EOF,
failed close or nonzero exit record sticky failure. After failure, no new request
or reply is accepted; closure/failure observations remain available until
`FINISH`, after cleanup/reaping. Nothing is accepted after finalization.

Inspection copies attempted, finalized, uncertain, outcome and first service
failure. The reducer outcome is meaningful only after finalization:

| Outcome | Meaning |
| --- | --- |
| `not_attempted` | No mutation request write occurred. |
| `rejected` | All attempted mutations were definitely rejected and closure was clean. |
| `acknowledged` | At least one mutation was acknowledged, none unresolved, closure clean. |
| `unknown` | Attempted mutation plus failure/unresolved reply/unclean closure prevents a definite result. |

The driver separately projects **ref publication** from immutable staging ACKs.
Aggregate session ACK alone does not mean every mutation succeeded. Cancellation
retains its service failure even when remote outcome is unknown. A later reply
or receipt absence cannot clear uncertainty. There is no automatic receipt lookup
or outcome repair.

Service errors use `dml_service_code` plus native cause/cleanup diagnostics;
`dml_status` remains core-only. Python preserves original callback exceptions
and native cleanup evidence. Host OS cleanup failures remain secondary
`cleanup_error`; they never replace the first failure or erase unknown outcome.

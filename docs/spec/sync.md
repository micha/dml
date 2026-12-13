# Native synchronization and session outcomes

## Authority boundary

This document owns the installed `dml/sync.h` transport-neutral synchronization
driver and session-outcome reducer: transfer ordering, bounded missing-piece
planning, mutation attempts, provisional replies, sticky uncertainty and final
closure decisions.
[Native endpoints](endpoint.md) own protocol validation and repository dispatch;
[incremental sync](incremental-sync.md#ssh-framing) and
[remote adapters](remote-adapters.md#framing-and-lifecycle-normative) own framing,
process IO, deadlines and their workflows. [Saved operations](operation.md) own
durable recovery markers. [Native CAS](cas.md) owns metadata parsing, retained
closure validation, immutable staging and original-ETag publication; endpoint
repository services own guarded repository publication.

## Transport-neutral driver

`dml_sync_create`, `dml_sync_next_action`, `dml_sync_accept_event` and
`dml_sync_destroy` expose one synchronous, transport-neutral action/event machine.
A full session copies a canonical captured operation intent, staging paths,
transport protocol, destination identity and runtime transfer budget. An optional
state-directory path loads an independently owned native saved-operation handle;
the saved intent must match exactly. Destroying the driver closes its own handles
and private scratch, never the host transport or caller staging.

The host executes the pending typed action and returns a typed event carrying its
sequence number. Repeated `next_action` calls return the same pending action;
wrong sequences, operand shapes and completion kinds reject without consuming it.
Action rows, paths, intent bytes and snapshots borrow the driver until its next
accepted event or destruction. Hosts that retain them must copy them. Outputs
start NULL/zero and remain unchanged on failure; inputs, outputs, handle and
optional error storage must be disjoint.

### Ordering and publication

- Both repository and retained per-record CAS sessions negotiate the exact current
  protocol before staging and bind the original receiver/destination identities.
  A force operation requires its declared permission before staging.
- `select_only` validates and copies a current `select_batch` request and explicit
  target before negotiation. Repository `SELECT` results must satisfy the native
  exact-response/coverage validator. CAS selection resolves the original requested
  typed refs from one native metadata snapshot, rejects changed targets and
  conflicting pointer identities, obtains the selected closures and constructs
  their exact native union. The copied result is available only after clean close;
  selection creates no saved state or publication.
- Push first looks up the complete historical receipt. A match reaches clean
  close without opening source manifests or objects. After a receipt miss, the
  original local captured manifests are checked before remote preflight or guard
  policy. Lookup-only misses and misses after an unresolved saved publication do
  not resubmit publication.
- CAS push captures one metadata snapshot and its original ETag, checks the
  original publication guards, validates every retained closure through the native
  CAS publication service, and passes that same snapshot to publication. Native
  preparation and final publication own receipt expiry; the host never projects
  a replacement metadata body or ETag. No later action adopts a newer guard or
  retries a lost conditional write.
- Push stages missing pointer/union manifests, requests native receiver inventory,
  probes bounded piece batches and stages only missing pieces. Shared roots use
  one union piece traversal. The transfer budget counts completed missing-piece
  transfers, not already-present data or manifest IO.
- Fetch recovers only the sealed selection, obtains its exact manifests,
  materializes local native reuse and requests missing pieces. It subsequently
  probes every selected source manifest and piece, including locally reused
  objects. CAS per-root fetch reconstructs and verifies the exact captured union.
- The host reports `ATTEMPT` immediately before the first possible publication
  request write. This durably records attempted/unknown state before IO;
  publication completion remains provisional until clean close and `FINISH`.
  Host IO hooks report this at the actual request write or native atomic apply,
  not before composed candidate validation. An exact receipt discovered during
  publication can instead report `FOUND` without a manufactured mutation attempt.
  CAS `STAGE` also accepts an actual-write `ATTEMPT`, but only for session
  uncertainty: successful immutable staging does not persist the saved metadata
  publication marker or authorize a publication ACK. Clean budget pauses remain
  resumable. PUT timeout or partial/failed close makes the session unknown.
  Successful stages cannot turn a later definite metadata-CAS rejection into an
  acknowledged publication. Transport failure, cancellation or failed close
  cannot establish an ACK.
- `CLOSED` reports close acknowledgment, EOF, process exit and completed reaping;
  `FINISH` separately finalizes the session. A clean historical or publication ACK
  is recorded durably only then. Paused transfer never records an ACK. If local
  ACK-marker persistence fails, the pending action becomes terminal `DONE` with
  the original work failure and finalized `acknowledged` evidence; it cannot
  authorize local integration or accept another `FINISH`. Saved evidence remains
  as actually persisted: without an ACK marker a prior unknown remains unresolved
  until explicit receipt recovery; an ACK marker may already have survived a later
  lifecycle or directory-persistence failure.
- `LOCAL_READY` authorizes separate local integration after clean source closure.
  It is not local completion. For saved fetch, an `ATTEMPT` on this action records
  local attempted/unknown evidence immediately before the receiving native call;
  it does not feed the remote session-outcome reducer. `INTEGRATED` requires that
  local attempt and records completion only after the host's local transaction
  succeeds. The shared installed Python action interpreter performs the native
  guarded definition/tracking integration at this boundary for scalar and batch
  porcelain, then sends `INTEGRATED`. Explicit low-level CLI push plans have no
  local tracking publication; they still complete through `INTEGRATED`.

A `NOT_FOUND` event on lookup means receipt absence. On publication it reports a
definite native rollback or validated framed rejection; its optional nonzero
`failure` preserves the service diagnostic, with `conflict` as the default.
Lookup does not accept that diagnostic field. A later failed close still makes
an attempted mutation's outcome unknown while preserving the first failure.

No repository or scratch transaction spans an action. Host callbacks execute
bounded IO, not retry, root selection, guard-refresh or parallel-transfer policy.
The driver exposes publication transitions; endpoint services still perform the
actual atomic import or original-ETag metadata publication.

### Resource bounds and transfer-only use

There is one pending action and at most 256 probe rows. `probe_max` can lower the
runtime probe batch size without weakening the negotiated current-v1 declaration.
Manifest traversal is streamed and typed-identity deduplication uses private
bounded LMDB scratch with the [shared scratch ceilings](manifest.md). No complete
closure is retained as a heap array. Cancellation/destruction closes owned cursors
and scratch; valid caller staging remains available for explicit resume.

`transfer_only` uses a manifest path, direction and staging directory without a
saved intent. It shares the native missing-piece planner and budget, but cannot
negotiate, publish or mutate saved lifecycle state. Fetch copies locally missing
pieces; `verify_source=true` additionally probes the complete selected source.
Full synchronization and CAS selection always verify the complete selected source.
Transfer-only mode supports bounded candidate IO without a second host-language
transfer planner. The
installed Python host interpreter is `daggerml._sync_driver`; scalar and atomic
batch resume and the CAS loading bridge all use this native planner.

## Session outcome lifetime and event boundary

`dml_sync_outcome_create` allocates an opaque, constant-size session handle.
It owns no process, pipe, OS handle, repository transaction, timer or receipt.
The caller externally serializes access and destroys it with
`dml_sync_outcome_destroy` (NULL is accepted). No history, payload, retry queue
or unbounded counter is retained.

Hosts validate and encode the complete request before reporting its first
attempted write. `dml_sync_outcome_request` projects an already validated
current-v1 operation to a read, mutation or close event. Publication, metadata
CAS, ref/object deletion, receipt pruning, native GC and staging cleanup are
mutations; immutable staging writes are not publication. A failed or partial
first request write still counts as attempted. Local validation failure before
that write does not.

`dml_sync_outcome_reply` accepts an empty status for success or an already
validated wire error status, an SSH terminal-rejection flag and a Boolean CAS
publication result. Native code classifies `cas_metadata` with `published=false`
as rejection and wire `protocol_error`, `transport_error`, `read_error` and
`outcome_unknown` as uncertainty, not definite rejection. Other validated
framed rejections remain provisional. A terminal SSH rejection supplies implicit
close acknowledgment, but still requires stdout EOF and zero exit.

`dml_sync_outcome_event` exposes the underlying typed events for hosts with
separate protocol projections. Request events precede writes; reply events
resolve exactly one pending request. Close acknowledgment follows a close
request. Unexpected EOF, framing/noise, failed close, failed exit, transport
failure, timeout and cancellation record failure evidence. EOF is clean only
after close acknowledgment. After failure, no new request or reply is accepted;
closure/failure events remain available until finalization. Failure is sticky.

Hosts kill/wait/close their own resources and report `FINISH` after cleanup and
reaping. No event is accepted after `FINISH`. Accepted failure events return
service success: they report observations, not API misuse.

## Independent outcome and failure

`dml_sync_outcome_inspect` copies `attempted`, `finalized`, `uncertain`, `outcome`
and the first service `failure`. The outcome is meaningful only when finalized:

| Final outcome | Meaning |
| --- | --- |
| `not_attempted` | No mutation request write was attempted, even if transport failed. |
| `rejected` | All attempted mutations received definite rejection and the session closed cleanly. |
| `acknowledged` | At least one mutation was acknowledged, no mutation is unresolved, and the session closed cleanly. |
| `unknown` | A mutation was attempted but failure, unresolved reply or incomplete closure prevents a definite result. |

Clean closure requires close acknowledgment, stdout EOF and zero process exit.
A plausible success **or rejection** followed by bad closure becomes `unknown`.
A failure before mutation remains `not_attempted`. A later successful reply or
receipt absence cannot clear uncertainty. Multiple mutation requests may have
mixed acknowledged/rejected results; aggregate `acknowledged` does not mean all
of them succeeded. Remote acknowledgment and later local integration are
separate outcomes. There is no automatic retry, receipt lookup or outcome repair.

Service failure uses `dml_service_error`/`dml_service_code`, independently of the
outcome. `dml_status` remains core-only. Cancellation retains `cancelled` even
when its mutation outcome is unknown. The existing Python transport exception
projection remains `transport_error` before mutation and `outcome_unknown`
after uncertain mutation; it does not replace the native failure diagnostic.
Hosts retain a secondary OS cleanup failure separately as `cleanup_error` on the
raised Python exception, while preserving the first operation failure and native
sticky uncertainty. The reducer itself owns no OS cleanup.

## Arguments and ownership

Create output handles MUST initially be NULL. Inspection outputs MUST be zeroed.
Inputs, outputs, handle storage and optional error storage MUST be disjoint.
Invalid arguments, dirty outputs, aliases and invalid transitions reject without
changing the handle or outputs; alias rejection does not overwrite diagnostic
storage. Projection text is borrowed only for its call, bounded to 64 lowercase
ASCII/underscore bytes, and never retained. These projection helpers do not
replace the endpoint's complete operation/status validation.

`dml_sync_outcome_name` returns a static outcome name. The installed C API and
[Python binding](python.md#native-session-outcome-binding) use the same reducer.

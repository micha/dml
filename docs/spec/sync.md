# Native session outcomes

## Authority boundary

This document owns the installed `dml/sync.h` session-outcome reducer: mutation
attempts, provisional replies, sticky uncertainty and final closure decisions.
[Native endpoints](endpoint.md) own protocol validation and repository dispatch;
[incremental sync](incremental-sync.md#ssh-framing) and
[remote adapters](remote-adapters.md#framing-and-lifecycle-normative) own framing,
process IO, deadlines and their workflows. [Saved operations](operation.md) own
durable recovery markers. This API is not a sync driver.

## Lifetime and event boundary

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

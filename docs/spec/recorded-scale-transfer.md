# Tracked scale handoff

## Authority boundary

This document owns the current scale implementation identities and tracked
handoff in `examples/recorded_calls.py`, including offline inspection,
publication and optional local receipts.
[Commit transfer](transfer.md) owns native record streams and atomic receive;
[incremental sync](incremental-sync.md) owns filesystem/SSH exchange and failure
semantics. [Repository and transactions](repository.md) owns the head
and tracking namespaces.

## Current scale implementations

The example executes only two current implementations, both v1:

- `example.scale.direct@1` multiplies the captured sum's stored returned
  scalar by the requested factor: `value * factor`.
- `example.scale.decomposed@1` splits the signed factor with
  `(half, remainder) = divmod(factor, 2)` and composes two products:
  `value * half + value * (half + remainder)`. It uses the same stored scalar,
  not a recomputed sum of its original operands. Python intermediates are
  unbounded; only the final result must fit signed I64.

Both retain the existing `implementation`, `input` and `factor` result bindings.
The `input` SUBDAG links the complete sum, including its operand literals; no
lookup by numeric result substitutes a different producer. The request captures
one exact implementation identity. Equal numeric results do not make the two
requests interchangeable. Explicit intent-scoped reuse retains the producing
request and implementation rather than claiming that the requested one ran.

Initial intent definitions use `--direct-selection` and
`--decomposed-selection`, stored as `direct_selection_ref` and
`decomposed_selection_ref`. Later definition revisions inherit both slots.
All application role markers remain v1. The obsolete `example.scale@1` and
`example.scale@2` selectors and old selection-option spellings are not execution
aliases or accepted definition layouts. Unknown implementation strings can
still be stored and transferred as ordinary native data, but cannot execute.

## Exact request and result transfer

This workflow uses existing repositories. The requester supplies the exact
saved plan pin and commit ID. The worker runs `work-scale` separately against
an explicitly pinned request. Transfer does not execute or dispatch work.

| Over SSH | By filesystem path |
| --- | --- |
| `push-scale-request REPO PLAN_PIN PLAN_COMMIT HOST STAGING_HEAD EXPECTED` | `push-scale-request-path REPO PLAN_PIN PLAN_COMMIT WORKER_REPO STAGING_HEAD EXPECTED` |
| `fetch-scale-result HOST RESULT_HEAD REPO REMOTE_LABEL RESULT_COMMIT EXPECTED` | `fetch-scale-result-path WORKER_REPO RESULT_HEAD REPO REMOTE_LABEL RESULT_COMMIT EXPECTED` |

- Push verifies the plan pin and exports by the selected immutable request
  ID, including the request's producer closure but not the plan or its saved
  `main` edge. Neither the plan pin nor the worker staging head can be `main`.
  The receiver applies [guarded fast-forward publication](transfer.md#guarded-publication)
  to the worker staging head.
- Fetch captures the selected worker head in one source read snapshot and
  checks its root against `RESULT_COMMIT`. A mismatch rejects before opening
  the receiving repository or attempting import. The core validates the full
  DMLL stream and applies [guarded tracking receive](transfer.md#guarded-tracking-receive).
  Only the named tracking ref `(REMOTE_LABEL, RESULT_HEAD)` and imported
  objects can change. No local head moves, even one with the same name.
- `EXPECTED` is `absent` or the exact 32-digit hexadecimal destination tip:
  the worker head for push, the requester's tracking ref for fetch. Core checks
  the expectation in the receiving write transaction. Rejected selections and
  stale guards leave committed objects and refs unchanged; neither operation
  re-resolves or retries on failure. Success prints the transferred ID.

Both transports use the current incremental profile, native record capture,
verified typed manifests and complete DMLL assembly, with temporary caller-owned
operation state. SSH talks to the restricted `dml serve` endpoint. Path commands
use the same local incremental endpoint; neither requires a user-managed stream
file. Push uses a fresh incremental receipt operation ID; these temporary
example states do not provide the CLI's durable recovery workflow. `WORKER_REPO` is a filesystem path, not a `file://` URL, and
`REMOTE_LABEL` names a local tracking namespace, not a configured endpoint.
No SSH session, authentication, deadline, or wire acknowledgment is involved;
SSH's `outcome_unknown` status does not apply to the direct path operation.
Neither path command initializes a repository, deletes a ref, or collects
objects. Generic filesystem push and fetch do not perform this workflow's
exact plan and result selection. The separate [explicit record-stream-file workflow](../../README.md#save-a-scale-request-before-sending-it)
uses its own local staging and publication commands.

The example uses a fixed 64-MiB LMDB capacity for local repository opens,
including source capture and filesystem endpoints. Keeping that capacity
consistent avoids extending the source's `data.mdb` during capture on Windows.
SSH server capacity is configured separately by `dml serve`.

See the walkthroughs for [filesystem paths](../../README.md#hand-off-a-saved-scale-request-by-filesystem-path)
and [SSH](../../README.md#hand-off-a-saved-scale-request-over-ssh).

## Local inspection and publication

`inspect-tracked-scale` checks the exact plan and tracking selection and reports
result lineage and the plan's saved `main` expectation, not whether current
`main` matches. `publish-tracked-scale` repeats the plan, tracking and lineage
checks and checks current `main` in one local write transaction. Success sets
`main` to the selected result and consumes only the plan pin; the tracking ref
remains. Rejection leaves objects and refs as they were before publication.
Neither command needs the worker online. Publication does not fast-forward by
ancestry or rerun the computation.

### Tracked scale publication receipts

`publish-tracked-scale --receipt-ref REF` optionally acknowledges a local
publication with a retained receipt. Choose a fresh local ref before the first
attempt. `main`, the plan pin and the receipt ref must be distinct valid local
names. Tracking is a separate namespace; neither the remote label nor the
tracking name reserves a local head name.

- If the named receipt ref is absent, all first-publication guards still apply. In
  the same local transaction that sets `main` to the result and consumes the
  exact plan pin, publication creates the receipt ref and leaves tracking
  unchanged. If the transaction aborts, no receipt or other change commits.
- If the receipt ref is occupied, only a valid tracked receipt with all five
  operands matching acknowledges success. This returns the original result ID
  without updating any ref or object, even if `main` or tracking has moved, the
  plan pin has been reused, or collection has removed the original commits.
  It is not a claim about the current tip. An invalid, mismatched, or wrong-kind
  receipt at that ref rejects without changes.
- Without `--receipt-ref`, publication is one-shot. The presence of the result
  at `main` is not evidence of an earlier success, and a receipt cannot be
  added to acknowledge a publication made without one.

A receipt is a parentless ordinary commit with a single
`scale-tracked-publication-v1` tree entry identifying this operation and layout.
Its DAG has exactly five literal string bindings: `plan_ref`, `plan_commit`,
`remote_label`, `tracking_ref`, and `result_commit`. The result-ID literal is
also its root. Names use the [ASCII name profile](objects.md#names-and-canonical-ordering)
and IDs are 32 lowercase hexadecimal digits. `inspect REPO REF` reports these
fields along with the receipt's `commit` and `publication_kind`. IDs are
literals, not links: only the receipt graph is retained by its ref, not the
named plan, result, or saved history.

This is a source-local example convention, not a selection, proof of execution,
or provenance record. It trusts the source repository and does not authenticate
its author. The request and result streams do not carry it, and a stream-file
`publish-requested-scale` receipt is a different kind. Neither publication nor
retry connects to the worker or resolves the outcome of any earlier transfer.

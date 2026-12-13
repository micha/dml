# Session-outcome design evidence

## Authority boundary

This document records bounded M21 design-check evidence, not implementation
conformance. [Validation policy](validation-policy.md) owns validation selection;
[native session outcomes](spec/sync.md) own the implemented contract.

## Bounds and assumptions

[`session_outcome_design.qnt`](../spec/session_outcome_design.qnt) abstracts at
most two mutation requests, aggregate acknowledged/pending evidence, independent
close/EOF/exit evidence, sticky failures and an absent receipt observation.
Framing, partial writes/replies, noise, failed close/exit, timeout and cancellation
are failure categories, not byte-level or scheduler models. Storage atomicity,
correct host event reporting and authenticated replies are assumptions. No
liveness, child-reaping, wall-clock, crash-durability or storage proof is claimed.

An initial safety check preceded runtime changes. Review then aligned the model
with aggregate multi-request acknowledgments and the reducer's ordering guards:
unexpected EOF is sticky failure, and no new request follows failure or closure.
The final model SHA-256 is
`faaddb8f3b6869764763e400cf20b0f69647288f4b8172579307f51671550457`.

## Commands and results

The final check used repository-pinned Quint **0.33.1**, TLC and OpenJDK
**21.0.13.1** on Linux aarch64. From a build-local evidence directory:

```sh
quint verify ../../spec/session_outcome_design.qnt \
  --backend=tlc --invariant=safety --server-endpoint=localhost:8831
# Repeat with each --step control:
# badEarlyDecision, badClearUnknown, badAbsentReceipt
```

Both teammates independently ran the final model with separate evidence
directories and server endpoints (`localhost:8831` and `localhost:8832`). Both
TLC runs reported **1,285 generated states, 408 distinct states, depth 11, empty
queue**, and `No violation found`. In both runs all three negative controls exited
unsuccessfully with the actual diagnostic `Invariant q_inv is violated`:
accepting a reply without clean closure, clearing sticky uncertainty, and
inferring rejection from an absent receipt.

The initial parse attempt used syntax from an older repository model, and the
first TLC attempt lacked Java on PATH. Both were corrected before passing runs;
neither failed attempt is passing evidence. Runtime replay, installed-library,
packaging and memory checks are separate implementation gates.

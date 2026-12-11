# Atomic multi-ref preimplementation evidence

## Authority boundary

This document records bounded design-check evidence, not the implementation
contract or an implementation proof. [Validation policy](validation-policy.md)
owns validation requirements; [transfer](spec/transfer.md) owns native behavior.

## Frozen design

Both teammates independently reviewed and checked
[`atomic_multi_ref_design.qnt`](../spec/atomic_multi_ref_design.qnt) before any
runtime edit, from baseline `39497ee75566668ee0fb61c352e964e68394260f`.
The model SHA-256 was
`cc5b4ea274755943614267f2fcb09b7b06fd36f42b653a2f8ab6a6bce9cb4874`.
`git diff --exit-code -- src include python adapters` passed immediately before
this evidence commit; that commit contains only the model and this evidence.

The finite bounds and assumptions are stated in the model. In particular,
complete closure validation and collision-resistant hashing are assumptions,
not properties established by these checks. No liveness proof is claimed.

## Commands and results

Both runs used the repository-pinned Quint **0.33.1** and OpenJDK **21.0.13.1**.
Each reviewer used a separate evidence directory and Apalache server endpoint
(`localhost:8823` / `localhost:8824`) to avoid a shared-server startup race.
The final runs completed on 2026-12-10 before runtime implementation began.

```sh
nix develop .#quint -c quint --version
quint verify /checkout/spec/atomic_multi_ref_design.qnt \
  --backend=tlc --invariant=safety --server-endpoint=localhost:8823
# For every action whose name starts with bad:
quint verify /checkout/spec/atomic_multi_ref_design.qnt \
  --backend=tlc --invariant=safety --step="$control" \
  --server-endpoint=localhost:8823
git diff --exit-code -- src include python adapters
```

Each final safety check reported **672 generated states, 15 distinct states,
depth 2, empty queue**, and `No violation found`. Each of the following **25**
negative controls exited unsuccessfully with the actual TLC diagnostic
`Error: Invariant q_inv is violated.` in **both** independent runs:

- `badPartialBatch`, `badDuplicateRef`, `badTagForce`, `badCrossRootAncestry`
- `badLostETag`, `badPerRefCAS`, `badStageBeforeAllRoots`, `badMissingReceipt`
- `badIntentAlias`, `badRetryUnknown`, `badLookupExpiry`, `badTimestampIdentity`
- `badPartialTracking`, `badChangedDefinition`, `badMissingTagCAS`, `badTrackingRepair`
- `badPruneOnFailure`, `badAgeBoundary`, `badTTLBoundary`, `badTTLUnderflow`
- `badPruneNew`, `badOrderedIdentity`, `badMissingCapability`, `badACKBeforeClose`
- `badPartialACKTracking`

An earlier shared-server startup failed before checking and is not counted as
passing evidence. The final checks above ran successfully on the frozen model.

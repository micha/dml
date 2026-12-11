# Remote maintenance and recovery preimplementation evidence

## Authority boundary

This document records bounded design-check evidence, not an implementation
proof. [Validation policy](validation-policy.md) owns validation requirements;
[incremental sync](spec/incremental-sync.md) owns endpoint behavior.

## Frozen design

Both teammates independently reviewed and checked
[`remote_maintenance_and_recovery_design.qnt`](../spec/remote_maintenance_and_recovery_design.qnt)
before runtime edits, from baseline `f94c2c65cd7979ba7f7704711e32e4a794b05b17`.
The frozen model SHA-256 was
`0cdeb3221a4deeee0eaca557506b14ac2ce3bf4dd63a0763a691ce789c972422`.
`git diff --exit-code -- src include python adapters` passed before this
model-and-evidence-only commit. This commit precedes runtime implementation.

Bounds and assumptions are stated in the model. In particular, native graph
traversal, integrity checking, atomic transactions and collision-resistant
hashing are assumptions. No liveness or filesystem-containment proof is claimed.

## Commands and results

Both independent final runs used repository-pinned Quint **0.33.1**, TLC and
OpenJDK **21.0.13.1** on 2026-12-11, with separate evidence directories and
Apalache server endpoints (`localhost:8823` and `localhost:8824`).

```sh
nix develop .#quint -c quint --version
quint verify /checkout/spec/remote_maintenance_and_recovery_design.qnt \
  --backend=tlc --invariant=safety --server-endpoint=localhost:8823
# For every action whose name starts with bad:
quint verify /checkout/spec/remote_maintenance_and_recovery_design.qnt \
  --backend=tlc --invariant=safety --step="$control" \
  --server-endpoint=localhost:8823
git diff --exit-code -- src include python adapters
```

Each final safety check reported **266 generated states, 17 distinct states,
depth 2, empty queue**, and `No violation found`. All **18** negative controls
exited unsuccessfully with the actual diagnostic
`Error: Invariant q_inv is violated.` in both runs:

- `badMissingRecoveryCapability`, `badAnyBatchRoot`, `badUnreachableRoot`
- `badSavedDigest`, `badRejectedTracking`, `badSplitReadSnapshot`
- `badGCPrivilege`, `badIntegrityBypass`, `badPartialNativeCollection`
- `badNativeReceiptRetention`, `badLostCASBatchRoot`
- `badStagingPrivilege`, `badStaleInspection`, `badNotQuiescent`
- `badRetryWithoutReinspection`, `badIgnoreTransportClose`
- `badRetryUnknownMutation`, `badTrackBeforeCleanClose`

An initial parse failure (reserved identifier) and an unavailable Java executable
were corrected before the final frozen checks; neither is counted as passing.

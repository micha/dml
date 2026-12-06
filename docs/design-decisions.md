# DML design decisions

This document records agreed direction. It does not specify current behavior or
approve a future API or release. See the [as-built
specification](spec-next/README.md) for current contracts and the [design discussion
archive](https://github.com/micha/dml/blob/archive/dml-design/discussion.md) for
historical context.

## Python plumbing and porcelain

**Status:** Initial public plumbing implemented. See the
[Python core binding contract](spec-next/python.md). Broader plumbing and
porcelain remain open. The installed [unified `dml` CLI](spec-next/cli.md)
now provides explicit local administration and named-remote incremental sync as
an application boundary, not new native repository semantics. Runtime transport
options stay external; existing transfer module commands remain available.

- **C core:** Owns repository semantics. A supported operation that creates a
  DML commit and moves a ref atomically belongs in the core, including its
  preconditions, stale-ref handling and rollback. Keep the individual primitives
  available too. This does not make every application workflow a core operation.
- **Python plumbing:** Keep the public binding thin and expose core operations
  directly. Private replay instrumentation does not define the public API.
- **Python porcelain:** Add Python idioms such as transaction context managers,
  not new repository workflows. A context manager can manage transaction lifetime
  and abort on exception. It does not choose a ref or implement commit-and-ref
  publication in Python.
- **Validation:** As the public binding grows, use it for Quint core replay.
  Use focused Python tests for Python-specific presentation and lifetime
  behavior. See the [validation policy](validation-policy.md) for current
  testing practice.

The atomic publication example illustrates where semantics belong; it is not
a promise of a new core function or signature.

## Remote push and fetch

**Status:** Implemented: bundle transfer over filesystem/restricted SSH/direct
AWS S3, [resumable full sync](spec-next/full-sync.md),
[typed incremental sync](spec-next/incremental-sync.md),
[LMDB named remotes](spec-next/repository.md#named-remotes),
[two-mode executable adapters](spec-next/remote-adapters.md), and the
[unified `dml` CLI](spec-next/cli.md). Incremental S3 uses the separately packaged
`dml-remote-s3`; `daggerml` has no third-party runtime dependencies or S3 extra.
The older bundle and M1 commands are frozen transitional compatibility under the
[entry-point lifecycle policy](spec-next/README.md#transfer-entry-points-and-compatibility).

Still deferred: additional remote adapters; remote/CAS GC and external staging
cleanup; receipt expiry/pruning; remote ref deletion, force push, atomic multi-ref
updates and automatic pull/merge; and the historical execution-snapshot protocol.
These are not part of the completed tooling slices in the
[repository/sync delivery record](repo-sync-tool-design.md#delivery-slices).
The [remote push and fetch epic](epics/remote-push-fetch.md) records the earlier
bundle scope and evidence, not the complete current interface. The
[as-built ownership map](spec-next/README.md#concept-ownership) owns current contracts.

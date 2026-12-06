# Epic: Remote push and fetch

**Status: Historical Gen1 delivery record; those commands/APIs are removed.**
This is not a current API or validation contract. Current workflows use
[incremental sync](../../spec/incremental-sync.md) and the [unified CLI](../../spec/cli.md).
The original [SSH contract](https://github.com/micha/dml/blob/bd62e40/docs/spec-next/ssh-transfer.md),
[S3 contract](https://github.com/micha/dml/blob/bd62e40/docs/spec-next/s3-transfer.md), and
[filesystem example](https://github.com/micha/dml/blob/bd62e40/README.md#push-and-fetch-between-filesystem-repositories)
remain historical references only.
The [historical remotes draft](../spec/remotes.md) does not describe this implementation.

## Goal

Exchange a named DML snapshot between two repositories. Push publishes to a
selected remote ref without overwriting divergent history. Fetch records the
observed remote tip in a local tracking ref without moving a local head. Either
receiver can reopen its repository and read the snapshot and its full history
without access to the sender.

## First slice: one ref, two filesystem repositories

Start with two initialized repositories on the local filesystem. Reuse the
existing self-contained commit bundle and its limits; no object negotiation or
new wire format. First build the push-side primitives: export by ref and
conditional import and publication in one destination write transaction.

- **Both directions:** Resolve the selected source ref and export the exact
  commit from one read snapshot. The operation transfers that snapshot even if
  the source ref later moves. Compare the destination ref against an expected
  tip or expected absence. Validate and import the bundle and publish the ref
  together; a rejected operation leaves no new objects or ref changes of its own.
- **Push:** Create an absent destination ref or accept the same tip or a
  fast-forward. A fast-forward means the previous tip is reachable through any
  chain of commit parents, not just first parents. A dangling destination ref
  is not an absent ref. A valid same-tip push with a matching expectation is a
  no-op; it does not bypass the expectation check.
- **Fetch:** Update only the tracking ref for the selected remote and ref. If
  the source ref is missing, report that without deleting local state.
  The [tracking namespace](../../spec/repository.md#tracking-refs) is separate
  from heads. A matching expectation permits remote rewinds and divergence.

The receiving DML core owns repository checks and publication. Transport moves
requests and bundles; it does not decide ancestry or hold a repository write
transaction open across network I/O. A bundle's content IDs do not authenticate
its sender or transfer resources referenced by URI.

## Delivery and evidence

1. **Model conditional receive (done).** Use [Quint/TLC](../../validation-policy.md#design-with-tlc-validate-implementation-with-replay)
   to model source selection, competing writers, rejected updates, and collection
   around the publication boundary. Include two divergent pushes with the same
   expected tip: at most one publishes, and the loser leaves no new objects.
2. **Replay the filesystem round trip (done).** Core replay and native tests
   exercise atomic receive and malformed bundles. The separate
   [filesystem workflow](../../../tests/README.md#process-integration) covers create,
   fast-forward through a non-first parent, same tip, divergence, rewind, stale
   expectations in both directions, and missing source refs. It reopens the
   receiver to verify unchanged local heads and that fetched history survives
   garbage collection without the source.
3. **Carry the same operations over authenticated OpenSSH (done).** The
   [SSH workflow](https://github.com/micha/dml/blob/bd62e40/tests/README.md#ssh-push-and-fetch) separates a truncated
   request (no destination mutation) from a lost reply after publication (the
   client reports outcome unknown). Reading the current tip cannot establish
   whether that particular push committed.
4. **Apply an inspected tip locally (done).** [Guarded local apply](../../spec/transfer.md#guarded-local-apply)
   checks both inspected IDs and advances only the named local head. The
   process workflow does not require the remote after fetch.
5. **Publish bundles directly to AWS S3 (done).** The [S3 contract](https://github.com/micha/dml/blob/bd62e40/docs/spec-next/s3-transfer.md)
   uses immutable verified bundles and one conditional metadata object to
   publish a guarded head with its optional historical receipt. Receipt lookup
   is independent of the current head and exact bundle file. See the
   [S3 design and replay checks](https://github.com/micha/dml/blob/bd62e40/tests/README.md#direct-s3-push-and-fetch).
6. **Align generic snapshot selection and receipt lookup (done).** Each transport
   supports [`--source-id` and `lookup-receipt`](https://github.com/micha/dml/blob/bd62e40/docs/spec-next/transfer.md#selecting-and-tracking-a-remote-snapshot)
   while preserving the original command forms. Exact fetch guards the source
   snapshot independently of the destination tracking expectation.

## Design evidence

The [Quint model](../../../spec/remote_push_fetch_design.qnt) bounds the problem
to two clients, one destination slot, a separate local head, and a four-commit
source graph with divergent children and a two-parent descendant. It models
fetch as compare-and-swap without an ancestry restriction, so a remote rewind
can be recorded. This is the policy used by the filesystem slice. The model
assumes clean storage and atomic transactions; malformed bundles and failed
commits are abstract rejection cases, not byte-level or native fault checks.

With Java on `PATH` and Quint 0.34.0, run separately from CI:

```sh
mkdir -p build/remote-push-fetch-tlc
(cd build/remote-push-fetch-tlc && quint verify ../../spec/remote_push_fetch_design.qnt \
  --backend=tlc --invariants decision atomicPublish noResidue exactExport snapshotsAndRetention exclusiveDivergentPush \
  --search-observations)
```

TLC found no violation of the six invariants and reached all 14 observations,
including an otherwise-eligible stale push, a divergent race loser, a
second-parent fast-forward, and publication after the source ref moves and its
old closure is collected. Removing the destination comparison or substituting a
valid but unselected source tip each produced a counterexample. The model checks
safety, not liveness.

### Exact fetch selection

The [exact-fetch model](../../../spec/exact_fetch_design.qnt) distinguishes a tip
observation, source snapshot capture, and local receive. It uses two intact
commits and an absent source, with independent source and tracking writers.
The model assumes native bundle validation and atomic tracking receive; it
abstracts transport failure and does not check liveness. Run separately from
CI with Java and Quint 0.34.0:

```sh
mkdir -p build/exact-fetch-tlc
(cd build/exact-fetch-tlc && quint verify ../../spec/exact_fetch_design.qnt \
  --backend=tlc --search-observations)
```

TLC checked both invariants and reached all five observations, including
mismatch before the source snapshot and success despite movement after it.

### SSH publication and reply ordering

The [SSH Quint model](../../../spec/ssh_sync_design.qnt) adds one push, one later
tip read, and at most one independent writer. It assumes an authenticated
channel that can fail in either direction but cannot forge a response. It
abstracts the byte framing and reuses the atomic receive assumption from the
repository model.

```sh
mkdir -p build/ssh-sync-tlc
(cd build/ssh-sync-tlc && quint verify ../../spec/ssh_sync_design.qnt --backend=tlc \
  --invariants completeBeforePublish exactCAS exactTipAndClosure unrelatedRefUnchanged definiteReplies \
  --search-observations)
```

TLC with Quint 0.34.0 found no violation of the five safety invariants and
reached all eight observations. These include lost replies on both sides of
publication and histories in which a later read observes the same tip whether
or not the earlier push published. The process replay checks actual framing
and stored objects and refs; it is not a model check of OpenSSH. The separate
[loopback smoke](https://github.com/micha/dml/blob/bd62e40/tests/README.md#real-openssh-loopback-smoke-opt-in) runs
against the installed wheel and a real restricted OpenSSH endpoint. The
cross-platform replay gate does not start `sshd`.

### Guarded local apply ordering

The [local apply model](../../../spec/tracking_apply_design.qnt) bounds the problem
to one inspected tracking ref, one destination head, a four-commit graph with
two divergent branches and a second-parent path, and one applying caller.
A fetch writer and a separate head writer can each move their ref repeatedly
between inspection and acquisition of the apply write lock. Immutable objects
are preloaded, commit/read failures are abstract, and writer isolation is an
assumption. The model checks safety, not liveness or native storage behavior.

```sh
mkdir -p build/tracking-apply-tlc
(cd build/tracking-apply-tlc && quint verify ../../spec/tracking_apply_design.qnt --backend=tlc \
  --invariants decision isolated noResidue onlyHeadAdvances immutableObjectsAndOtherRefs \
  --search-observations)
```

TLC (Quint 0.34.0, Java 21) found no violation of the five invariants across
5,065 distinct states and reached all 12 observations. Removing either guard
or restricting ancestry to the first parent produced counterexamples. Separate
[core and process replay](../../../tests/README.md#exercised-behavior) cover the
actual call and the [inspect/apply example](../../../README.md#inspect-and-apply-a-fetched-tip).

Out of scope for this epic: automatic pull or merge, force push, pruning and
ref deletion, atomic multi-ref updates, incremental transfer, and remote execution.

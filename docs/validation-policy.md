# Development validation policy

## Authority boundary

This document owns validation selection and reporting for the C consolidation
branch. [Build and validation](../README.md#build-and-validation) owns commands;
[the as-built specification](spec/README.md) owns technical contracts.

## Current gate

Run `scripts/check.sh --quint` on the final relevant sources. CI runs this gate
on Linux and macOS and retains Meson logs (`windows-2022` C-core shards, the
`windows-core` aggregate, and Windows packaging are temporarily dropped from the
CI matrix; the sharding/inventory tooling remains in the repository for
re-enabling Windows later). The [inventory audit](../tests/README.md#ci-orchestration-and-process-watchdog)
checks every configured test exactly once across sharded slices, including future
additions, and rejects incomplete, duplicate, skipped or failed results. The
unsliced local command remains the complete final gate. A separate, parallel
Packaging job on the active CI runners builds and checks installed wheels; see
[installed wheel packaging](../tests/README.md#installed-wheel-packaging). The Quint
gate covers head and create-only local tag refs, tag-only full-closure retention,
guarded release and damaged-root rejection, atomic snapshot publication and rollback, caller-side conditional publication,
native record-stream transfer, caller-transaction DMLF delta import, independent
DMLK codec/interoperability vectors and the staged result round trip, read-only integrity and
reachability checks, explicit transactional garbage collection, transaction-scoped
statistics and validated local compact copies. It also runs
[independent interpreter conformance](../tests/README.md#interpreter-conformance),
public Python boundary and lifetime replay, native integrity, collection and
maintenance fault checks, native transfer boundary and fault checks, native repository/CAS sync-driver
ordering and bounded missing-piece replay, and separate Quint
workflow checks against the C handoff and Python examples. These cover
local maintenance through the public binding and CLI (also the installed wheel),
guarded local apply, disk-backed DMLL native API replay and boundaries,
new-process resumable incremental filesystem workflows, bounded native
record export and incremental receipts, cross-snapshot native-inventory push/fetch,
explicit typed-tag filesystem/restricted-SSH publication and tracking-only fetch
(absent-only tags, kind-bound receipts, concurrent tracking CAS, source integrity,
paused staging recovery and tag-only GC retention),
explicit typed executable/CAS tag publication/tracking (pre-capture negotiation,
absent-only tags, kind-bound nonretaining receipts, original-ETag conflicts,
all-parent tag closures and payload-free historical receipt recovery), exact receipt inspection/guarded
pruning, exact-ID remote head deletion (including one-shot CAS conflicts and
ambiguous writes/closes), explicit guarded packed CAS GC (catalogued-pack
retention, default index/root-membership/HEAD auditing, optional independent deep
body/head/tag-closure validation, depth-bound tokens, foreign/pagination rejection,
ETag/quiescence guards and partial/ambiguous sweep reinspection), local external-staging inspection and
guarded cleanup (including paused filesystem/SSH push recovery, local fetch native
rematerialization, reachable-only SSH/adapter single and distinct-batch recovery,
privilege-gated native remote GC/staging administration, no-follow containment and
partial deletion/reinspection), and metadata-capacity/concurrent-CAS/recovery workflows, atomic mixed multi-ref
push/delete and all-ref tracking fetch (DMLL v1, DMLP v1, complete-batch rollback,
exact-intent recovery, original-ETag publication and definition/ALL-tracking CAS),
and separate incremental repository-manifest/SSH and packed CAS/S3 workflow
checks (including native verified-index caching, selected-record delta planning,
recovery and selected-source integrity), online native repack (catalog-only
original-ETag publication, old-reader survival and zero deletion calls),
recorded scale handoff and local publication retry
[by filesystem path](../tests/README.md#recorded-scale-request-by-filesystem-path)
and [over SSH](../tests/README.md#recorded-scale-request-over-ssh), current
built-ins, composed node calls, closure-bound dependencies, captured ordinary
calls, and implementation-bound reuse.

The gate also runs the [installed-C consumer suite](../tests/README.md#installed-c-consumers):
a separate C-only install, public pkg-config discovery, external C compilation,
negative discovery/missing-artifact controls, native maintenance and the installed
process handoff. Packaging repeats this boundary check and requires its report;
Python wheels continue to exclude C development artifacts, including `dml.pc`.
Grow this suite whenever shared public C services are added. It requires
`pkg-config` as well as the existing build/Quint tools. Running its Python
orchestrator does not give the consumer binaries a Python dependency.

Without `--quint`, the command only compiles the C core; that does not validate
runtime behavior. See [Quint behavior checks](../README.md#quint-behavior-checks)
for tooling. CI does not measure coverage. The Packaging job audits both wheel
contracts, checks separate core-only and adapter-only installations, and runs the
installed CLI's Quint workflow and native/CAS adapter conformance on every OS.
Real SDK S3 conformance runs against a test-only SigV4 HTTP loopback on Unix.
Packaging also runs installed public single/batch synchronization over repository
and SDK CAS endpoints, plus installed CLI filesystem/S3 pause-resume, force,
delete-only and pull workflows. Windows explicitly skips the Unix-wrapper
checks, not the portable installed checks. Neither this nor the opt-in installed incremental and real OpenSSH
checks described in [incremental-sync validation](incremental-sync-validation.md) establishes real
AWS, IAM or TLS coverage. Packaging changes require both the final Quint gate
and `tests/check_packaging.py`.

The suites and coverage reports described at
[`feasibility-complete`](https://github.com/micha/dml/tree/feasibility-complete)
are historical evidence, not a passing gate for current code.

## Design with TLC, validate implementation with replay

- **Before implementation**, use [TLC through Quint](https://quint.sh/docs/model-checkers)
  for behavioral designs where exhaustive exploration adds value, such as changes
  to operation ordering, concurrency, or transactional guarantees. Build a small
  finite model, state its bounds and assumptions, and check invariants and any
  relevant liveness properties. A completed check establishes only the properties
  checked for that model and configuration, not for the eventual implementation.
- **During implementation**, use Quint's TypeScript backend to replay selected
  histories against the real implementation and check observations against the
  contract. This backend executes the spec; it does not use Z3. Z3 is used by
  Apalache, a separate model checker. Replay checks implementation behavior on
  the histories exercised; it is not exhaustive.
- **As the design evolves**, recheck the model when its behavior or assumptions
  change. Turn relevant TLC counterexamples into replay regression cases. Design
  checks complement replay; TLC is not part of the current CI gate.

## Choose evidence before running

- Map behavior changes or fixes to focused positive and negative checks against
  the current core. Cover relevant failure paths. Mocks do not substitute for real
  runtime checks of a changed mechanism.
- Use an installed consumer or equivalent boundary check when changing native
  build or installation behavior. For handoff changes, also run the
  [process integration against the installed C library](../tests/README.md#process-integration).
  For Python binding or packaging changes, run the
  [public binding checks against the installed wheel](../tests/README.md#replay-the-public-binding-against-the-installed-wheel).
  Use Valgrind when touching memory-critical paths.
- Prefer Quint for behavior that can be checked against live observations. Keep
  core API replay separate from application-level workflow suites. Keep model
  rules independent of observed implementation outcomes, and check that
  important success and rejection scenarios are exercised. Use focused native
  tests for fault injection and other low-level behavior better checked directly.
- Coverage is optional diagnostic evidence, not a percentage target or gate.
  Use it to investigate specific testing gaps rather than to drive test selection.
- Review the changed surface independently according to risk. Freeze the source
  identity and avoid concurrent changes to shared build directories during review.

## Report actual results

State what ran, what passed or failed, and what remains untested. Never count an
empty suite, skip, archived result, or unavailable platform as passing. Report CI
against its actual commit and job outcomes; missing jobs or logs are not evidence of
success. Investigate attributable or unknown failures. An inherited failure needs
evidence and an explicit, scoped acceptance exception with an owner and a follow-up;
do not relabel it as passing.

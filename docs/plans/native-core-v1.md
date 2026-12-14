# Epic: native semantic core and a clean v1 baseline

Status: **Completed historical delivery plan, M00–M30**. The assignments below
preserve the original native-core baseline; their per-record CAS design was
subsequently replaced by the completed [packed-CAS v1 epic](packed-cas-v1.md).
Current contracts live in the [as-built specification](../spec/README.md).
Validation, reviewed tree and commit identity are reported separately in
completion reports; this plan is not a passing test result.

Planning baseline: `0de22dcc1abc072874ecb4647186e5ebefc08e6c`. Recheck the
source revision and prerequisite results before handing off each milestone.

## Authority boundary

This document owns the epic's target scope, milestone boundaries, dependencies,
and acceptance criteria. It does not describe currently implemented behavior.
The [as-built specification](../spec/README.md) owns current contracts;
[design decisions](../design-decisions.md) records agreed direction;
[validation policy](../validation-policy.md) owns validation selection and
reporting. Follow the [documentation guidelines](../documentation-guidelines.md)
when implementing documentation changes.

## M00 architecture and successor entry points

- [Frozen architecture and exact target v1 shapes](native-core-v1/architecture.md)
  resolve all six gates. **Per-record CAS is retained**; packed CAS is excluded.
- [Live version/codec/producer/consumer and semantic ownership inventory](native-core-v1/inventory.md).
- [Bounded successor packets](native-core-v1/handoffs.md), starting with the
  [M01 dependency/name/lookup handoff](native-core-v1/m01.md).
- Installed C-only discovery uses Meson-generated `dml.pc`; the
  [installed-consumer harness](../../tests/README.md#installed-c-consumers)
  runs through the Quint gate and packaging. No native semantic service or
  format cutover is implemented in M00.

The packet and exact prerequisite completion SHA are the next team's bounded
input. Target contracts remain separate from as-built specs.

## Outcome

The epic is complete when:

1. **Reusable behavior lives in C.** Python bindings and porcelain provide type
   conversion, lifetime integration, ergonomic objects, and presentation—not
   independent domain rules.
2. **Every project-owned protocol, persisted format, schema, and profile has one
   current v1 contract.**
3. **There is no legacy support:** no historical readers, migrations, aliases,
   downgrade paths, old-peer emulation, compatibility handlers, or fallback
   shells.
4. **A standalone installed C consumer can exercise the shared behavior without
   Python.**
5. Current integrity, transaction, recovery, resource-bound, and
   uncertain-outcome guarantees remain intact.

This includes native high-level services for porcelain and synchronization, not
just additional low-level repository functions. Those services should remain
layered above generic record/storage validity.

## Version baseline

| Family | Final contract |
| --- | --- |
| Immutable records | Record format 1; implemented record kinds only (`1..6`). Remove unimplemented public placeholders (`DML_REC_TOMBSTONE`, `DML_REC_EXEC`, `DML_REC_EXEC_REQUEST`) and internalize `DML_REC_REF`. |
| Repository | Schema 1 with the final typed-ref layout, `DMLR` v1 named remotes, and explicit sidecar exclusions in `dml_repo_compact`. |
| Transfer streams | One DMLL v1 grammar supporting single-root, multi-root, and delete-only operations, cut over atomically with DMLM v1. |
| Native receipts | One DMLP v1 envelope with explicit current operation identity and sufficient inspection information. |
| Manifests | One DMLM v1 grammar with explicit identity and cardinality; no implicit-head interpretation. |
| Saved operations | One explicit typed v1 operation contract unifying single/batch intents and porcelain envelopes (`porcelain.json` v1/v2), including seals, resume identity, and lifecycle state. |
| CAS metadata | One per-record v1 metadata layout covering typed refs and receipts; M18 cuts over envelope/receipt identities together and M25 moves authority without another format rewrite. Packed CAS is excluded. |
| SSH and executable adapters | Current v1 contracts with mandatory declarations and no predecessor negotiation or scalar-only emulation. |
| Builtins and application profiles | Current v1 profiles. One shipped `map/get/v1` implementation, using keyed lookup; no retained `map/get/v2` handler. |
| External sidecar and administration reports | Current `.dml-incremental-sync-v1` sidecar layout and explicit current v1 administration tokens/reports; no pack cache directory. |

Distinct current operations remain distinct where necessary; they must not
masquerade as historical format versions.

Renumbering alone is insufficient: producers and consumers must implement the
canonical shape. Conversely, do not invent historical-origin detection for bytes
already valid under that shape.

External standards/API versions and arbitrary user data are outside this
renumbering. Archives may retain historical descriptions, but cannot define
current behavior or support obligations.

## Milestone execution rules

Each milestone is a bounded assignment to one team—not an invitation to explore
the entire epic.

Its handoff must contain:

- Frozen starting revision and completed prerequisites.
- One behavior family and its owning contract.
- A small primary implementation file set, plus an explicit consumer-update list.
- Proposed C boundary, ownership/lifetime rules, errors, and transaction semantics.
- Focused positive, negative, fault, and resource-bound cases.
- Explicit exclusions and completion evidence.

Teams should read that packet and the named sources, **not preload the complete
audits or repository history**.

If a milestone proves too large, split out a behavior-preserving prerequisite.
Do not solve context pressure by adding transitional formats, optional old
implementations, or dual readers.

### Common completion gate

Every implementation milestone must:

- Switch its affected callers and remove the replaced production implementation.
- Update `tests/check_packaging.py` and `tests/packaging_audit.py` in the same
  milestone when public `core` APIs or installed Python modules change—do not
  postpone packaging updates to M29.
- Update the owning contract and dependent documentation.
- Preserve independent test codecs and Quint verdicts.
- Keep core replay to one C API call per step; keep application workflows separate.
- Keep fault injection outside the installed library.
- Pass focused live checks, independent review, and `scripts/check.sh --quint` on
  frozen final sources.
- Run the automated installed-C consumer suite whenever public headers,
  libraries, or shared C services change; run wheel/packaging checks when the
  affected boundary requires them; use memory-checking tools for memory-critical
  changes.
- Maintain POSIX/Windows portability in new C I/O and path code (Windows CI is
  currently disabled in the validation matrix; report platform verification gaps
  honestly).
- Report actual results, limitations, and failures—not skips or historical
  evidence.

## Milestones

Dependencies below are minimum prerequisites, not permission for concurrent
edits to shared files.

### A. Foundations

Primary sources: `include/dml/`, `src/object.c`, `src/repo.c`,
`src/repo_check.c`, `src/record.c`, `src/transfer_file.c`, `python/dml_core.c`,
and `python/daggerml/_push_receipts.py` (plus cross-section receipt callers for
M04).

Contract owners: [records](../spec/records.md), [objects](../spec/objects.md),
and [repository](../spec/repository.md).

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M00 — Freeze architecture and v1 contracts** | Produce the version inventory, semantic-ownership map, native-layer boundaries, exact v1 shapes, and milestone handoff packets. Record agreed but unimplemented direction separately from as-built contracts. Stand up an automated installed-C consumer harness (and `pkg-config` or equivalent installed-consumer discovery) wired into validation/packaging so C-only verification grows per milestone rather than waiting for M30. | Every live version marker, codec, producer, consumer, and owning contract is assigned. Explicitly resolve before implementation: (1) **CAS v1 architecture**—adopt [packed CAS](../s3-packed-remote-design.md) (revising M18, M20, M22, M25–M28, and `dml_repo_compact`) or retain per-record CAS; (2) **library/header/binding topology**—single vs. layered C libraries, `include/dml/*.h` layout, and modularization of `src/repo.c` and `python/dml_core.c`; (3) **cross-layer error taxonomy**—whether `dml_status` stays strictly core-only with separate service-level status/outcome enums, plus error precedence; (4) **disk-backed indexing and canonical JSON rules**—ephemeral LMDB scratch limits (including Windows/32-bit `SCRATCH_MAP`), JSON number/string/escaping parity with standalone Python adapters, and C vendoring policy; (5) **restricted SSH server (`serve()`) ownership** (native C service/binary vs. thin Python RPC shell); (6) receipt inspection schema, optional-versus-mandatory capabilities, and Windows portability verification policy. | — |
| **M01 — Native dependency and lookup primitives** | Expose checked typed dependencies (wrapping internal `dml_object_refs_*` safely for untrusted inputs); expose native name validation and replace Python dependency decoding, redundant name regexes (`_porcelain*.py`, `remotes.py`, `_sync_files.py`, `cli.py`; standalone adapters stay independent), and avoidable reconstructed node lookups (`builtin.py`) with existing/native APIs. | All dependency kinds—including every commit parent—are covered. Borrowed-buffer lifetimes are explicit. Independent test parsers remain independent. | M00 |
| **M02 — Guarded ref primitives** | Add selected raw-ID read/expectation primitives and precise guarded head/index updates while retaining existing low-level unguarded primitives; replace full-list workarounds in `cli.py`, `_merge.py`, `_porcelain_builder.py`, and `_porcelain_sync.py`; provide the atomic definition-plus-all-tracking update needed after acknowledgment. | Missing, stale, malformed, and damaged-target behavior is specified and tested. Guard ordering is preserved. Current serialized Python updates are not misrepresented as existing races. | M00 |
| **M03 — Repository schema 1 and unsupported-kind cleanup** | Establish final schema 1; remove tombstone-body interpretation, remove unimplemented public record-kind placeholders (`DML_REC_TOMBSTONE`, `DML_REC_EXEC`, `DML_REC_EXEC_REQUEST`), and move `DML_REC_REF` to an internal scan tag in `src/repo_internal.h`. | Supported reads remain valid; unsupported kinds use ordinary rejection. Initialization never overwrites unrelated data. Integrity and GC still detect damage. Update affected Quint specs/models (`spec/typed_tracking_design.qnt`, schema-2 hex fixtures), `tests/lmdb_inventory.c`, native C tests, and the LMDB diagram. | M00 |
| **M04 — Native receipt v1 authority** | Replace DMLP5/6 with the canonical v1 receipt codec across `src/repo.c` and `src/transfer_file.c`. Expose receipt views and descriptor validation/digest authority; remove Python byte-offset decoding and digest reconstruction. | Single and batch identity, kind distinction, timestamps, retry, TTL, inspection, and exact prune tokens are covered. Unsupported shapes reject. No historical receipt reader remains. Update all receipt consumers (`_push_receipts.py`, `_atomic_sync.py`, `_object_store.py`, `_porcelain_maintenance.py`, `_incremental_ssh.py`, `remote_adapter.py`, `cli.py`); if inspection fields change, keep CAS receipt projection aligned in the same milestone. | M00, M03 |

M04 owns the complete receipt-family cutover, including native producers, Python
projections, inspection endpoints, fixtures, and contracts. It does not redesign
synchronization.

### B. Native porcelain

Primary sources: `python/daggerml/_merge.py`,
`python/daggerml/_porcelain*.py` (including `_porcelain_datums.py`,
`_porcelain_maintenance.py`, and `_porcelain_remotes.py`),
`python/daggerml/cli.py`, `python/daggerml/builtin.py`, and
`python/daggerml/calls.py`.

Contract owners: [Python APIs](../spec/python.md),
[internal builtins](../internal-builtins.md), and
[implementation-bound calls](../implementation-bound-calls.md), with native
ownership documented appropriately.

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M05 — History cursor** | Implemented: duplicated history walking (`_porcelain_maintenance.log()` and `cli._log()`) uses the [bounded native cursor](../spec/history.md) with first-parent and `all_parents` modes. | Deduplication, cycles, ordering, limits, explicit memory bounds for visited/active sets, and copied-result ownership are covered. Stopping at a limit does not claim validation of unvisited history. | M01 |
| **M06 — Guarded merge service** | Move ancestry analysis, genuine LCAs, resource bounds, and merge policy into C, updating both `_merge.py` and `cli.py` (`merge`/`pull`). May share internal commit-graph helpers with M05 without coupling to a single-root streaming cursor. | Criss-cross cases, strict policy, fast-forward, no-op validation, stale guards, damaged history, and resource failures are exercised. Caller owns the transaction; no retries or guard refresh. | M01, M02 |
| **M07 — Profile recognition and projection** | Move exact profile inspection, root resolution, selection, and provenance queries into C. | Distinguish ordinary user DAGs, incomplete profiles, computation failure, and corruption. ERROR-as-data and failed-node selection remain distinct. Reads do not pin or write. | M01 |
| **M08 — Profile construction and datum authoring** | Move collection/projection construction rules, recursive composite-datum authoring, and the canonical porcelain `Error` datum payload schema (`_porcelain_datums.py`) into typed native builders. | Canonical structure, datum deduplication/encoding, error payloads, and provenance are shared across C and Python callers. Python only freezes/converts host values and wraps results; no duplicate profile or error-payload schema remains there. | M07 |
| **M09 — Authoring append and WIP retention** | Move construction plans, captured bases, dependency writes, pinning, and WIP append behavior into C. | WIP parents remain the captured base; anonymous and overwritten nodes remain pinned. Transactions are short and never span user code. | M02, M08 |
| **M10 — Authoring finalization and failure lifecycle** | Move guarded finalize, promotion, abort, and explicit error-retention operations into C. | Head/index guards, sibling preservation, index deletion, stale exits, and allocation/commit failures are covered. Python context managers call explicit operations rather than implementing persistence policy. | M09 |
| **M11 — Builtin v1 simplification** | Establish the sole shipped v1 handlers and remove version-promotion/compatibility scenarios. Its bounded application follow-on also removes shipped `example.scale@1/@2`, argument-map `double@1/@2` and ordinary-call historical dispatch in favor of genuinely distinct current v1 implementation/capture identities; it does not rename old getter handlers. Update all affected examples and specifications in the same milestone—including `examples/recorded_builtins.py`, `examples/recorded_closures.py`, `examples/recorded_ordinary_calls.py`, `spec/builtins_*.qnt`, `spec/closure_rules.qnt`, `spec/ordinary_rules.qnt`, and `spec/live_scope_histories.qnt`. | Keyed `map/get/v1` is the sole shipped getter implementation. Former executable version pairs reject. Unknown URIs may remain ordinary data, not executable fallbacks. Closure and ordinary-call workflows retain distinct binding/capture-identity coverage without `map/get/v2`. | M00 |
| **M12 — Native builtin evaluation and inspection** | Move fixed evaluation, strict profile inspection, recomputation, and budgets into C. (Independent of M07 unless M00 specifies a shared internal DAG-profile helper.) | Preserve builtin-specific MAP/LIST restrictions rather than applying generic container semantics. Corruption, unsupported execution, and profile-budget failures are distinct. | M01, M11A |
| **M13 — Native recording and closure profiles** | Move recorder/profile authoring, argument-source validation, trace budgets, and closure put/inspect into C. (Independent of M08 unless M00 specifies a shared internal DAG-profile helper.) | Exact source identity, argument values, positions, poisoning, and ownership are covered. Python retains callback, thread, context, and exception integration. No scheduler or sandbox is introduced. | M12 |

The existing authoring, merge, collection, builtin, and closure workflow suites
remain application-level evidence. Native extraction also needs direct C and
native fault-path evidence.

### C. Transfer and persisted operation identity

Primary sources: `src/transfer_file.c`, `include/dml/transfer.h`,
`python/daggerml/_record_stream.py`, `python/daggerml/_incremental_files.py`,
`python/daggerml/_atomic_sync.py`, `python/daggerml/_sync_files.py`, and
`python/daggerml/remotes.py` (with explicit cross-section consumer updates in
`_staging_admin.py`, `_state_admin.py`, `_incremental_sync.py`,
`_porcelain_sync.py`, `_porcelain_batch.py`, `_push_receipts.py`,
`_object_store.py`, `_incremental_ssh.py`, `remote_adapter.py`, `cli.py`, and
`tests/remote_adapter_native_fixture.py` as noted per milestone).

Contract owners: [transfer](../spec/transfer.md) and
[incremental sync](../spec/incremental-sync.md).

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M14 — Canonical DMLL v1 and DMLM v1 grammar cutover** | Replace the DMLL v1/v2 split and the DMLM 2/3/4 split together with one canonical DMLL v1 stream grammar and one canonical DMLM v1 manifest grammar. Update `src/transfer_file.c`, Python producers/assemblers/splitters, `_staging_admin.py`, `_object_store.py`, and independent fixtures atomically so no transitional DMLM 2/3/4 format is introduced. | Single, shared multi-root, and empty delete-only streams and manifests work under one v1 grammar each. Complete dependency-first closure, limits, rollback, and wrong-root rejection remain intact. No alternative historical stream or manifest parser remains. | M00, M04 |
| **M15 — Native bounded snapshot export** | Move closure traversal, ordering, deduplication, bounds, and snapshot/ref selection into C using the M00-selected disk-backed index (replacing Python `sqlite3`). Update `_staging_admin.py`'s temporary scratch-artifact grammar in the same milestone. | Preserve disk-backed bounds (including Windows/32-bit scratch limits) and all-parent traversal. Reachable recovery uses live head/tag authorization—not GC retention. Failure removes only owned output and leaves repository state unchanged. | M01, M14 |
| **M16 — Native DMLM v1 codec, capture, and inventory** | Move canonical DMLM v1 parsing/building, split/assemble, typed piece checks, batch per-root capture, and native inventory into C. Replace temporary disposable-repository import/recapture work (`capture_batch`, `_union_from_pointers`) where native capture supplies the same result. | Digests cannot conceal wrong typed IDs. Per-root and union results are deterministic, bounded, and independently checked. All producers and consumers switch together. | M15 |
| **M17 — Canonical descriptors and structured data** | Provide shared native canonicalization/validation for service descriptors and identity-bearing structured data (replacing `python/daggerml/remotes.py` canonicalization/reserved-field logic and `_sync_files.py` JSON encoding). Keep repository remote values generically opaque. | Cross-language number, escaping, key-order, duplicate-field, size, and reserved-credential rules have independent vectors matching standalone adapters (including `dml-remote-s3`). Credentials/runtime options do not enter persisted identity. | M00 |
| **M18 — Saved-operation v1 cutover** | Establish the single explicit typed v1 saved-operation contract—unifying both saved intents (`intent.json`) and porcelain envelopes (`porcelain.json` v1/v2)—and update identity hashes, seals, staging/recovery readers, receipt-intents, wire payloads, and all consumers together across Sections C, D, and E. Establish CAS metadata v1 in the same envelope/receipt-identity cutover, avoiding an intermediate metadata-v2/new-receipt shape. | No missing-kind defaults, head/tag/batch profile split, `porcelain.json` v1/v2 split, or historical loader. Fresh push/fetch/force/batch, new-process resume, and mixed/altered-input rejection work across current backends. Unrelated resources are untouched. Enumerate and update every consumer (`_incremental_sync.py`, `_porcelain_sync.py`, `_porcelain_batch.py`, `_state_admin.py`, `_push_receipts.py`, `_object_store.py`, `_incremental_ssh.py`, `remote_adapter.py`, `cli.py`, and adapter test fixtures). | M04, M16, M17 |
| **M19 — Native saved-state lifecycle** | Move seal verification, lifecycle classification, resume rules, atomic state persistence, and cross-platform repository identity into a native service. | Copied, altered, incomplete, completed, and unresolved state are distinguished. Resume never refreshes guards or credentials into the seal. POSIX and Windows repository-identity semantics are explicit. Python becomes an adapter to the state service. | M18 |

M18 is an atomic identity-family cutover. Its packet enumerates every consumer
beforehand, including CAS receipt intents and the version-1 `metadata.json`
envelope. M25 moves this already-final codec/planning authority to C without
changing its persisted shape again. If that packet is too large, first consolidate existing
ownership without changing behavior; **do not split the cutover using temporary
formats**.

### D. Protocol, synchronization, and cleanup

Primary sources: `python/daggerml/_incremental_ssh.py`,
`python/daggerml/_sync_ssh.py`, `python/daggerml/remote_adapter.py`,
`python/daggerml/_incremental_sync.py`, `python/daggerml/_remote_admin.py`,
`python/daggerml/_porcelain_sync.py`, `python/daggerml/_porcelain_batch.py`,
`python/daggerml/_state_admin.py`, `python/daggerml/_staging_admin.py`,
`python/daggerml/cli.py`, and protocol-contract portions of
`adapters/dml-remote-s3/dml_remote_s3.py`.

Contract owners: [incremental sync](../spec/incremental-sync.md),
[remote adapters](../spec/remote-adapters.md), and
[Python APIs](../spec/python.md).

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M20 — Strict current v1 protocols** | Establish native semantic validators (including `_remote_admin.py` maintenance-result validation) and current request/reply contracts. Schedule M24 before removing the final Python repository-endpoint semantic branches; CAS driver policy remains assigned to M25–M28, not the standalone SDK shell. Remove older SSH handshakes, omitted declarations, and scalar-only batching fallbacks. Implement M00's decided ownership for the restricted SSH server (`serve()` / `LocalEndpoint`). Update `adapters/dml-remote-s3/dml_remote_s3.py`, `tests/check_remote_adapter.py`, adapter test fixtures, and `tests/check_packaging.py`'s `protocol()` check atomically. | Mandatory declarations and batch operations are required before staging. Current permissions remain independently optional. Explicitly unsupported operations reject rather than emulate an older peer. Standalone adapter conformance passes under the strict v1 contract. | M00, M18, M24 |
| **M21 — Shared session-outcome state machine** | Centralize sticky mutation, framed rejection, timeout/EOF, and final-clean-close classification. | Early success followed by failed close is not ACK. Failure after attempted mutation remains unknown where required. SSH/executable drivers share policy while retaining host process/pipe management. | M20 |
| **M22 — Native synchronization driver** | Move transfer planning, progress/order rules, inventory decisions, pause/resume actions, and publication transitions into a transport-neutral C state machine whose action/event contract explicitly covers both repository-mode and M00-selected CAS-mode flows (avoiding driver rework in M26). | Host code executes typed actions and returns I/O events; it does not independently decide synchronization semantics. No writer spans network I/O, uncertain retry, or captured-guard refresh. | M15, M16, M19, M21 |
| **M23 — Public synchronization and post-ACK integration** | Make Python single/batch synchronization thin wrappers over the native driver and guarded local publication primitive. Coordinate CAS-endpoint wiring cleanly with M26 (avoiding throwaway Python-CAS bridge code where M25–M26 can be sequenced ahead or alongside). | Remote ACK plus stale tracking is reported as local conflict/recovery, not remote rollback. One stale row rolls back the entire local batch. Public APIs and installed CLI exercise the native path. | M02, M22 |
| **M24 — Native cleanup policy and safe filesystem traversal** | Move state/staging grammar, classification, tokens, deletion planning, partial-failure policy, and the OS-level no-follow containment and handle-identity checks (POSIX `openat`/`O_NOFOLLOW`/`fstat` and Win32 `CreateFileW(OPEN_REPARSE_POINT)`/`GetFileInformationByHandle`) into a native administration service so standalone C consumers can run cleanup safely without Python. | No-follow checks, unknown entries, hardlinks, copied paths, stale tokens, caller-owned recovery, and partial deletion are covered across native C and Python callers. Cleanup never opens LMDB. Quiescence is a precondition—not a lock or security boundary. | M19 |

Standalone adapters retain SDK and process I/O responsibilities. They do not
acquire a mandatory `libdml` or Python-core dependency merely to share driver-side
semantics.

### E. CAS services

> **M00 resolved decision:** Retain the per-record CAS architecture:
> `dml-cas-typed-refs-v1`, digest-named `manifests/` and `pieces/`, all-published
> preflight and closure-retaining CAS receipts. M18 cuts metadata/receipt identity
> over atomically; M25–M28 extract its native services. Packed CAS, DMLF/DMLK,
> pack-index caches and repacking are excluded; the packed design remains a
> separate successor, now completed in [packed-CAS v1](packed-cas-v1.md).
> These exclusions describe this epic's baseline, not the current implementation.
> `dml_repo_compact` still copies only validated LMDB, not
> sidecars, caller state or external caches.

Primary sources: `python/daggerml/_object_store.py`, CAS portions of
`python/daggerml/_atomic_sync.py`, and their adapters.

Contract owners: [incremental sync](../spec/incremental-sync.md) and
[remote adapters](../spec/remote-adapters.md).

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M25 — CAS metadata v1 authority** | Move typed metadata parsing, validation, identity, and bounded planning into C using the M00-selected bounded ephemeral LMDB index (replacing Python `sqlite3`); retain the metadata/receipt version-1 shape already established in M18. | Current refs/receipts are explicit and strict. Unsupported shapes reject before mutation. Native scratch-import validation is not replaced by hashes. SDK-specific behavior remains outside C. | M04, M16–M18 |
| **M26 — CAS staging and publication** | Move all-published preflight, immutable staging decisions, original-ETag publication, and atomic refs-plus-receipt publication into a callback-driven native service integrated with the M22 driver. | Validate every retained root before PUT; staging must not repair an existing damaged closure. Never adopt a newer ETag or retry a lost CAS. Single and batch publication use the same authority. | M22, M25 |
| **M27 — CAS receipt/ref administration** | Move exact receipt inspection/pruning, expiry policy, and guarded remote-ref deletion decisions into C. | Exact tokens and original guards are retained; ambiguous writes remain ambiguous. Native receipts and CAS receipts keep their different retention semantics. Routine operations require no list/delete permissions. | M21, M25, M26 |
| **M28 — CAS GC planning and execution (complete)** | Native `dml/cas.h` and `src/cas_gc.c` own complete retention validation, bounded LMDB inventory, exact tokens/reports, guarded sweep planning, and partial/unknown-outcome handling. Python supplies transport and report conversion only. | Retain all live head/tag/receipt closures; reject foreign/incomplete inventories. Require explicit guards and quiescence. Partial sweep requires reinspection, not reuse of an old token. Routine sync never invokes GC. | M25, M27 |

These are separate services over bounded I/O callbacks, not networking or SDK code
inside `repo.c`.

### F. Consolidation and final proof

| ID | Scope and deliverable | Milestone-specific acceptance | Depends on |
| --- | --- | --- | --- |
| **M29 — Final Python/package surface cleanup** | Remove `_incremental_sync.py`'s redundant installed client CLI grammar (migrating remaining test drivers—`tests/incremental_consumer.py`, `tests/tag_cli_consumer.py`, `tests/run_incremental_sync.py`, `tests/smoke_incremental_sync.py`, `tests/run_tag_transport.py`, and `tests/run_incremental_protocol.py`—onto `dml`), remove same-wheel native-method compatibility checks (`native_capability()`), empty modules, obsolete aliases, and historical-name inventories. Retain one client grammar (`dml`) and only the necessary restricted-server entry point. | Python contains no independent domain codecs, state machines, or policies covered by native services. Packaging tests assert the current surface rather than maintaining extinct APIs. Examples use only current v1 interfaces. | M01–M28 |
| **M30 — Independent epic acceptance** | Review the completed ownership/version inventories; exercise the automated installed C consumer suite alongside Python, CLI, adapter, and workflow boundaries. Close documentation and packaging drift. | All exit criteria below have evidence on one frozen revision. No unresolved compatibility or Python-semantic residue is silently accepted. | M29 |

M29 is final residue removal plus the final test-driver migration off the
redundant `_incremental_sync` CLI. Earlier milestones must not postpone deleting
their replaced implementations or updating `tests/check_packaging.py` /
`tests/packaging_audit.py` to M29.

## Scheduling and context control

After M00, the foundation work can divide into independent behavior families.
Subsequently:

- **Local porcelain:** M05–M10 (history, merge, profiles, authoring) and
  M11–M13 (builtins and closures) can proceed as two parallel tracks unless M00
  introduces a shared internal DAG-profile helper.
- **Transfer:** M14–M16 (starting M14 after M04 to serialize `src/transfer_file.c`).
- **Descriptors/state/protocol:** M17 onward, following the stated dependencies.
  M24 follows M19 and precedes M20 so the restricted repository server can become
  a genuinely thin shell rather than retaining cleanup policy in Python.
- **CAS:** after M00 resolves the CAS v1 architecture and the required identity,
  transfer, and protocol foundations land.

Parallelism is limited by ownership, not merely dependency arrows:

- Serialize edits to shared headers, `src/repo.c`, `src/transfer_file.c`,
  `python/dml_core.c` (until modularized per M00), and build/install manifests.
- Use isolated worktrees and build directories. Place worktrees under
  `worktrees/<owner>/<repository>` as required by the repository guide.
- Review frozen revisions.
- Each milestone hands successors a short API/contract/result summary—not its
  entire working conversation.
- Revisit models before implementation when ordering, concurrency, or
  transactional assumptions change.

## Final epic acceptance

The final review must establish:

- Every live project-owned versioned contract is **v1 only**.
- No old-format loader, migration, downgrade, alias, alternate historical
  handler, or compatibility fallback remains.
- Python no longer implements receipt layouts, dependency semantics, merge
  rules, authoring persistence policy, profile validation, synchronization
  state, or CAS publication/GC policy.
- Remaining Python code has an explicit host-language, presentation,
  application, SDK, or test responsibility.
- Installed C consumers demonstrate the shared services without Python.
- Independent negative cases reject obsolete shapes without retaining old
  implementations.
- Current safety guarantees and bounded-resource behavior have native evidence.
- Active contracts, examples, packaging, and the
  [LMDB diagram](../lmdb-entity-diagram.html) agree with implementation.
- `scripts/check.sh --quint` and applicable packaging/installed-consumer checks
  pass on the final revision.

The result is a single current system—not a new C implementation surrounded by
preserved Python behavior or renamed development-era compatibility layers.

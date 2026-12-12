# Bounded successor packets

Status: Planned implementation assignments, not implemented interfaces.

## Authority boundary and dispatch rules

The [epic](../native-core-v1.md) owns milestone dependencies;
[architecture](architecture.md) owns exact target shapes, shared lifetimes,
transaction rules, errors and resource ceilings; [inventory](inventory.md) owns
the exhaustive consumer-update list. Each packet below adds only its local
exceptions and focused scope. The [M01 packet](m01.md) is the first ready handoff.

**Frozen start for every packet:** the coordinator records the exact prerequisite
completion commit(s), resolves a single source commit/tree, verifies a clean
intended source set and records completed focused/Quint/installed-C/packaging
gates before dispatch. The original planning baseline is
`0de22dcc1abc072874ecb4647186e5ebefc08e6c`; it is not the execution start of later
milestones. Never substitute a moving branch name or a historical passing run.
M01 starts at the exact M00 completion commit supplied with this document.

**Shared completion evidence:** switch all named production consumers and remove
replaced semantics in the same milestone; update the owning as-built contract,
packaging audits for changed public methods/modules, installed C cases and
independent fixtures. Run focused positives, negatives, fault and resource cases,
`scripts/check.sh --quint`, installed C and applicable packaging on frozen final
sources. Memory-critical APIs also require memory checking. Independent reviewer
records the reviewed tree and substantive-fix recheck. Report actual platforms,
outputs, gaps and exact commit/tree. No push, successor team launch or unrelated
refactor is implicit in a packet.

All C names below are **proposed boundary sketches**, not existing symbols.
Owned results use buffers/opaque handles; views borrow only for their documented
call/cursor lifetime. Every packet inherits architecture ownership/empty-output,
no-network-writer, no-guard-refresh, error-cause and uncertainty rules.

## Foundations

### M01 — Dependencies, names and lookup

Use [the complete M01 packet](m01.md). Prerequisite M00. Contract: objects,
records and Python binding. No schema/profile/transfer grammar changes.

### M02 — Guarded refs and local acknowledgment integration

- **Prerequisite/contract:** M00; repository refs and Python binding.
- **Primary:** `include/dml/repo.h`, `src/repo.c` ref module,
  `python/dml_core.c` repo methods. Consumers: `cli.py`, `_merge.py`,
  `_porcelain_builder.py`, `_porcelain_sync.py`, `_porcelain_batch.py`,
  `_porcelain_tracking.py`, `remotes.py` plus inventory packaging/native fixtures.
- **Boundary:** raw-ID ref read with explicit present flag (validates row bytes,
  does not dereference target), typed expected guards, guarded head/index update,
  and atomic named-definition-plus-ALL-tracking update. Caller owns writer;
  copy all result IDs; visitor bytes never escape their call.
- **Errors/order:** validate args/mode, stored guard shape, original expectation,
  target validity, then writes. New services are guards-first; existing low-level
  tracking target-first behavior remains unchanged. Any mutation failure poisons
  the writer; one stale batch row rolls back every row and definition operation.
- **Cases:** positive absent/create, matching head/index, all-tracking ACK;
  negative missing/stale/malformed guards, damaged proposed target and damaged
  stored row, same-name head/tag separation; fault allocation/put/commit rollback;
  resource 256-row batch and bounded enumeration. Exclude automatic retries,
  hidden guard refresh and claims that today's serialized Python has new races.

### M03 — Schema 1 and unsupported kinds

- **Prerequisite/contract:** M00; records/repository and LMDB diagram.
- **Primary:** `record.h`, `record.c`, `repo.c`, `repo_internal.h`, repo-check
  classification, binding exported constants. Consumers: inventory schema row,
  **`tests/installed_maintenance.c`**, typed tracking model/hex fixtures.
- **Boundary:** retain existing APIs; schema constant becomes 1; remove tombstone
  body interpretation and unsupported public kinds; REF becomes private scan
  classification. Existing transaction and buffer ownership do not change.
- **Errors/order:** unsupported schema/kind uses ordinary existing rejection;
  reject nonempty unrelated environment before initializing anything. No loader,
  migration, namespace wipe or version-origin detector.
- **Cases:** positive current supported objects/refs/integrity/GC/compact;
  negative old schema, unsupported kinds, malformed schema and unrelated DB;
  fault initialization/commit failure rollback; resource existing map bounds,
  no rewrite scan during open. Update visualization only for actual schema change.

### M04 — Sole receipt v1 and native inspection

- **Prerequisite/contract:** M00/M03; repository receipt bytes, transfer,
  incremental/CLI receipt projection.
- **Primary:** focused receipt module from `repo.c`, `repo_internal.h`,
  `transfer_file.c`, public `repo.h`/`transfer.h`, binding, `_push_receipts.py`.
  Consumers: every receipt row in inventory, especially `_atomic_sync.py`,
  `_object_store.py` and installed maintenance fixture. Do not postpone CAS
  inspection to M25 or leave Python descriptor hashing authoritative.
- **Boundary:** validated receipt view/descriptor cursor, descriptor digest and
  inspection authority implement architecture DMLP v1. Borrow input bytes until
  view/cursor close; copied inspection survives transactions. Import+receipt+TTL
  are one short writer; lookup/inspection are metadata-only read operations.
- **Errors/order:** malformed caller token vs damaged stored receipt stay distinct;
  exact match ignores created time but binds complete identity; collision before
  current target access. Stale exact prune token never deletes. Failed import
  publishes neither objects/refs nor receipt.
- **Cases:** positive one/many/mixed/delete-only updates, exact retry, full
  inspection, inclusive TTL/prune; negative v5/v6, count/hash/order/flag damage,
  token/time overflow and ID collision; fault allocation/put/commit rollback;
  resource maximal 256 descriptors/512-KiB token/list envelope. No sync redesign.

## Local semantic services

### M05 — Bounded history cursor

- **Prerequisite/contract:** M01; repository history semantics and Python log.
- **Primary:** new `history.h`/`history.c`, shared private commit-graph helper,
  binding; consumers `_porcelain_maintenance.log`, `cli._log`, history tests.
- **Boundary:** `history_open/next/close`, first-parent or all-parent mode and
  explicit limit, caller-owned read snapshot or cursor-owned read snapshot
  (choose one documented constructor). Copy commit rows; bounded disk visited/
  active/pending sets, no borrowed transaction pages in returned reports.
- **Errors/order:** distinguish missing/corrupt reachable history, limit and
  scratch resource failure. Reaching requested limit does not validate unvisited
  ancestors. Never pin/write. Cases: positive deterministic parent ordering and
  dedup; negative cycles/damaged parents/invalid options; fault scratch/cursor/
  allocation cleanup; resource deep/wide histories, zero/finite limits and
  reduced scratch-map exhaustion. Exclude merge policy.

### M06 — Guarded merge

- **Prerequisite/contract:** M01/M02; repository guards + Python merge policy.
- **Primary:** `merge.h`/`merge.c` and private graph helper, binding;
  `_merge.py`, CLI merge/pull. Reuse M05 helpers only when available; do not
  require its single-root cursor or broaden dependencies.
- **Boundary:** analysis plan then guarded apply in caller writer, explicit strict/
  fast-forward policy; plan copies bases/guards/results. Validate original guards
  before history dereference and recheck in apply; no retry or nested writer.
- **Errors/order:** stale conflict, damaged history, unsupported policy and
  resource failure are separate; no-op still validates required state. Cases:
  positive FF/no-op/genuine LCA/criss-cross; negative ambiguous bases/strict policy/
  stale head or index/missing ancestor; fault allocation/write/commit rollback;
  resource graph node/edge/depth/map limits. Pull retains fetched tracking on
  rejected local merge. Exclude automatic reconciliation/network policy.

### M07 — Exact porcelain profiles and provenance

- **Prerequisite/contract:** M01; Python profiles/collections/provenance.
- **Primary:** `profile.h`/`profile.c`, checked DAG helper, binding;
  `_porcelain_profiles.py`, `_porcelain_nodes.py`, read portions of
  `_porcelain_datums.py`/`_porcelain.py`.
- **Boundary:** read-only recognize/resolve/project/select/provenance queries;
  copied result with explicit classification `ordinary|incomplete|valid|failed`;
  structural corruption is an error, ERROR-as-data is not computation failure.
- **Cases:** positive each collection/projection/key role and failed-node
  selection; negative extra/missing/mistyped bindings, corrupt dependencies and
  ordinary user DAGs; fault result/scratch allocation; resource profile visit
  budgets/deep provenance. No pin/write/evaluation; share access helpers with
  builtin inspection, not permissive profile policy.

### M08 — Profile/datum/Error construction

- **Prerequisite/contract:** M07; Python profiles and canonical Error payload.
- **Primary:** `author.h`/profile builder module, binding;
  `_porcelain_datums.py`, `_porcelain_profiles.py`, construction portions of
  `_porcelain_nodes.py`. Generic record encoders remain unchanged.
- **Boundary:** typed builders taking frozen scalar/ID/container plans, explicit
  caller writer and owned copied result IDs. Native owns recursive authoring,
  dedup and error-payload schema; Python freezes host values only.
- **Cases:** positive nested LIST/SET/MAP, canonical dedup/provenance/Error payload;
  negative cycles/unsupported host conversion/duplicate or invalid map keys/
  mismatched profile IDs; fault every allocation/write with poisoned-writer
  rollback; resource nesting/member/record-size budgets and checked arithmetic.
  No writer across callbacks and no builtin MAP/LIST policy substitution.

### M09 — Captured authoring plans and WIP append

- **Prerequisite/contract:** M02/M08; authoring lifecycle in Python contract.
- **Primary:** author plan/WIP module, `author.h`, binding;
  `_porcelain_builder.py`, relevant `_porcelain.py` methods.
- **Boundary:** immutable captured-base plan; short explicit writer operations
  for dependency writes, pinning and index/WIP append. Plan copies guards and
  staged identities; Python callbacks run with no writer open.
- **Cases:** positive captured-base parents, anonymous/overwritten node retention,
  incremental append; negative stale guards/wrong repository/invalid profile;
  fault allocation/append/commit rollback; resource bounded planned nodes/IDs/
  nested authoring. Exclude finalize/promotion and long transaction sessions.

### M10 — Finalize/promote/abort/failure retention

- **Prerequisite/contract:** M09; authoring lifecycle.
- **Primary:** author finalization module/binding; `_porcelain_builder.py`
  context exit/promote/abort paths.
- **Boundary:** explicit guarded operations returning copied commit/ref outcomes;
  caller writer atomically updates head/index and retains requested errors.
  Host context managers select an operation, not implement persistence policy.
- **Cases:** positive finalize/promote/abort/explicit retained error and sibling
  preservation; negative stale head/index/cross-repo plan/repeated terminal call;
  fault every allocation/write/commit leaves no partial publication; resource
  bounded pins/parents/plan cleanup. No hidden retry, automatic error deletion or
  reinterpretation of user exceptions as durable computation failure.

### M11 — Current builtin and example identities

- **Prerequisite/contract:** M00; builtins, closures/ordinary/application docs.
- **Primary subpacket A:** `builtin.py` shipped source dispatch and
  `examples/recorded_builtins.py`, composition/closure/ordinary consumers plus
  `spec/builtins_*.qnt`, `closure_rules.qnt`, `ordinary_rules.qnt`,
  `live_scope_histories.qnt`. Sole keyed map/get/v1; delete v2 handler and
  compatibility/version-promotion workflow rather than aliasing it.
- **Primary subpacket B:** bounded follow-on over `examples/recorded_calls.py`
  shipped `example.scale@1/@2` dispatch/selection slots and its version/reuse
  workflows. Replace historical variants with genuinely distinct **current**
  implementation identities (direct/decomposed composition), both v1; preserve
  captured-identity/reuse tests. Also update `examples/recorded_argument_maps.py`
  shipped `double@1/@2` dispatch to current multiply/add implementation names,
  both v1, retaining distinct callable traces and current role structures.
  Serialize A/B shared docs; M12 needs completed A,
  final M11 requires B. Do not rename two old getter handlers and call them new.
- **Boundary:** no new C API yet; retained v1 roles are the input to M12. No
  lifetime/transaction changes. Unknown URIs remain ordinary data, not execution.
- **Cases:** positive keyed lookup, distinct closure/ordinary capture identities,
  current example implementations; negative obsolete executable pairs and
  compatibility scenarios; fault existing evaluator/writer error preservation;
  resource existing profile budgets. Update README/examples and workflow oracles
  atomically per subfamily; arbitrary user URI data is not renamed.

### M12 — Native builtin evaluation/inspection

- **Prerequisite/contract:** M01/M11A; internal builtins.
- **Primary:** `builtin.h`/`builtin.c`, private checked DAG access, binding;
  evaluation/inspection parts of `builtin.py`. No dependency on M07 recognizer.
- **Boundary:** fixed-handler inspect/evaluate/recompute over caller transaction,
  explicit budgets and owned copied result/profile IDs. No general evaluator.
- **Cases:** positive every sole shipped handler, strict profile/recomputation;
  negative corrupt dependency, unsupported URI, wrong builtin MAP/LIST shape,
  computation-error result; fault allocations/writes poison writer and roll back;
  resource all profile/map/argument/position/visit limits. Unsupported execution,
  corruption and budget failure remain distinct, no fallback handler.

### M13 — Native recording and closures

- **Prerequisite/contract:** M12; builtin/closure/implementation-bound contracts.
- **Primary:** `calls.h`/`calls.c` profile/trace module, binding;
  `calls.py`, recording parts of `builtin.py`, recorded example API callers.
- **Boundary:** recorder state owns copied input/capture IDs; explicit append,
  poison/finalize and closure put/inspect operations; short caller writers.
  Python retains callbacks, threads, contexts and exception handling.
- **Cases:** positive exact arguments/sources/positions/captures/returned node;
  negative mismatched provenance, duplicate slots, poisoned/cross-scope append,
  malformed closure; fault trace allocation/write/commit rollback; resource
  arguments/positions/trace-record/capture budgets. No scheduler, sandbox or
  transaction across application execution.

## Transfer, structured identity and saved state

### M14 — Atomic DMLL/DMLM grammar cutover

- **Prerequisite/contract:** M00/M04; transfer + incremental manifests.
- **Primary:** `transfer_file.c`, `transfer.h`; `_record_stream.py`,
  `_incremental_files.py`, `_atomic_sync.py` grammar. Consumers include
  `_sync_files.py`, `_staging_admin.py`, `_object_store.py`, `_state_admin.py`,
  every inventory stream fixture and **installed maintenance C**.
- **Boundary:** architecture sole multi-root DMLL v1 and DMLM v1, explicit kind in
  operations/pointers. Keep existing APIs' ownership/atomicity; scalar APIs
  require exactly one root. Change both grammars/consumers in one source freeze.
- **Cases:** positive one/shared-many/zero-delete roots, independent bytes and
  manifests; negative obsolete 32-byte header and DMLM2/3/4, duplicates/wrong
  roots/kinds/order/trailing bytes/hash lies; fault short I/O/alloc/map/write/
  commit rollback; resource all count/byte/root/line bounds. No transitional
  manifest reader and no provenance-origin detector for already-valid bytes.

### M15 — Native bounded snapshot export

- **Prerequisite/contract:** M01/M14; transfer export and staging scratch grammar.
- **Primary:** new export module/`transfer.h`, LMDB index helper, binding;
  `_record_stream.py`, capture callers; `_staging_admin.py` scratch grammar.
- **Boundary:** export selected roots/ref expectations in one caller-owned read
  snapshot to a fresh owned file; native typed dependency DFS/dedup/order/index.
  Reachable recovery authorizes from live head/tag ancestry in that snapshot,
  never index/tracking/receipt retention. Return copied selected roots/hashes.
- **Cases:** positive all-parent shared closure and live-reachable selection;
  negative cycle/missing object/moving selection/wrong root/unreachable saved ID;
  fault scratch map/cursor/disk-full/short write/fsync removes only owned output;
  resource deep/wide graphs, 256 roots, 1-TiB arithmetic, Windows/32-bit reduced
  map limits. No network calls or writer; remove Python SQLite traversal.

### M16 — Native manifest/inventory/capture

- **Prerequisite/contract:** M15; DMLM/incremental capture.
- **Primary:** `manifest.h`/`manifest.c`, binding;
  `_incremental_files.py`, `_atomic_sync.py` split/assemble/capture/inventory.
- **Boundary:** streaming parse/build/iterate, typed piece validation and per-root
  plus union capture. Own iterator/file handles and bounded scratch; copy rows
  beyond callback lifetime. Replace disposable-repo recapture where equivalent.
- **Cases:** positive deterministic per-root/union/empty delete manifests and
  native inventory; negative digest-valid wrong typed ID/size/root/order/trailing
  bytes; fault read/write/alloc/scratch/import failure cleanup; resource line/
  manifest/record/count/index limits and bounded 64-KiB I/O. No hash-only validity
  shortcut, no dual Python production codec.

### M17 — Canonical structured data and descriptors

- **Prerequisite/contract:** M00; remote descriptor and identity JSON contracts.
- **Primary:** `structured.h`/`structured.c`, private vendored parser/number
  conversion, binding; `remotes.py`, `_sync_files.py`. Update adapter parity tests,
  S3 independent codec vectors and third-party/license manifests.
- **Boundary:** bounded parse/canonicalize/schema-check API returning owned ASCII
  bytes; descriptor validation/reserved rules only in target subtrees. Low-level
  remote storage stays opaque. No I/O/network/writer.
- **Cases:** positive architecture integer/float/Unicode/escaping/key vectors and
  built-in/plugin targets; negative duplicate/reserved/nonfinite/UTF-8/surrogate/
  size/depth cases, locale dependence; fault parser/formatter/output allocations
  leave empty outputs; resource 4096-byte targets and per-document limits,
  arbitrary integers without binary64 coercion. Native vs independent Python
  byte parity required; vendored symbols private, no build downloads.

### M18 — One operation identity family

- **Prerequisite/contract:** M04/M16/M17; saved operation + Python/CAS identities.
- **Primary:** `operation.h` codec module/binding; `_incremental_sync.py`,
  `_atomic_sync.py`, `_porcelain_sync.py`, `_porcelain_batch.py` state codecs.
  Consumer list is **every saved-operation inventory row**, notably
  `_push_receipts.py`, `_object_store.py` **metadata receipt intents**,
  `_incremental_ssh.py`, `remote_adapter.py`, `_state_admin.py`,
  `_staging_admin.py`, `cli.py`, `examples/recorded_calls.py`, adapter fixtures.
- **Boundary:** architecture exact intent/local/seal/binding/marker schemas,
  copied normalized descriptors/guards, scalar as one-row array; no
  porcelain.json. Native codec owns validation/digests; lifecycle policy M19.
- **Errors/atomicity:** identity cutover is one commit family across native,
  Python, CAS stored receipts and wire consumers. Establish the complete CAS
  metadata **version 1** in this same cutover; M25 moves its authority into C
  without changing bytes again. No dual reader or intermediate version-2 receipt
  wrapper. Unsupported saved states reject
  untouched; no remote mutation is needed to parse state.
- **Cases:** positive fresh single/batch/force/fetch/push plus new-process reload,
  explicit empty delete stream, named/unnamed local envelopes; negative missing
  kinds/defaults, v1/v2 porcelain envelopes, altered seal/target/guard/pointer and
  mixed receipt identity; fault atomic file-write/rename/alloc failures;
  resource JSON/256-update/token limits. If too large, first consolidate current
  ownership without behavior change; never split via transitional formats.

### M19 — Native operation lifecycle and identity

- **Prerequisite/contract:** M18; saved-state/recovery and Python SyncOperation.
- **Primary:** operation state module + portable file identity helper/binding;
  `_incremental_sync.py`, `_porcelain_sync.py`, `_porcelain_batch.py`,
  `_state_admin.py` classification consumers.
- **Boundary:** explicit create/load/bind/attempt/ack/complete/inspect operations;
  service owns opened state handles and copied original guards; caller supplies
  runtime options only outside seals. Native atomic persistence and platform-tagged
  handle identity. No transaction around network/user code.
- **Cases:** positive fresh/new-process resume/clean ACK/local completion;
  negative copied/replaced path, altered/incomplete/contradictory markers,
  unresolved/unknown state and credential refresh into seal; fault allocation/
  fsync/rename/power-loss boundary injection; resource bounded reads/scans and
  stable handle cleanup. Windows real identity/durability test required for a
  Windows claim; no hidden fresh-operation fallback.

## Protocol, driver and administration

### M20 — Strict current v1 and native endpoint authority

- **Prerequisite/contract:** M00/M18/**M24**; SSH and executable adapter
  contracts. Schedule native cleanup before removing the endpoint's last Python
  semantic branch; numeric milestone order does not override dependencies.
- **Primary:** `endpoint.h`/`endpoint.c` semantic request/response validation,
  binding; `_incremental_ssh.py:serve`, `_incremental_sync.py:LocalEndpoint`,
  `remote_adapter.py`, `_remote_admin.py`. Consumers: S3 standalone adapter,
  `check_remote_adapter.py`, native/repository/CAS fixtures, packaging `protocol()`.
- **Boundary:** transport-neutral endpoint requests/actions/results; copied
  session identity/options, borrowed action bytes until next event. Python shell
  owns framing/process I/O and configured grants only. Mandatory typed refs,
  receipts, batch declarations/probes; permission features remain optional.
  Existing endpoint operations invoke native services, not Python domain branches.
- **Cases:** positive strict repository/SSH/CAS handshakes and batch dispatch;
  negative omitted/unknown/mixed declarations, scalar-only peer, malformed
  maintenance result, unsupported permission **before staging**; fault truncated
  framing/alloc/native failures; resource each wire envelope/payload bound.
  No old handshake or scalar emulation, new C server binary or SDK linkage.

### M21 — Shared session outcomes

- **Prerequisite/contract:** M20; framing/lifecycle outcome contract.
- **Primary:** native session-outcome module in `sync.h`, binding;
  `_sync_ssh.py`, `_incremental_ssh.py`, `remote_adapter.py` state branches.
- **Boundary:** event reducer tracks first attempted mutation, framed reply,
  clean close/EOF/exit and cancellation. Hosts perform pipes/process termination;
  state handle owns no process or repository transaction.
- **Cases:** positive clean success and clean framed rejection; negative early
  success then bad close/EOF/noise/nonzero exit, timeout before versus after write,
  partial request and reply; fault interrupted pipe/write/wait cleanup; resource
  bounded event state/deadline and child-reaping evidence. Unknown is sticky;
  absent receipt never proves rejection. No automatic retry or outcome repair.

### M22 — Native transport-neutral sync driver

- **Prerequisite/contract:** M15/M16/M19/M21; incremental planning/publication.
- **Primary:** `sync.h`/`sync.c`, binding; `_incremental_sync.py`,
  `_atomic_sync.py` driver branches and `_object_store.py` planning bridge.
- **Boundary:** create/next-action/accept-event/destroy with **both repository and
  retained per-record CAS** paths. Actions include negotiate, select, snapshot
  metadata/original ETag, validate every retained closure, inventory/probe,
  immutable stage, publish/lookup, clean close and local-integration-ready.
  CAS metadata authority plugs in at M25; no packed index/pack actions.
- **Cases:** positive push/fetch/shared-batch/pause/resume/missing-piece inventory;
  negative order/progress/identity drift and stale original guards, invalid action
  completion; fault host I/O/cancellation/outcome unknown; resource bounded
  pending actions, 256 probe batches, disk-backed closure inventories. No network
  writer, retries, newer ETag adoption or parallel policy in host wrappers.

### M23 — Public sync and post-ACK integration

- **Prerequisite/contract:** M02/M22 (coordinate CAS M25/M26); Python/CLI sync.
- **Primary:** thin `_porcelain_sync.py`, `_porcelain_batch.py`, CLI drivers and
  binding wrappers; native driver integration, not a second planner.
- **Boundary:** public wrappers convert options/results and execute native typed
  actions. Native M02 atomic definition+ALL-tracking operation handles local
  publication only after final remote ACK. Keep remote and local outcomes separate.
- **Cases:** positive installed CLI/Python single/batch fetch/push and resume;
  negative one stale tracking row or replaced definition after remote ACK leaves
  entire local batch unchanged and records recovery, not remote rollback;
  fault local allocation/commit/close after remote publication; resource large
  bounded result conversion. Sequence M25/M26 before CAS public integration if
  needed; do not build a throwaway Python-CAS semantic bridge.

### M24 — Native safe cleanup

- **Prerequisite/contract:** M19; staging/caller-state administration.
- **Primary:** `admin.h`/`admin.c`, POSIX/Win32 no-follow traversal helper,
  binding; `_state_admin.py`, `_staging_admin.py`, `_porcelain_maintenance.py`,
  `_remote_admin.py` consumers and `repo_compact` exclusion tests.
- **Boundary:** inspect/plan/guarded-cleanup handles own OS handles, classified
  entries/token and report; exact path/handle identity rechecked at mutation.
  Quiescence is operator precondition, not a lock/security boundary. **Never
  opens LMDB.** Recognize only current operation/DMLM/temp grammar.
- **Cases:** positive complete/paused/unknown acknowledged cleanup and unchanged
  LMDB compact exclusions; negative symlink/reparse/hardlink/copied path/stale
  token/unknown file/caller-owned recovery; fault partial unlink/handle/rename
  failure reports subset and requires reinspection; resource bounded entry count/
  bytes/no-follow depth and Windows wide paths. No deletion of unknown/unrelated
  resources or implicit cancellation/retry.

## Per-record CAS services (packed CAS rejected for this epic)

### M25 — Metadata v1 and bounded planning

- **Prerequisite/contract:** M04/M16–M18; shared CAS authority.
- **Primary:** `cas.h` metadata module/LMDB index helper, binding;
  `_object_store.py` parse/validate/plan. Metadata/receipt version-1 shape already
  landed atomically in M18 and **must not be redesigned here**.
- **Boundary:** parse bounded canonical metadata snapshot+original ETag; copied
  typed refs/receipt pointers, bounded root plan and native scratch validation.
  Callback I/O only; SDK stays outside library. No repository transaction across
  callbacks; hashes never replace complete typed import validation.
- **Cases:** positive empty/current heads/tags/receipt-only/all-parent roots;
  negative metadata v2/unknown fields/missing kind/damaged pointer/foreign target;
  fault scratch/parser/alloc/IO errors before mutation; resource 1-MiB metadata,
  root enumeration and 256-MiB/8-GiB map ceilings. No pack cache, DMLF/DMLK or
  immutable layout churn.

### M26 — All-published preflight, stage and original-ETag publish

- **Prerequisite/contract:** M22/M25; CAS publication.
- **Primary:** CAS publication module and driver action bridge, binding;
  `_object_store.py` plus CAS paths in `_atomic_sync.py`. Consumers M23 wrappers.
- **Boundary:** callback-driven plan validates every retained published closure
  **before any PUT**; stage only absent immutable current frames/manifests;
  atomically publish refs+receipt/TTL with original preflight ETag. Snapshot
  handle owns ETag/intent until terminal result.
- **Cases:** positive shared pieces/single/batch/delete-only and exact receipt
  retry; negative damaged existing closure cannot be repaired by stage, stale
  ETag/ID collision/wrong typed piece; fault PUT/CAS timeout/partial close maps to
  sticky uncertainty, no ETag refresh; resource disk inventory/metadata/probe
  limits. No SDK/network library, repack or automatic retry.

### M27 — Exact receipt/ref administration

- **Prerequisite/contract:** M21/M25/M26; CAS receipts/deletion/expiry.
- **Primary:** CAS administration module/binding; `_object_store.py` exact
  inspection/prune/expiry/head/tag deletion; `_push_receipts.py` wrappers.
- **Boundary:** metadata-only exact token/lease inspection and original-ETag
  mutation plan; copy complete tokens/results. Native and CAS retention remain
  different. Routine calls use no list/delete-object permissions.
- **Cases:** positive exact receipt/list/prune/inclusive expiry/head/tag delete;
  negative stale token/ETag/expected ID, ID collision and malformed timestamp;
  fault ambiguous CAS/close never retried; resource token/list/metadata capacity
  and TTL arithmetic. No tombstone, cancellation, immutable repair or GC side effect.

### M28 — Complete guarded CAS GC

- **Prerequisite/contract:** M25/M27; CAS GC retention/token/quiescence.
- **Primary:** CAS GC module/binding, bounded LMDB namespace index;
  `_object_store.py` GC; adapter list/delete callbacks stay independent.
- **Boundary:** full ordered namespace/continuation dedup and live
  head/tag/receipt closure validation, inspect token then guarded one-key sweep.
  Own plan/index/files; recheck original metadata and inventory guards before
  mutation as current contract requires. No LMDB writer/network span.
- **Cases:** positive reachable vs garbage pieces/manifests with receipt-only
  roots; negative foreign namespace, duplicate/order/cycle pagination, incomplete
  live closure, stale metadata/token or missing quiescence; fault partial/unknown
  delete requires new inspection and reports exact partial count; resource
  bounded page size/token cycles/index map/disk limits. No routine-sync GC,
  version purge, repack or physical-space promise.

## Consolidation and acceptance

### M29 — Final host/package residue

- **Prerequisite/contract:** M01–M28; Python surface/CLI/package manifests.
- **Primary:** `_incremental_sync.py` redundant client grammar,
  `native_capability()` same-wheel checks, dead modules/aliases;
  `tests/incremental_consumer.py`, `tag_cli_consumer.py`, `run_incremental_sync.py`,
  `smoke_incremental_sync.py`, `run_tag_transport.py`, `run_incremental_protocol.py`
  move to installed `dml`. Update packaging audits **now**, not historical lists.
- **Boundary:** no new service; verify all domain semantics have one native owner.
  Retain necessary restricted-server shell, SDK adapter, host callbacks and
  presentation only. Cases: positive installed C/Python/CLI/adapter surfaces;
  negative removed entrypoints/aliases cannot load or execute; fault wrapper
  conversion/cleanup preserves native errors; resource no new unbounded host
  materialization. Do not postpone earlier ownership deletion to this packet.

### M30 — Independent epic acceptance

- **Prerequisite/contract:** M29; epic exit criteria, all as-built owners.
- **Primary:** inventory/contract/example/package review, no broad feature work.
- **Boundary:** independently inspect exact final tree: v1-only current readers,
  no dual codec/compatibility shells, no Python domain residue, correct native
  ownership and diagram. Repeat installed C, Python/CLI/adapters, all workflows,
  final Quint and packaging on one frozen source identity.
- **Cases:** positive every shared service from installed C and its thin hosts;
  negative obsolete shapes and declarations, uncertainty/guard/integrity cases;
  fault representative allocation/IO/commit/partial deletion; resource every
  declared bound. Revisit TLC models if ordering/concurrency assumptions changed.
  Report disabled/missing Windows runtime and real AWS/IAM/TLS gaps explicitly;
  unresolved required Windows evidence is not silently accepted as epic complete.

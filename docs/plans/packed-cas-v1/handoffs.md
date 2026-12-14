# Packed CAS v1 successor packets

Status: **Completed implementation assignments, M00–M06**, not as-built behavior.
The [completion ledger](../packed-cas-v1.md#completion-ledger) records prerequisite
SHAs. Starting baseline was `afa0e03`; the entry/exit requirements below preserve
the historical handoff obligations. A milestone number never substitutes for an
actual reviewed SHA or passing acceptance evidence.

## Authority boundary

This document owns bounded file sets, test obligations, exclusions and successor
inputs. [Architecture](architecture.md) preserves the agreed target signatures,
wire/binary/JSON grammar, ownership, errors and limits; referenced sections were
part of each packet, not optional background. [Epic](../packed-cas-v1.md) records
dependencies. Current [as-built contracts](../../spec/README.md) are authoritative
for implemented behavior; these packets do not override them. Apply the
[validation policy](../../validation-policy.md); keep fault injection private,
C replay one API per step and application workflow evidence separate.

Names marked **new** below do not exist at baseline; references to those files
in later packets inherit that proposed prerequisite artifact. All other named
files were checked at `afa0e03`. Implementation may split private helpers within the named
family only after recording the revised packet, never by adding a Python policy
layer or a transitional format. Build/install wiring and directly named consumer
updates belong to the packet, not deferred cleanup.

## M01 — caller-transaction DMLF import

**Entry:** M00 completion SHA; read architecture sections 2–3, public
`include/dml/transfer.h`, `include/dml/object.h`, `src/transfer_file.c`,
`src/repo_internal.h`, the relevant store/reference/spill helpers in `src/repo.c`
and Python's existing txn record-file export converter.

**Primary files:** `include/dml/transfer.h`, `src/transfer_file.c`,
`src/repo_internal.h`, `src/repo.c` (private validation-helper factoring only),
`python/dml_core.c`, `meson.build`.
**Consumer/test files:** `tests/transfer_file_boundaries.c`,
`tests/incremental_transfer_boundaries.c`, `tests/transfer_faults.c`,
`tests/fault_allocators.h`, `tests/check_installed_c.py`,
**new** `tests/installed_frames.c`, **new** `tests/frames_replay.c`,
**new** `tests/run_frames_core.py`, **new** `spec/frames_rules.qnt`,
**new** `spec/frames_histories.qnt`, `tests/check_packaging.py`,
`tests/packaging_audit.py`. Contract owners: `docs/spec/transfer.md` and
`docs/spec/python.md` (not a new import section in repo.h).

**Exact boundary:** add
`dml_status dml_txn_import_frames_file(dml_txn *txn, const char *path,
dml_error *error)` and `core.txn_import_frames_file(txn,path)->None`.
DMLF bytes, poison precedence, duplicate reuse and error mapping are frozen in
architecture section 3. A private reference-validation helper is necessary if
sharing the currently static repo.c routine; do not call an invented exported
`validate_object_references`.

**Evidence:**

* Positive: zero frames/no writes; K new records resolve against N local records;
  every record kind/all commit parents/composite datums; earlier-frame edges;
  identical reuse including repeated frames; one caller writer also changes
  tracking and commits atomically; multi-page spill succeeds without N-record
  export.
* Negative: NULL/read/poisoned handle, NULL/empty path, every header truncation,
  wrong magic/version/count/reserved/type/length/ID, forward/missing dependency,
  ERROR-node wrong datum, invalid packed encoding, conflicting stored bytes,
  exact EOF/trailing bytes, total/count limits and overflow. Observe status plus
  unchanged committed repository, not only exception class.
* Fault: allocation, file open/read/close, LMDB get/put/spill/map-full/commit
  failures; writer poisoned after every entered-write failure; abort/failed
  commit rolls back earlier and spilled inserts plus accompanying tracking.
  Inject test-only conflicting bytes; never weaken immutable ID validation.
* Resource: max record and boundary+1, reduced-map failure, many-frame streaming
  with bounded heap; Valgrind on success/error/rollback. Installed external C
  binary calls this symbol using transfer.h/libdml through pkg-config; negative
  missing-artifact controls remain. Installed wheel PathLike and pre-C conversion
  errors demonstrate poisoning distinction. Core replay observes one API call
  per step, Quint decides verdicts.

**Exclude:** DMLK, miniz, adapter range, new metadata/intents/repack/GC semantics.
**Exit handoff:** signature/error/poison summary, actual frame fixtures, measured
resource/fault results, contract links and completion SHA to M02/M04.

## M02 — private codec, indexes and cache exclusion

**Entry:** M01 SHA; read architecture sections 2 and 4; `src/structured.c`
static yyjson/Ryu pattern, `vendor/README.md`, `meson.build`, `pyproject.toml`,
`src/repo.c` compact paths and current installed/package audits.

**Primary files:** `include/dml/cas.h`, **new** `src/cas_pack.c`,
**new** `src/cas_pack_internal.h`, **new** `vendor/miniz/miniz.h`,
**new** `vendor/miniz/LICENSE`, `vendor/README.md`, `src/repo.c`,
`include/dml/repo.h` (compact comment), `meson.build`, `pyproject.toml`.
**Consumer/test files:** **new** `tests/cas_pack.c`, **new**
`tests/cas_pack_faults.h`, **new** `tests/pack_vectors.py`, **new**
`tests/installed_pack.c`, `tests/repo_maintenance.c`,
`tests/check_installed_c.py`, `tests/packaging_audit.py`,
`tests/check_packaging.py`. Contract owners: `docs/spec/cas.md`
(native codec boundary, explicitly not active remote layout yet),
`docs/spec/repository.md` (compact exclusion).

**Exact boundary:** `dml_cas_pack_info`, `dml_cas_pack_entry`,
`dml_cas_pack_index`, `dml_cas_pack_build`, `dml_cas_pack_validate`,
`dml_cas_pack_index_open/next/close` exactly as architecture section 4. Existing
per-record APIs remain until M04; no DML_CAS_PACK transitional enum required.
Codec scratch/lookup internals stay private. Cache verification/write policy is
native; M04 connects its remote I/O. No Python binding is needed solely for codec
policy: independent Python **tests** encode/decode wire vectors with stdlib zlib.

**Evidence:**

* Positive: raw and level-6 compressed chunks/index; mixed codec choices;
  dependency-first cross-chunk references; singleton >=1 MiB, 16-MiB maximum
  record; sorted copied index iteration, footer/tail/whole SHA; native-to-Python
  and independent Python-to-native RFC1950 interoperability, not bitstream
  equality. Default/override cache self-verification and atomic replacement
  native helpers. Compact copies no cache and rejects direct/nested/alias cache
  destinations even when empty.
* Negative: empty/oversize build input; every truncation; wrong magic/version/
  flags/codec/reserved; index multiplication/offset overflow; duplicate/unsorted
  IDs, bad frame boundary/overlap/omission, chunk crossing, footer/hash/count
  mismatch; internal forward edge; lying raw_len, extra stream/dictionary/gzip/
  raw-DEFLATE/bad Adler/no EOF. A zip bomb stops at raw_len without allocating
  attacker-claimed output; decoded index cap checked before multiplication and
  streaming insertion. Corrupt `.idx` is a miss, never trusted data.
* Fault: bounded miniz allocator failures, file open/read/write/seek/fsync/close/
  rename, scratch insertion/map exhaustion; only owned outputs removed; original
  input/cache/repo unchanged. Preserve primary and cleanup diagnostics.
* Resource/install: reduced map, many small records without O(records) heap,
  64-MiB tail/decoded-index bound and +1, large offsets, Valgrind and strict
  GCC/Clang. Installed C verifies codec and exact MIT notice bytes; `nm -g`
  rejects mz_/miniz/tinfl_/tdefl_ exports (Mach-O underscore too), pkg-config
  rejects miniz/zlib requirements/defines/paths. Wheel carries miniz MIT notice,
  still zero Requires-Dist and no development artifacts.

**Exclude:** active packed metadata/sync, Python codec, SDK changes, CMake as a
consumer dependency. Pin upstream single-file header amalgamation generation to
3.0.2/commit and license hash in architecture; record the three-declaration
extern-removal patch and patched generated-file digest. Use MINIZ_NO_MALLOC with
explicit per-stream bounded zalloc/zfree, never convenience heap helpers.
**Exit handoff:** exact codec/fixture digests, vendor provenance, symbol/install/
Valgrind results and SHA to M04.

## M03 — additive `get_range` transport

**Entry:** M00 SHA; may run independently of M01/M02, but serialize shared files.
Read architecture section 7 and existing native endpoint validation/wire tests.

**Primary files:** `src/endpoint.c`, `python/daggerml/remote_adapter.py`,
`adapters/dml-remote-s3/dml_remote_s3.py`.
**Consumer/test files:** `tests/s3_loopback_support.py`,
`tests/remote_adapter_fixture.py`, `tests/check_remote_adapter.py`,
`tests/test_check_remote_adapter.py`, `tests/test_remote_adapter_fixture.py`,
`tests/test_remote_adapter_conformance.py`, `tests/installed_endpoint.c`,
`tests/test_endpoint_binding.py`, `tests/smoke_adapter_conformance_s3.py`,
`tests/check_packaging.py`. If fixture launch/registration changes,
`meson.build` is the only additional wiring file. Contract owner:
`docs/spec/remote-adapters.md`. `python/core_endpoint.c` signatures need no
change: they already forward native request/reply/capability validation.

**Exact boundary:** existing `get` plus optional inclusive `range:[start,end]`
with feature `get_range`; host
`SubprocessBlobStore.get(key,stream,limit,*,range=None)` and S3
`S3Store.get(key,output,metadata=False,byte_range=None)`. Full and ranged result
shapes, bounds, SHA meaning and HTTP status/ContentRange are architecture section
7. `get_range` is additive/optional now, mandatory for packed driver in M04.

**Evidence:**

* Positive: byte0, final-byte and complete-span range, 206 exact ContentRange and
  slice digest/length; full GET unchanged; signed SDK Range request through real
  SigV4 loopback, streamed/disk-spooled large response, concurrent independent
  sessions; generic executable black-box conformance and installed endpoint C.
* Negative: bool/negative/overflow/reversed/empty/three-element range, unknown
  fields or absent feature, range on metadata, HTTP200 ignoring Range, 206 on full
  GET, wrong start/end/total, missing/malformed ContentRange, wrong slice SHA,
  truncation, extra body, zero bytes and oversized response.
* Fault: SDK body read/close/spool errors, timeout/EOF/failed close; never emit a
  success header before complete validation, preserve existing mutation-outcome
  reducer; resource tests bound spool/64-KiB transfer buffers and frame sizes.
* Regression: repository-mode fixtures unchanged; SDK zero configured endpoint
  overrides outside test wrapper, no production hooks; standalone adapter-only
  installation still imports neither daggerml nor libdml.

**Exclude until M04:** pack-only deletion, mandatory get_range, removal of
`_object_store.put` readback, metadata/intent format switch. Do not accidentally
break live per-record callers as part of an “additive” transport milestone.
**Exit handoff:** range vectors/real SDK transcript and prerequisite SHA to M04.

## M04 — one atomic packed cutover

**Entry:** M01/M02/M03 completion SHAs. Read architecture sections 1–8 and 9's
CLI cache/deep requirements; keep M05 repack implementation out. This packet is
one identity/consumer switch, not permission for transitional readers.

**Primary files:** `include/dml/cas.h`, `src/cas_metadata.c`, `src/cas_publish.c`,
`src/cas_admin.c`, `src/cas_gc.c`, `src/cas_internal.h`,
**new** `src/cas_frames.c` (private bounded catalog-backed reachable traversal,
DMLF extraction and independent deep scratch-import validation; no public API),
`include/dml/sync.h`, `src/sync.c`, **new** `src/sync_packed.c` and
**new** `src/sync_packed_internal.h` (private packed action machine, dispatched
by the existing public sync wrapper; repository actions remain separate),
`src/operation.c`, `src/admin.c`, **new** `src/admin_internal.h`
(private no-inflate closed packed data-directory validation shared by admin and
native CAS planning), `src/operation_state.c`,
`src/fs_identity.c` (private faultable streaming-read boundary only),
`src/endpoint.c`, `python/core_cas.c`, `python/core_sync.c`,
`python/core_endpoint.c` (conversion only if needed), `python/core_internal.h`,
`python/dml_core.c` (private repository acquire/release/enter/leave,
service-borrow close guard, repository-owner busy guard and registration).
**Host consumer files:** `python/daggerml/_object_store.py`,
`_sync_driver.py`, `_operation.py`, `_atomic_sync.py`, `_incremental_sync.py`,
`_porcelain_sync.py`, `_porcelain_batch.py`, `_porcelain_remotes.py`,
`_push_receipts.py`, `_state_admin.py`, `remote_adapter.py`, `cli.py`
(all names relative to `python/daggerml/`); S3
`adapters/dml-remote-s3/dml_remote_s3.py`.
**Wiring/contract owners:** `meson.build`, `docs/spec/cas.md`,
`docs/spec/sync.md`, `docs/spec/operation.md`, `docs/spec/admin.md`,
`docs/spec/endpoint.md`, `docs/spec/incremental-sync.md`,
`docs/spec/remote-adapters.md`, `docs/spec/structured.md`, `docs/spec/python.md`,
`docs/spec/cli.md`; update the LMDB diagram only if
its depicted implemented boundary/storage claims change (no new repo schema).

**Exact boundary:** section 5 replaces CAS metadata and accepts exactly both
unified-intent payload modes, rejecting mixed forms. The orchestrator-approved
M04 clarification in architecture section 6 adds public
`dml_cas_source_validate(txn,roots,count,scratch_parent,error)` and thin
`core.cas_source_validate(txn,roots,scratch_parent=None)` for prepare's one
caller-owned READ snapshot, without DMLL capture or mutation; include it in
installed-C, binding, lifetime/argument and packaging inventories. Section 6 supplies exact
replacement fetch/available/put callbacks, publication options/signatures,
kept versus removed snapshot/admin APIs, bounded native
`dml_cas_snapshot_pack_count/pack` and `dml_cas_publication_pack_count/pack`
enumeration (no host metadata/plan.json reconstruction),
and exact driver field/action/event extensions. The approved runtime
`size_t import_map_size` driver option copies an explicit packed scratch-import
capacity (zero = existing 64 MiB default, nonzero >=1 MiB), forwarded from Python/
CLI `map_size` without persistence or auto-growth. Fetch callbacks project exact
Python `False` to native typed absence; native code alone classifies catalogued
absence as integrity, preserving arbitrary Python exceptions. Executable head/tag
prepare uses one capabilities-only child with zero metadata/payload HTTP calls,
no pack-cache writes or guard reservation; resume uses another negotiated child.
Packed-push operation load/read-only lookup never probes captured source, even
when replaced/symlinked/unreadable; state identity/seal/binding remain strict.
Source identity is enforced after receipt absence, before planning/staging/
publication; only genuine absence plus a complete verified plan permits fallback.
Named post-ACK tracking rechecks exact local identity after ACK persistence and
before LOCAL_READY. Repository push/all fetch rules stay unchanged.
Section 8 changes GC open with
`bool deep` and adds the exact
`dml_cas_available_fn available` callback to GC inspect/collect for HEAD checks,
with inspection/token/depth semantics. Update core_cas binding arities and
_object_store callback bridges in the same cutover. No separate Python pack
session or new service outcome enum.

**Required existing tests/fixtures to switch:** `tests/cas_metadata.c`,
`tests/cas_faults.h`, `tests/cas_admin_cases.h`, `tests/cas_gc_cases.h`,
`tests/cas_gc_replay.c`, `tests/sync_driver_replay.c`,
`tests/installed_cas.c`, `tests/installed_sync_driver.c`,
`tests/installed_operation.c`, `tests/installed_admin.c`,
`tests/installed_endpoint.c`, **new** `tests/packed_admin_cases.h`
(shared public-only packed caller-state grammar checks),
`tests/operation.c`, `tests/operation_state.c`,
`tests/operation_fixtures.py`, `tests/admin.c`, `tests/admin_bounds.c`,
`tests/admin_faults.h`, `tests/test_{cas,cas_gc,sync_driver,operation,admin,endpoint}_binding.py`,
`tests/remote_adapter_fixture.py`, `tests/remote_adapter_native_fixture.py`,
`tests/s3_loopback_support.py`, `tests/incremental_s3_bridge.py`,
`tests/check_remote_adapter.py`, `tests/check_installed_c.py`,
`tests/check_packaging.py`, `tests/packaging_audit.py`.
**Existing workflows/cache option consumers to switch:**
`tests/run_{incremental_s3,remote_adapter,adapter_tags,atomic_sync,cas_tags,
cas_gc_core,cas_gc_workflow,cas_receipt_expiry,remote_head_delete_cas,
remote_tag_delete_cas,force_receipt_expiry,incremental_protocol}.py`,
`tests/smoke_{cli_loopback,incremental_sync,remote_maintenance,porcelain_backends}.py`,
`tests/incremental_consumer.py`, **new** `tests/packed_incremental_smoke.py`
(independent installed SDK pack decoding/request accounting, not a planner),
`tests/test_porcelain_remotes.py`, `tests/test_remote_maintenance_transport.py`,
`tests/public_sync_driver_smoke.py`; corresponding current Quint rules
`spec/{sync_driver_core,cas_gc_core,cas_gc_workflow,cas_tags,
remote_head_delete_cas,remote_tag_delete_cas,force_receipt_expiry_workflow,
atomic_sync_workflow,remote_adapter}_rules.qnt`. Add **new**
`tests/packed_sync_cases.h`, **new** `tests/packed_sync_replay.c`,
**new** `tests/run_packed_sync_core.py` and **new**
`spec/packed_sync_core_rules.qnt` for packed-specific one-public-C-call
observations rather than overloading repository replay.

**Evidence:**

* Positive: native C single/batch push, delete-only/no delta, same-tip, all-parent
  FF and lease-guarded force, create-only tag, shared closures; fetch K missing
  records without N local re-export; one guarded definition+ALL-tracking writer,
  atomic rollback. Native action sequence copied to Python/installed C with no
  active transaction during I/O. Newly uploaded pack created=true needs no GET or
  HEAD; created=false exactly one size/SHA HEAD; cold indexes use ranges, hot
  indexes zero network index requests; no old-object HEAD preflight scan.
* Retry: budget pause/resume counts packs actually transferred, saved plan reuse,
  unknown committed and uncommitted, payload-free exact lookup after object GC,
  collision reject, altered seal/directory/plan/source reject. Explicit absent-
  receipt resume after metadata-only admin bump uses new attempt ETag but old
  semantic guards; changed head guard rejects; no same-attempt second CAS.
  Publication refs+receipt+TTL are atomic and local ACK conflict remains ACK.
* Negative: old metadata/profile/piece/manifest intent on packed driver, mixed
  null digests/pointers, packed intent on repository endpoint, invalid typed
  guards/duplicates/batch size, missing/wrong pack or index, dangling selected
  root/deep closure, corrupt cache replacement, metadata capacity failure before
  any CAS, stale ETag preserving competing refs/receipts/packs. Receipt projection
  null stream, exact tokens, inclusive age vs strict TTL, no object retention.
* Admin/GC: closed plan.json/packs/downloads grammar, no-follow ancestors/reparse/
  symlink/hardlink, unknown files never read/deleted, interrupted installs block
  cleanup, copied identities/stale token/partial deletion. GC foreign/incomplete/
  unordered/cyclic listings, missing root/pack, default-vs-deep distinction and
  token mismatch, ETag/body drift before every delete, metadata/old-family delete
  rejection in all layers, only catalog-unreferenced packs removed. TTL CAS then
  reinspection, partial/ambiguous delete and failed close require reinspection.
* Fault/resource: allocation, reduced membership/import map, disk I/O/cache
  fsync/rename, callback throw/cancel, attempt-marker/ACK persistence failure,
  malformed/late event and sequence, network timeout/unclean close, 1-MiB
  metadata/plan cap and +1, index/graph/list budgets. Valgrind native paths;
  installed C/installed wheel/SDK loopback, full Quint and packaging gates.
  Binding lifetime tests reject explicit repo_close while a native service
  borrows it and reject active-transaction/cross-thread/reentrant native entry;
  a callback's txn_begin/repository reuse rejects on the busy repository owner,
  while LOCAL_READY integration between calls succeeds. Release/leave balance
  owner references/busy flags on every exit. Installed C enumerates
  snapshots/stages native planned packs without JSON reconstruction;
  saved source-backed CLI prepare captures repository identity, and receipt lookup
  still succeeds after that source disappears. Absent receipt with no source or
  complete verified plan rejects before new payload work.

Remove old CAS production codec/retained-closure preflight/manifest bridge and
all manifest_cache aliases in this commit. Independent tests may keep obsolete
bytes only as rejection vectors, not an old working implementation. M04 updates
runtime-facing docs/options now; M06 must not hide a stale README/walkthrough
example that becomes actively misleading (remove or mark it pending final
walkthrough expansion).

**Exclude:** repack public API/CLI execution (M05), real cloud authorization,
repository-mode transfer redesign. **Exit handoff:** removed-symbol/consumer
inventory, exact installed API/protocol surface, model/replay counterexample
mapping, all gate results and SHA to M05.

## M05 — online native repack

**Entry:** M04 SHA; read architecture sections 2, 4, 6 and 9; current packed
metadata/GC consumers. **Primary files:** **new** `src/cas_repack.c`,
`include/dml/cas.h`, `src/cas_internal.h`, `src/cas_pack_internal.h`,
`python/core_cas.c`, `python/daggerml/_object_store.py`,
`python/daggerml/_porcelain_remotes.py`, `python/daggerml/cli.py`, `meson.build`.
**Tests/consumers:** **new** `tests/cas_repack.c`, **new**
`tests/cas_repack_faults.h`, **new** `tests/run_packed_repack.py`, **new**
`spec/packed_repack_workflow_rules.qnt`, `tests/installed_cas.c`,
`tests/check_installed_c.py`, `tests/packaging_audit.py`,
`tests/check_packaging.py`, `tests/s3_loopback_support.py`,
`tests/test_cas_binding.py`, `tests/test_porcelain_remotes.py`,
`tests/smoke_cli_loopback.py`. Owners: `docs/spec/cas.md`,
`docs/spec/remote-adapters.md`,
`docs/spec/incremental-sync.md`, `docs/spec/python.md`, `docs/spec/cli.md`.

**Exact boundary:** `dml_cas_repack` and open/apply/finish/inspect/close plus
info struct exactly in section 9; `core.cas_repack_open/apply/finish/info/close`,
`origin.repack(*,pack_cache=None,timeout=120.0,runtime_options=None)` and
`dml repack --remote NAME`. No delete callback or quiescent argument.

**Evidence:** all-head/tag/all-parent exact reachability, no receipt retention,
small-pack coalescing, fully dead removal from catalog, >=8-MiB all-live pack
and live large singleton kept byte-for-byte, deterministic duplicate typed-ID
handling, old reader fetch completes across repack CAS, simultaneous writer
wins and repack loses without lost updates, no-op zero CAS. Prove wire transcript
has zero DeleteObject calls and only one metadata CAS. Inject upload/CAS/close/
allocator/scratch/disk errors; new orphan packs remain harmless, old packs remain
physical; unknown finish is sticky. Reduced-map and many-pack bounded heap,
Valgrind, installed C/CLI/porcelain/SDK and full gates. Exclude GC changes and
any stop-the-world repack. Exit with exact counts/reader interleaving evidence,
installed API surface and SHA to M06.

## M06 — final independent acceptance

**Entry:** M01–M05 actual SHAs, architecture plus each short result report.
No new semantics without returning to the owning packet/model.

**Files:** `README.md`, `docs/design-decisions.md`, `docs/spec/README.md`,
`docs/spec/{transfer,cas,sync,operation,admin,endpoint,repository,
remote-adapters,incremental-sync,structured,python,cli}.md`,
`docs/lmdb-entity-diagram.html`,
`walkthrough/{06-remotes-and-options,07-sync-and-tracking,
08-sync-recovery-and-errors,09-batches-and-force,10-maintenance-and-state}.md`,
`walkthrough/README.md`, `tests/README.md`, `tests/check_packaging.py`,
`tests/packaging_audit.py`, `tests/check_installed_c.py`, `meson.build`,
`spec/s3_packed_remote_design.qnt`, this epic/architecture/handoffs and
`docs/s3-packed-remote-design.md`. Test fixes belong only to demonstrated gaps;
production bugs return to M01–M05 owners rather than entering an unbounded M06.

Reconcile owning as-built contracts first, remove duplicated/stale plan authority
and legacy option examples, show metadata/cache/scratch/S3 boundaries without
inventing repository LMDB rows, update concept ownership only for implemented
concepts, exercise offline HTML navigation and walkthroughs. Explain routine vs
GC permissions, nonquiescent repack vs quiescent GC, default vs deep audit,
receipt nonretention and unknown recovery/TTL limitations.

Run independent strict GCC and Clang builds, complete `scripts/check.sh --quint`,
`python -B tests/check_packaging.py`, installed C/process handoff, codec/public
C Valgrind, all focused fault/resource/workflow suites and pinned TLC safety plus
six genuine negatives on one frozen revision. Verify zero production SQLite,
zero external miniz exports/dependency, exact MIT notice, no old metadata/intent
reader/option alias and no Python semantic codec/graph/planner. Report platforms,
real AWS/IAM/TLS and hostile filesystem concurrency untested explicitly. Final
review checks links, symbols, CLI and wire against actual installed behavior;
clean `git diff --check`, no `_apalache-out`, clean committed tree and consolidated
SHA/gates/limitations constitute completion, not agreement without reexecution.

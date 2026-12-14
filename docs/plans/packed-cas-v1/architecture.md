# Packed CAS v1: completed target architecture

Status: **Historical design for the completed M00–M06 delivery**. Frozen by M00
against `afa0e03`, with approved M04 clarifications recorded below. Prospective
wording and MUST requirements describe the implementation assignments at that
baseline; they are not a second as-built authority. See the
[completion ledger](../packed-cas-v1.md#completion-ledger) and final acceptance
report for revision-specific evidence.

## Authority boundary

This document preserves the agreed native boundaries, API deltas, resource limits,
DMLF/DMLK, metadata, saved intent, wire and CLI design. The
[epic](../packed-cas-v1.md) and [handoffs](handoffs.md) preserve scope and file/test
assignments. [As-built contracts](../../spec/README.md) own current behavior:
[transfer](../../spec/transfer.md), [CAS](../../spec/cas.md),
[sync](../../spec/sync.md), [operation](../../spec/operation.md),
[adapters](../../spec/remote-adapters.md) and [CLI](../../spec/cli.md).
The [original proposal](../../s3-packed-remote-design.md) is a historical navigation
entry only.

## 1. Baseline and native ownership

The inspected baseline already has `include/dml/{cas,sync,transfer,operation,
endpoint,admin,repo}.h`, `src/cas_{metadata,publish,admin,gc}.c`, `src/sync.c`,
`src/endpoint.c`, `src/operation.c`, `src/admin.c`, `src/transfer_file.c`, and
`python/core_{cas,sync,endpoint}.c`. It is **not** the old Python-owned CAS engine:
`python/daggerml/_object_store.py` supplies callbacks to native services;
`_sync_driver.py` interprets native actions. `tests/packaging_audit.py` already
rejects production `sqlite3` and same-wheel native capability fallbacks.

At the M00 baseline, CAS metadata used `dml-cas-typed-refs-v1`, digest-named `manifests/` and
`pieces/`, complete retained-closure preflight and closure-retaining CAS receipts.
`dml_cas_pointer`, `DML_CAS_MANIFEST`, `DML_CAS_PIECE` and manifest-based publication
callbacks were real baseline APIs, not packed APIs. M04 removed their
CAS production use and obsolete public forms atomically; repository-mode DMLL,
DMLM, DMLP and their manifest/piece services remain unchanged.

| Owner | Target responsibility |
| --- | --- |
| `src/transfer_file.c` | DMLF validation/import into a caller writer; native reference validity and spilling |
| proposed `src/cas_pack.c` | DMLK codec, static miniz, self-verifying `.idx`, bounded record lookup/extraction |
| `src/cas_metadata.c` | Strict packed metadata and descriptor validation; copied snapshots |
| `src/cas_publish.c`, `src/sync.c` | Index/delta planning, local ancestry, immutable staging, one-shot publication, fetch graph and DMLF construction |
| `src/operation.c`, `src/admin.c` | Unified intents, lifecycle and closed packed caller-state grammar |
| `src/cas_admin.c`, `src/cas_gc.c`, proposed `src/cas_repack.c` | Receipt/ref policy, bounded namespace inventory, explicit GC and online repack |
| Python core bindings and porcelain | Conversion, repository-handle lifetime, exceptions, host process/stream I/O, CLI/result presentation |
| standalone `dml_remote_s3.py` | SDK calls, spooling/framing/checksums and transport-only range/key safety; no pack/metadata/receipt policy |

No Python `_pack.py`, SQLite index, Python graph planner or installed fault state.
One `libdml.a`, existing public header topology and existing low-level/service
error separation remain. All disk membership, ordering, graph and pagination
indexes use new private ephemeral LMDB scratch, never the user's environment.

## 2. Shared ownership, limits and error rules

All service outputs start NULL/empty/zero and remain unchanged on failure unless
an explicit partial-observation API says otherwise. Inputs, handle, output and
error storage MUST be disjoint. `dml_bytes` borrows only the call; returned
`dml_buffer` owns bytes freed with `dml_buffer_free`. Handles copy options,
intent, original metadata/ETag and path strings. A borrowed repository handle
must outlive its driver; it must not have an active caller transaction during a
driver call. Service callbacks cannot reenter/destroy an active handle. Action
payloads borrow until the next accepted event, advance or destroy; copy for async
I/O. Invalid events change neither pending action nor sequence.

No repository **or scratch** transaction spans a callback/network action. Native
local traversal may hold one READ snapshot only while doing local file work.
Fetch opens its receiving writer only after adapter clean close. Destroy/close
remove owned scratch only, never caller saved state, caches or remote objects.
No map growth, RAM fallback, hidden retries or guard refresh.

| Bound | Frozen value |
| --- | --- |
| ephemeral scratch map | 8 GiB on 64-bit POSIX; 256 MiB on Windows/32-bit; fixed, no growth/fallback |
| scratch entries / namespace rows / graph edges / continuation tokens | 16,777,216 each; checked before insertion |
| packed record / frame | 16 MiB packed bytes / packed length + 24 bytes |
| DMLF / operation aggregate artifacts / GC listed bytes | 1 TiB each, checked arithmetic |
| remote pack / metadata | 2 GiB / 1 MiB |
| index tail and decoded index | 64 MiB each (including tail header/footer for tail bound) |
| live operation intent / lifecycle marker | existing 256 KiB / 4096 bytes |
| saved packed plan | 1 MiB |
| ref updates / probe batch / list page | 256 / at most 256 / at most 128 |
| list key / continuation / page JSON | existing 1024 / 2048 / 1 MiB bytes |
| ETag | existing quoted printable ASCII, 2..256 bytes |
| offline administration | existing 100,000 entries, 64 MiB metadata/path allocation, 256 path components |
| heap payload working set | one record-sized frame, one chunk/compressor state; index decode streamed into scratch in 64 KiB blocks, never record-count-sized arrays |

Index-entry multiplication and every offset/size addition MUST be checked before
allocation or seeking; use 64-bit file offsets with portable POSIX/Win32 I/O.
Scratch map reservation, OS page cache, LMDB spill-ID metadata and temporary disk
are distinct from heap bounds: this is not a constant-RSS or small-disk promise.
`import_map_size` remains an explicit, separate repository/scratch-import map
capacity (at least 1 MiB), not permission to enlarge the fixed membership index.

Low-level DMLF returns `dml_status`; services return `dml_service_code` plus
`dml_service_error.cause`, retaining native/cleanup diagnostics. Operand/alias
errors precede I/O; unsupported profile precedes mutation; exact receipt match or
collision precedes ref/pack validation; all ref guards precede new payload writes.
Malformed framing is `PROTOCOL_ERROR`, invalid caller bounds `INVALID_BOUNDS`,
unsupported codec/version/profile `UNSUPPORTED_PROFILE`, damaged stored or
hash-bound bytes `INTEGRITY_ERROR`, missing receipt `NOT_FOUND`, stale ETag
`CONFLICT`, allocation/fixed scratch exhaustion `RESOURCE_ERROR` (core cause
`OUT_OF_MEMORY`/`MAP_FULL`). A stale semantic ref guard or operation-ID collision
uses `CORE_ERROR` with `INVALID_STATE` cause, preserving current public mapping.
First failure wins; cleanup evidence never replaces it.

Remote outcome is independent: existing `DML_SYNC_NOT_ATTEMPTED`, `REJECTED`,
`ACKNOWLEDGED`, `UNKNOWN` and session reducer remain. Persist publication attempt
and unknown evidence immediately before possible metadata write. A framed true
or false reply is provisional until close ACK, EOF, zero exit and reaping/FINISH.
Any failed close after attempted mutation yields unknown. Remote ACK followed by
local tracking conflict remains ACK plus local failure, never remote rollback.

## 3. DMLF v1 and M01 API

Proposed addition to **`include/dml/transfer.h`**, implemented in
`src/transfer_file.c` (not `repo.h`/`repo.c`):

```c
dml_status dml_txn_import_frames_file(dml_txn *txn, const char *path,
                                      dml_error *error);
```

Python `core.txn_import_frames_file(txn, path) -> None` is added in
`python/dml_core.c`, using the existing filesystem converter (`str`, `bytes`,
`os.PathLike`, no NUL). Pre-C Python type/conversion errors do not poison.

DMLF has exactly a 16-byte header: `DMLF` (4 bytes), LE uint32 version `1`, LE
uint64 count `0..16,777,216`; then exactly count canonical record frames:

| Frame offset | Width | Meaning |
| --- | --- | --- |
| 0 | 2 | LE type `2` datum, `3` node, `4` DAG, `5` tree, `6` commit |
| 2 | 2 | zero reserved |
| 4 | 4 | LE packed length `20..16,777,216`; 20 is current internal `DML_HEADER_SIZE`, not a new public macro |
| 8 | 16 | raw expected object ID |
| 24 | length | complete native packed record |

Count zero with exact EOF is valid; no roots, padding, checksums or trailing bytes.
The complete file is at most `1 << 40` bytes. The existing
`dml_txn_export_record_file` emits a frame, **not** a DMLF header/file.

`txn` MUST be a live caller-owned WRITE transaction. NULL, READ or already
poisoned returns `DML_INVALID_STATE`; no other transaction is touched. Once a
usable writer is established, **every** failure (including NULL/empty path,
open/read/close/allocation/EOF failure) poisons that writer; caller aborts it.
The function never opens/commits/ends a transaction and never sets refs/receipts.
One reusable at-most-16-MiB record buffer is freed on all exits. Each frame is
fully decoded, native ID recomputed and header type matched. Every direct typed
dependency, every commit parent and ERROR-node-to-ERROR-datum constraint resolves
against already-existing txn records or earlier frames. Forward edges reject.
Existing exact bytes are reused; duplicates are valid only when byte-identical.
Each stored/reused record invokes existing `dml_txn_spill_transfer`; spill failure
poisons and abort rolls back spilled pages too. No whole-repository re-export.

Use existing checked `dml_dependencies_open/next/close` (in `dml/object.h`)
and storage helpers; the baseline
`validate_object_references` is **static in `src/repo.c`**, not callable from
`transfer_file.c`. M01 may expose a private checked helper via
`src/repo_internal.h` or share existing validation without a new public API.
Bad magic/version/reserved is `INVALID_HEADER`; truncation/count/length/total/EOF
is `INVALID_BOUNDS`; wrong type/ERROR target is `INVALID_KIND`; wrong ID or
conflicting bytes `INTEGRITY_ERROR`; missing dependency `NOT_FOUND`; I/O
`STORAGE_ERROR`; allocation `OUT_OF_MEMORY`; capacity `MAP_FULL`. Preserve more
specific existing native decode errors for malformed packed records.

## 4. DMLK v1, codec and verified cache

All fields are unsigned LE; the remote key is `packs/<sha256-of-entire-file>`.
No empty pack. File layout: 12-byte file header, sequential chunks, index header
and payload, 32-byte footer. No alignment padding or unindexed frame bytes.

| Structure | Exact fields in order |
| --- | --- |
| file header (12) | ASCII `DMLK`, uint32 version `1`, uint32 flags `0` |
| chunk header (12) | uint32 `stored_len`, uint32 `raw_len`, uint32 `codec` |
| index header (12) | uint32 `codec`, uint32 `stored_len`, uint32 `entry_count` |
| index entry (36 decoded bytes) | uint16 type, uint16 reserved `0`, 16-byte ID, uint64 chunk-header offset, uint32 frame offset in decoded chunk, uint32 full frame length |
| footer (32) | ASCII `DMLK`, uint32 version `1`, uint64 `index_offset`, uint64 `index_bytes`, uint32 `record_count`, uint32 `chunk_count` |

`index_bytes == size - index_offset` **includes** index header, stored payload
and footer; `index_sha256` hashes that exact tail including footer. Whole file
size is `>56` and `<=2 GiB`; `index_offset >=12` and leaves at least a 12-byte
index header plus 32-byte footer. At least one real chunk/frame makes the actual
minimum stricter. `1 <= records <=16,777,216`; `1 <= chunks <=records`.
`stored_len` is positive and exactly consumes its bounded section. `codec=0`
means raw with stored length equal decoded length; `codec=1` means exactly one
RFC 1950 zlib stream, not raw DEFLATE, gzip, concatenated streams or dictionaries.
Unknown codec/version rejects. Decode verifies exact output length, stream EOF,
complete input consumption and Adler-32; even valid output followed by garbage
rejects. Codec 1 stored length MUST be strictly smaller than decoded length,
including for the index. Enforce bounds while decoding, not after an unbounded
allocation.

Chunks contain complete concatenated 24-byte-header record frames. Multi-frame
raw chunks are at most 256 KiB. A singleton may be up to `16 MiB+24`; each frame
has at least 20 packed bytes. Dependency-first order holds across chunks for
edges whose endpoints are both in the pack; no duplicate typed IDs. External
edges are valid and do not by themselves certify complete closure. The index is
strictly sorted by numeric `(type, raw ID)`, has exactly `records` entries and
exactly `36*records` decoded bytes (at most 64 MiB). Every entry identifies an
exact complete frame boundary, typed ID and length; no overlap, duplicate,
omission, header/index/footer alias or crossing chunk is accepted. Full pack
validation cross-checks index and all frames, not hashes alone. A verified tail
alone proves index syntax/identity, **not** that a remote body exists or is sound.

Sizing: target decoded chunk 256 KiB; packed record `>=1 MiB` gets a singleton
chunk **and singleton pack**; small-record pack decoded frame total at most
16 MiB. Large singletons are stored raw. For all other chunks and index payload,
attempt compression at level 6 and use codec 1 only if strictly shorter;
otherwise raw. The index codec may differ from chunk codecs. Compression bytes
need not equal CPython zlib output: interoperable decoded data, not compressor
bitstream equality, is the contract. Stop at bounds before creating another pack;
large-record no-copy repack policy is in section 9.

### Pinned private miniz

M02 vendors the **single-file header-only amalgamation** as proposed
`vendor/miniz/miniz.h`, generated once from richgel999/miniz release `3.0.2`,
Git commit `293d4db1b7d0ffee9756d035b9ac6f7431ef8492`, using upstream
`BUILD_HEADER_ONLY=ON`. This is one implementation file included by exactly one
private TU (`src/cas_pack.c`), not a system/shared miniz library. Record generated
file SHA-256 and reproducible generation instructions in `vendor/README.md`.
Copy upstream MIT `LICENSE` unchanged (SHA-256
`0115478d567121238cf6cc1c0c361926cf07a49d9e4c9e66da97fac6a01646b3`).

Before amalgamation, apply one narrow recorded integration patch to upstream
`miniz_common.h`: remove the leading `extern ` from exactly the three
`MINIZ_EXPORT` declarations `miniz_def_alloc_func`, `miniz_def_free_func` and
`miniz_def_realloc_func`. Without this patch `MINIZ_EXPORT static` produces the
invalid storage class `extern static`. Record patch and generated-file SHA-256
in the vendor manifest; do not silently alter other vendor code.

Define `MINIZ_EXPORT` as `static`, `MINIZ_NO_ARCHIVE_APIS`,
`MINIZ_NO_ARCHIVE_WRITING_APIS`, `MINIZ_NO_STDIO`, `MINIZ_NO_TIME`,
`MINIZ_NO_ZLIB_COMPATIBLE_NAMES` and `MINIZ_NO_MALLOC` before inclusion; keep
deflate/inflate and Adler verification enabled. Set explicit bounded/faultable
per-stream zalloc/zfree callbacks; do not use convenience heap helpers or compile
vendor sources separately. Private static declarations must cover all enabled
vendor definitions, following yyjson/Ryu integration. Do not use visibility
hiding as a substitute for static linkage.
`nm -g libdml.a` MUST contain zero miniz/mz_/tinfl_/tdefl_ exports (account for
Mach-O leading `_`); installed `dml.pc` adds no miniz/zlib dependency, include
path or compiler define. Install only notice
`share/licenses/dml/miniz/LICENSE` for C consumers; wheel PEP 639 notices include
`vendor/miniz/LICENSE`, no new `Requires-Dist`. GCC/Clang strict-build and
installed audits check actual objects/notice bytes. Vendor provenance is
proposed here; M00 installs no code.

### Proposed public codec additions (`include/dml/cas.h`, M02)

```c
typedef struct {
  uint8_t sha256[32], index_sha256[32];
  uint64_t size, index_offset;
  uint32_t records, chunks;
} dml_cas_pack_info;
typedef struct {
  dml_record_type type;
  dml_object_id id;
  uint64_t chunk_offset;
  uint32_t offset_in_chunk, frame_len;
} dml_cas_pack_entry;
typedef struct dml_cas_pack_index dml_cas_pack_index;

dml_service_code dml_cas_pack_build(const char *frames_path, const char *path,
    const char *scratch_parent, dml_cas_pack_info *out, dml_service_error *error);
dml_service_code dml_cas_pack_validate(const char *path,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_service_error *error);
dml_service_code dml_cas_pack_index_open(const char *tail_path,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_cas_pack_index **out, dml_service_error *error);
dml_service_code dml_cas_pack_index_next(dml_cas_pack_index *index,
    uint64_t *position, dml_cas_pack_entry *out, bool *found,
    dml_service_error *error);
void dml_cas_pack_index_close(dml_cas_pack_index *index);
```

`build` takes one dependency-ordered DMLF file fitting **one** sizing-policy pack;
empty/oversize/mixed-large input rejects, rather than silently splitting. It
creates a fresh path exclusively and removes only owned output on failure;
source unchanged. Flush/fsync output before success (POSIX parent durability
where supported). `expected` is required; `chunks=0` means unknown only for
index-open from a metadata descriptor (footer then supplies/validates it).
`validate` requires nonzero chunks and whole SHA/body/index/dependency checks.
Index-open copies descriptor, verifies tail length/digest/footer and builds
bounded scratch; next returns copied entries in sorted order, advances position
only on a row and sets found=false at EOF without modifying row. Close is NULL
safe. No borrowed mmap pages survive an API call. Codec APIs do not mutate a
repository or poison a caller transaction.

Default cache `<repo>/.dml-pack-cache/<pack-sha256>.idx` stores exact index tail,
not decoded records or a database. Every hit verifies size, descriptor-bound
SHA, footer and index syntax; a missing/corrupt cache is a miss, never authority.
Fetch exact tail range on a miss, verify natively, then exclusive temporary file,
fsync and atomic replacement. Cache-write failure is reported, not publication
permission. Native code owns this logic; Python only supplies bytes. Read-only
`tip`, `lookup`, receipt inspection and remote-ref listing never write cache.
Cache override `pack_cache=PATH`/`--pack-cache PATH` is runtime-only. M02 updates
`src/repo.c` compact destination checks to reject `.dml-pack-cache` path components
and resolved aliases as it already rejects `.dml-incremental-sync-v1`; compact
copies only LMDB and never copies/removes the cache. No new LMDB schema/key family.

## 5. Packed metadata and unified operations (M04)

Only `metadata.json` and `packs/[0-9a-f]{64}` are recognized remote keys.
Old `pieces/`, `manifests/` and any other key are foreign and block GC; this does
not introduce an old-layout reader. Absent metadata plus absent ETag means the
empty packed state; malformed existing metadata never means empty.

Exact canonical compact sorted-key ASCII JSON (native structured codec), no
unknown/duplicate fields, no bool-as-integer, at most 1 MiB:

```json
{"heads":{},"packs":{},"profile":"dml-cas-packed-v1","receipts":{},"tags":{},"version":1}
```

The sole optional field is `receipt_ttl_seconds`: omitted or null disables TTL;
otherwise positive uint64. All maps remain present even when empty. Head/tag
names use `dml_name_validate`; values are 32-lowercase-hex commit IDs, **not
pointers**. Each packs key is a 64-lowercase-hex whole SHA with exactly
`{"index_offset":uint64,"index_sha256":hex64,"records":uint32,"size":uint64}`;
apply DMLK/tail/index bounds above before I/O. There is no separate fixed pack
count promise such as “5,500 packs”: exact encoded 1-MiB capacity decides.

Receipts are exactly `receipts[operation_id] = {"created_at":uint64,
"intent":<complete canonical push intent with local:null>}`. Validate map key,
operation ID and exact endpoint target equality. No special single/batch receipt,
`intent_sha256` shortcut, manifest pointer, or pack list is stored. Exact retry
compares the complete intent after setting only `local:null`, ignoring creation
time. `lookup` is payload/repository/cache-free, even after ref deletion or GC.
Absent receipt is NOT_FOUND, not evidence of failed publication. Never reuse an
operation ID after TTL/prune; the at-most-once promise depends on retained receipt
evidence. Publication TTL uses `created_at < now-ttl`, with underflow-safe math
and exclusion of the newly inserted receipt; age prune is inclusive `<= cutoff`.
Setting TTL never expires rows by itself. Receipts retain **zero** packs/objects
against repack or GC, matching native repository historical receipts.

Keep the current `dml-push-receipt-v1` inspection projection fields exactly:
`profile,operation_id,created_at,updates,updates_sha256,roots,stream_sha256,token`.
Packed projection has `stream_sha256:null`; updates digest uses
`dml_ref_updates_digest`, not a fake DMLP stream digest. Token is lowercase hex of
the exact canonical stored `{created_at,intent}` bytes (existing 512-KiB token
bound); list retains the 10-MiB complete-envelope bound. Update endpoint and
Python validators for null without altering repository receipt binary DMLP.

### One intent grammar, two complete payload modes

Keep existing `dml-sync-operation-v1`, `version:1` and exact keys:
`profile,version,action,target,operation_id,updates,roots,pointers,
stream_sha256,manifest_sha256,local`. No `dml-packed-sync-v1` or packed-batch
profile. Existing descriptor grammar stays `{kind,name,op,expected,target}`:
1..256 unique `(kind,name)`, sorted; `kind=head|tag`; `op=put|force_put|delete`;
IDs hex32 or null; root list is sorted unique non-delete targets. Fetch has only
put descriptors. Tag publication requires absent expected and ordinary put;
force is heads-only with nonnull expected; delete requires expected and null
target. Nonforce head replacement proves expected ancestry through **all** local
commit parents. Same-tip validates source; batch guard failure is atomic.

Payload modes are structurally unambiguous, not selected by backend name:

* Repository mode: **both** stream/manifest digests are nonnull hex64; pointers
  completely cover distinct `(kind,target)` puts with existing
  `{ref_kind,root,stream_sha256,manifest_sha256}` shapes and consistency rules.
  Delete-only has empty pointers/roots but still both canonical empty-stream
  digests. Repository drivers reject packed mode.
* Packed mode: **both digests null and pointers exactly `[]`**, including
  delete-only. Packed drivers reject repository mode before staging. Mixed
  null/non-null or nonempty pointers with null digests reject universally.

Existing local attachment remains null for low-level push, required for fetch,
and the existing exact object for porcelain push:
`repository,repository_identity,remote_name,definition,tracking_expected,
owned_directory`. Native platform-tagged repository/directory identity, aligned
tracking guards, definition/target equality and owned-directory rules remain.
A prepared packed push is source-backed: validate closure in one READ snapshot;
do not pin via a hidden ref or capture a DMLL manifest. CLI/porcelain saved prepare
MUST capture a nonnull `local` source repository/path identity (`remote_name`
and `definition` may both be null). local:null remains valid for direct C calls,
stored receipt identity and read-only/historical recovery. **After receipt
absence**, a saved driver must have its captured source attachment or a complete
verified plan before planning/staging a new publication; otherwise it rejects
before payload I/O. This is not a parse/load requirement and never blocks exact
historical receipt recovery after source/payload loss. It never adopts the
current CLI -R as a new source. Later local GC can remove its source; resume then
fails before remote mutation unless a complete verified saved pack plan covers
it. Packed-push operation load and read-only lookup MUST NOT open/probe captured
source `local.repository/data.mdb`: state-directory identity, seal, binding and
saved evidence remain strict, but exact historical metadata succeeds even with
a missing, replaced, symlinked or unreadable source. After receipt ABSENCE,
enforce captured `repository_identity` before new planning/staging/publication;
replacement, symlink and unreadability reject without fallback/adopting runtime
`-R`. Only genuine captured-path absence plus a complete verified saved plan
bypasses attachment. After successful same-physical-source attachment, existing
complete-plan proof can also recover an unavailable selected closure (including
local-GC loss), without repairing/certifying intrinsic source-record health.
Post-ACK named-definition tracking still requires exact local
identity: persist clean remote ACK first, then guard identity before LOCAL_READY;
failure stays terminal/acknowledged without a local writer. Repository push and
all fetch identity rules are unchanged. Lookup requires no source or payload.

Executable (`s3`/plugin) head and tag prepare first negotiate capabilities to
select repository versus CAS-store payload mode; packed mode requires
`get_range`. This is one capabilities-only subprocess, with zero remote
metadata/payload HTTP requests, no pack-cache writes and no guard reservation.
S3 capabilities perform local validation/model inspection only, never S3 HTTP.
Resume independently negotiates in its own subprocess. Filesystem/SSH head
prepare remains fully offline.

### Closed caller-state grammar

Root files remain `identity.json,intent.json,seal.json,binding.json,attempt.json,
acknowledged.json,completed.json,lifecycle.json`, with existing required/optional
ordering. For packed mode, optional `data/` contains **only** `plan.json`,
`packs/<hex64>`, `downloads/<hex64>` and their directories. No recursive arbitrary
temp directory, symlink/reparse point, hardlink or out-of-plan payload is accepted.
Repository-mode `data/` retains its existing pieces/manifests grammar separately;
there is no remote old-layout coexistence. Temporary codec/scratch/delta work
uses exclusively owned private scratch outside saved `data/`, so no broad temp
name exception is needed. Atomic plan/payload installation leaves an unexpected
interrupted file inspectable as an issue, never automatically deletable.

`data/plan.json` is proposed canonical JSON, at most 1 MiB, exactly
`{"action":"push"|"fetch","intent_sha256":hex64,"metadata_sha256":hex64,
"packs":[descriptor-with-sha256,...],"profile":"dml-packed-plan-v1","version":1}`.
Each row has exactly `sha256,size,index_offset,index_sha256,records`; rows sorted
by sha256, unique. For push rows identify `packs/`; for fetch `downloads/`.
Only complete installed payloads may be present; missing planned payloads are
resumable, not corruption. A fetch plan is a progress cache, never authority over
a new metadata snapshot; selected intent roots stay fixed. Native resume verifies
whole pack and plan/intent binding before reuse; snapshot-dependent delta may be
recomputed against a new explicit attempt without changing semantic identity.

M04 implementation clarification approved by the orchestrator: keep this exact
plan schema, with no additional saved file. Strictly validate canonical
schema/profile/version, action, `intent_sha256 == dml_operation_digest(intent)`,
lowercase-hex `metadata_sha256`, sorted unique descriptors and every present
saved pack's size/whole SHA/index SHA+offset/full DMLK structure **before** any
replacement or new payload work. Structural, intent, descriptor and payload-byte
alterations reject; missing declared files remain resumable. A metadata hash
mismatch is a freshness trigger, not a keyed/tamper-proof seal against a
metadata-hash-only edit. Preserve every original ref guard and fully revalidate
selected all-parent closure and fast-forward ancestry against current catalog
plus verified saved packs. With an attached source, revalidate/replan against
current membership so concurrent catalog changes cannot drop a dependency.
Without source, reuse only if those verified inputs prove complete selected
closures and required ancestry; otherwise reject. Atomically rewrite the plan's
metadata binding only after successful revalidation. Exact historical receipt
lookup still bypasses source, directory, cache and payload work.
Admin hashes complete files and index tails against the plan and validates
plan/descriptor/header/footer without inflating/opening LMDB; unknown entries
block cleanup. Existing no-follow handle
identity/token, include-unresolved, partial deletion and reinspection rules apply.
`plan.json` uses its own bound, not the 4096-byte lifecycle marker bound.

## 6. Exact native service and driver cutover

M04 retains snapshot open/close/metadata/etag/target signatures and receipt/admin
functions from `include/dml/cas.h`.

M04 implementation clarification approved by the orchestrator: source-backed
prepare uses a public validate-only entry point, with no transfer capture:

```c
dml_service_code dml_cas_source_validate(dml_txn *txn,
    const dml_object_id *roots, size_t root_count, const char *scratch_parent,
    dml_service_error *error);
```

The caller owns one live READ transaction spanning selected ref tips, all local
tracking guards, the pinned remote definition and complete all-parent typed
closure validation. The service never ends that transaction, mutates state,
creates hidden refs or captures DMLL/manifests. Roots are 0..256 unique commit
IDs; zero is a no-op only after validating the transaction and operands. All
traversal/membership uses bounded private LMDB scratch. The exact thin binding is
`core.cas_source_validate(txn, roots, scratch_parent=None) -> None`, with a tuple
of 16-byte IDs and the existing filesystem converter. Installed C and wheel
audits cover this intentionally public addition. Remove `dml_cas_pointer`, pointer accessors,
`dml_cas_object`, `dml_cas_probe_fn` and other manifest/piece-based CAS callbacks. Replace transport types
with the following exact proposed signatures (existing names deliberately cut
over, no compatibility overload):

```c
size_t dml_cas_snapshot_pack_count(const dml_cas_snapshot *snapshot);
dml_service_code dml_cas_snapshot_pack(const dml_cas_snapshot *snapshot,
    size_t index, dml_cas_pack_info *out, dml_service_error *error);
typedef dml_service_code (*dml_cas_fetch_fn)(void *context,
    const uint8_t sha256[32], uint64_t size, bool ranged,
    uint64_t start, uint64_t end, const char *destination,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_available_fn)(void *context,
    const dml_cas_pack_info *packs, size_t count, bool *available,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_put_fn)(void *context,
    const dml_cas_pack_info *pack, const char *path, bool *created,
    dml_service_error *error);

typedef struct {
  dml_repo *repository;
  const char *directory, *pack_cache, *scratch_parent;
  size_t import_map_size;
  uint64_t now_epoch_s;
} dml_cas_publication_options;
dml_service_code dml_cas_snapshot_validate(dml_cas_snapshot *snapshot,
    bool deep, dml_cas_fetch_fn fetch, void *context,
    const char *scratch_parent, size_t import_map_size,
    dml_service_error *error);
dml_service_code dml_cas_publication_open(const dml_cas_snapshot *snapshot,
    dml_bytes intent, const dml_cas_publication_options *options,
    dml_cas_publication **out, dml_service_error *error);
dml_service_code dml_cas_publication_prepare(dml_cas_publication *publication,
    dml_cas_fetch_fn fetch, void *context, dml_service_error *error);
size_t dml_cas_publication_pack_count(const dml_cas_publication *publication);
dml_service_code dml_cas_publication_pack(const dml_cas_publication *publication,
    size_t index, dml_cas_pack_info *out, dml_buffer *path,
    dml_service_error *error);
dml_service_code dml_cas_publication_stage(dml_cas_publication *publication,
    const dml_cas_pack_info *pack, const char *path,
    dml_cas_available_fn available, dml_cas_attempt_fn attempt,
    dml_cas_put_fn put, void *context, dml_service_error *error);
dml_service_code dml_cas_publication_publish(dml_cas_publication *publication,
    dml_cas_attempt_fn attempt, dml_cas_metadata_fn metadata_cas,
    void *context, uint64_t now_epoch_s, dml_service_error *error);
```

`snapshot_pack_count` returns zero for NULL/empty snapshots; `snapshot_pack`
copies one descriptor in ascending SHA order, with chunks=0 because metadata
omits that footer-only count. NULL snapshot is INVALID_ARGUMENT and out-of-range
index INVALID_BOUNDS; required out starts zero and is unchanged on failure.
`dml_cas_attempt_fn`, `dml_cas_metadata_fn`, publication inspect/info/close and
admin finish/recheck retain their current signatures/outcome roles. `fetch`
receives exact full size; full requests have ranged=false,start=end=0; range is
inclusive and size remains whole-pack size. Callback writes/fully closes a fresh
native-owned destination; native checks actual byte count/digest/structure and
removes partial output. Available returns one exact size/digest-verified HEAD
flag per row (1..256); malformed/mismatching existing object is integrity damage,
not absence. Fresh staging goes straight to PUT, without a pre-HEAD; only resumed
plans may probe already-staged availability. Put reports created; native issues
exactly one availability probe on created=false and none on created=true.
Attempt callback occurs immediately before every attempted immutable PUT and
metadata CAS; only metadata attempt records saved ref-publication uncertainty.

Prepare checks exact receipt first, then all guards/local source ancestry, then
verified indexes and bounded delta/pack planning. It never runs old
all-published manifest/piece closure preflight and never silently repairs a
missing old pack: newly planned bytes are determined by verified membership,
not availability. It validates local new bytes and planned dependencies.
Snapshot validate with deep=false validates all bound indexes and root presence;
deep=true independently fetches every referenced pack and verifies complete
head/tag closure through native scratch import. Receipts never enter live roots.
Publication open copies snapshot/options except borrowed repository lifetime.
Options is required. Only after receipt absence, directory is required for a
new publication and names an existing trusted caller-owned **data directory**
(plan.json/packs/downloads live directly inside it), validated with the closed
saved-artifact grammar. Historical success opens neither data directory nor
cache and permits directory=NULL. scratch_parent=NULL selects system temp.
pack_cache=NULL selects the default captured-local-repository cache when one is
available, otherwise session-only scratch; an explicit cache path is runtime-only
and trusted. Direct C repack has no captured local repository, so NULL cache is
session-only; porcelain/CLI supplies its repository's default cache path.
No repository is required for an exact historical result; after receipt absence,
a new publication needs the captured source or a complete verified plan. `pack_count` returns zero
for NULL/unprepared/historical plans; after prepare, `pack` copies one descriptor
in ascending SHA order and an owned filesystem-path byte buffer (native POSIX
encoding; UTF-8 for Win32 conversion), with no trailing NUL. Caller appends a
private NUL-terminated copy before passing it to `stage`'s `const char *path` and
frees the returned buffer with `dml_buffer_free`; the named artifact exists while
that plan's caller staging exists. Outputs start zero/empty; unprepared
returns CORE_ERROR/INVALID_STATE and an out-of-range index INVALID_BOUNDS;
failure changes neither output. These accessors let installed C callers stage
without parsing plan.json or reproducing native planning. Only native-planned
pack/path pairs may be staged; changed bytes reject. Publish checks all planned
packs successfully staged/verified, preserves all untouched metadata, applies
refs+TTL+receipt in one bounded candidate and issues **one original-ETag CAS**.
No post-candidate object traversal or automatic second CAS.

### Driver actions/events (`include/dml/sync.h`)

Keep `dml_sync_create/next_action/accept_event/destroy` signatures and all
repository-mode actions. Add copied runtime `const char *pack_cache`, borrowed
`dml_repo *repository`, and `size_t import_map_size` to `dml_sync_options`.
`import_map_size=0` selects the existing 64-MiB scratch-import default; nonzero
must be at least 1 MiB and forwards to every packed scratch reconstruction/import
path. CLI/porcelain forwards its explicit `map_size`. The capacity is copied,
never persisted or automatically grown; insufficient space returns `map_full`
before publication. `piece_budget` remains the API name and counts actually
transferred missing **packs** on packed paths. Add
`DML_SYNC_ACTION_GET_PACK_INDEX`, `DML_SYNC_ACTION_GET_PACK`; existing PROBE/STAGE
handle packs with the following action additions:

```c
const dml_cas_pack_info *packs; /* count rows; NULL for repository actions */
bool ranged;
uint64_t range_start, range_end;
bool recheck; /* SNAPSHOT only: read-only post-false-CAS classification. */
```

Remove `action.object`/the deleted CAS enum; repository action kind determines
manifest versus piece (GET_MANIFEST/STAGE manifest path, GET_PIECE/STAGE piece
path); add explicit `bool manifest` for repository PROBE/STAGE to avoid path
inference. Existing manifest `rows` are NULL on packed actions; packs are NULL
on repository actions; never both. Pack GET actions carry one descriptor,
owned fresh destination in `path`, exact full size, and range fields only for
GET_PACK_INDEX. Initial SNAPSHOT has recheck=false; its METADATA copies the
original snapshot of an attempt exactly once. A later SNAPSHOT with recheck=true
accepts METADATA solely into a separate temporary latest snapshot for read-only
post-false-CAS classification; it cannot replace the original ETag/catalog.
COMPLETE after GET lets C verify bytes and ingest indexes/graph. AVAILABLE
supplies one flag per PROBE row. STAGE uses ATTEMPT then COMPLETE; add
`bool created` to `dml_sync_event` (meaningful only for packed STAGE COMPLETE),
allowing native created=false HEAD verification. Local planning/cache/file
validation happens in native driver calls, not semantic host actions.

NEGOTIATE, LOOKUP, SNAPSHOT, SELECT, PUBLISH, CLOSE, LOCAL_READY, PAUSED and DONE
retain sequence, error and session meanings. Packed SELECT emits roots/updates
with null digests and pointers []; LOOKUP is metadata-only. PUBLISH ATTEMPT is
mandatory before possible write. Add `dml_bytes metadata` to `dml_sync_action`
for the complete native-built PUBLISH candidate; host executes only conditional
byte PUT with `etag`. False publication accepts NOT_FOUND (current convention)
and at most one recheck=true SNAPSHOT/metadata reread to classify exact receipt,
changed guard or unchanged-guard conflict; never another CAS in that attempt. Existing events
otherwise remain; invalid sequence/count/payload rejects without advancement.

Fetch GET_PACK verifies whole SHA and full DMLK, traverses only missing reachable
records (all parents) with bounded scratch, skips complete local closures and
emits dependency-first DMLF. CLOSE+FINISH precedes LOCAL_READY; its `path` is that
owned DMLF, valid until driver destroy/integration. Host begins one writer,
checks pinned definition plus **all** tracking guards, calls
`dml_txn_import_frames_file`, applies tracking through
`dml_txn_remote_apply_expected`, commits, then sends INTEGRATED. Any failure
aborts the whole local batch. No remote I/O in that writer. Push LOCAL_READY
performs only existing guarded local tracking integration after remote ACK.
Python bindings mirror these structs/actions; they must not reconstruct plans.

### Exact thin Python binding changes

A pack-info mapping has exactly `sha256,index_sha256,size,index_offset,records,
chunks` (digests lowercase hex64, numbers exact ints, not bool). New binding
shapes are:

```python
core.cas_snapshot_validate(snapshot, deep, fetch, scratch_parent, map_size)
core.cas_publication_open(snapshot, intent, repository, directory, pack_cache,
                          scratch_parent, map_size, now_epoch_s)
# fetch returns None on success or exact False for definite transport absence;
# native code classifies catalogued absence. Arbitrary exceptions are preserved.
core.cas_publication_prepare(plan, fetch)
core.cas_publication_pack_count(plan) -> int
core.cas_publication_pack(plan, index) -> (pack_info, path_bytes)
core.cas_publication_stage(plan, pack_info, path, available, attempt, put)
core.cas_publication_publish(plan, attempt, metadata_cas, now_epoch_s)
core.cas_gc_open(snapshot, deep, scratch_parent, map_size)
core.cas_gc_inspect(plan, list_page, fetch, available, read_metadata) -> bytes
core.cas_gc_collect(plan, expected, quiescent, now_epoch_s, list_page, fetch,
                    available, read_metadata, attempt, metadata_cas,
                    delete_object) -> bytes
```

Existing info/finish/close/admin/receipt methods retain their names and shapes.
`cas_snapshot_info` replaces its `pointers` tuple with a `packs` tuple of
pack-info mappings in SHA order (`chunks=0` until footer validation); metadata,
etag and target entries remain unchanged. Fetch callback is
`fetch(sha256_hex, size, ranged, start, end, destination)->None`;
`available(tuple_of_pack_info)->tuple_of_exact_bools`;
`put(pack_info,path)->bool_created`. Existing attempt, metadata/list/read/delete
callbacks retain byte-I/O-only shapes. Path objects use the existing filesystem
converter, including no-NUL checks. `core.sync_driver_open` adds optional
`repository=None,pack_cache=None` keywords; next/event expose only the exact
new action/event fields above. Binding argument conversions before C leave
native handles unchanged; Python callback exceptions preserve the original
exception plus native cleanup evidence. Return bytes may be decoded to host
values for presentation, never recanonicalized to decide semantics.

M04 adds **private proposed** helpers in `python/core_internal.h`/
`python/dml_core.c`:
`int dml_python_repo_acquire(PyObject *owner, dml_repo **out)`,
`void dml_python_repo_release(PyObject *owner)`,
`int dml_python_repo_enter(PyObject *owner)` and
`void dml_python_repo_leave(PyObject *owner)`. Acquire validates an open
same-thread repository with no active transaction, retains its Python owner and
increments a service-borrow count; release balances both. core_cas/core_sync
hold that borrow until close/destroy. Enter rejects an active caller transaction
or busy owner and marks the borrowed **repository owner** busy for the whole
native call, including callbacks; leave clears it on every exit. Callback
`core.txn_begin(repo)`/repository reuse therefore cannot open a transaction
spanning further native callbacks. `core.repo_close` rejects while a service
borrow exists; a Python ref alone cannot prevent explicit close/UAF.
Transactions between service calls (not spanning a native call) remain allowed
for LOCAL_READY local integration. Cross-thread/busy/reentrant plan or repository
use rejects before native work. These helpers are not installed C symbols or
wheel methods. Lifetime/close/callback-repo-misuse tests are required alongside
the new binding inventories.

### Explicit recovery, not an implicit CAS loop

Within one attempt never refresh the ETag, semantic guards or source roots.
After unknown, explicit lookup first compares historical intent. Exact match
succeeds even if refs/packs changed; collision rejects; absence alone does not
prove nonpublication. An explicit resume may open a **new attempt** with current
metadata/ETag only after receipt absence and checking the original semantic
ref guards unchanged. It may reuse verified staged packs. Thus a metadata-only
admin bump does not permanently strand A with an unchanged ref guard, while a
competing head change cannot be adopted. Each new attempt is again one-shot;
no automatic resubmission and no operation-ID reuse after evidence pruning.

## 7. Additive range wire and atomic pack-only switch

Keep `protocol:"dml-remote-adapter-v1"`, `mode:"cas-store"`, `checksum:"sha256"`,
canonical target identity and existing advertised limits. M03 adds known optional
feature `get_range` alongside mandatory `head_batch`; list_page/delete_object
remain an independently paired optional grant. M04 packed driver requires
get_range before staging. Repository-mode declarations are unchanged.

For S3 the complete capability result has exactly `protocol,mode,identity,
checksum,limits,features`; limits is exactly
`{object_max:2147483648,metadata_max:1048576,batch_max:256}` and S3's feature array
is exactly `["head_batch","get_range","list_page","delete_object"]` (the
standalone S3 shell always declares the paired GC operations, independent of IAM). Generic adapters
may advertise larger object/metadata capacities but the driver's frozen request
bounds remain 2 GiB/1 MiB; batch_max is exactly 256. Features are distinct known
strings; no implicit grants. Handshake request is exactly
`{op:"capabilities",protocol:"dml-remote-adapter-v1",backend,target,
runtime_options}`. S3 target is exactly `{bucket,prefix,region}` with current
standalone/native target validation unchanged (prefix 1..877 ASCII bytes,
slash-separated dml-name components); runtime_options is exactly optional
`head_workers` in 1..32, default 8, never persisted into identity.

All requests are canonical ASCII JSON plus LF, with exactly the named fields;
success is one `{ok:<value>}` JSON line, rejection one `{error:<status>}` line.
Metadata/immutable payload bytes follow their line without another delimiter.
Every op below includes `op` in addition to these request fields:

| Op | Request fields / following input | Success value / following output |
| --- | --- | --- |
| head | key | `{exists:false}` or `{exists:true,size,sha256}` |
| head_batch | keys array, 1..256 | ordered array of exactly one head result per key |
| get | key; optional range as below | `{size,sha256}` followed by exactly size bytes |
| put_immutable | key,size,sha256; exactly size raw bytes | `{created:bool}` |
| get_metadata | none | `{exists:false}` or `{exists:true,etag,size}` followed by exactly size bytes |
| cas_metadata | expected_etag (quoted string or null),size; exactly size bytes | `{published:bool}` |
| list_page | continuation (null initially),limit in 1..128 | `{objects:[{key,size},...],continuation}` |
| delete_object | key | null |
| close | none | null, then EOF and exit 0 |

head/full-get/put sizes are 1..2 GiB, metadata sizes 1..1 MiB; all digests hex64.
Listed sizes may be 0..INT64_MAX for reporting foreign objects. Continuations
are null or 1..2048 printable nonspace ASCII bytes, globally cycle-checked by C;
listing keys are NUL-free UTF-8, at most 1024 bytes, in strict global UTF-8 order.
Request/small-reply JSON limit is 4096 bytes excluding LF; head_batch uses
64 KiB, list_page replies 1 MiB. A request key is an opaque nonempty key string
at most 1024 bytes at the generic native boundary; the standalone S3 shell also
requires slash-separated valid ASCII names and prefix+key at most 1024 bytes.
The packed engine emits only its two recognized key shapes; deletion is further
restricted below. Existing wire error names and sticky session reducer remain.

Existing `get` becomes either exactly `{op:"get",key}` or
`{op:"get",key,range:[start,end]}`; range is an inclusive two-uint64 array,
`0<=start<=end`, checked `end-start+1<=2 GiB`. No null, bool, reversed, suffix,
open-ended or partial array forms. Unknown feature/range reply rejects. Full
success is `{ok:{size,sha256}}` plus exactly size raw bytes; full HTTP must be
200 without ContentRange. Ranged success uses the **same envelope**, size is
slice length and SHA is slice SHA, not whole-object SHA. HTTP must be 206,
ContentRange exactly `bytes start-end/total`, `end<total<=2 GiB`, exact length,
no extra body bytes. Disk-spool and hash/close SDK body **before** announcing a
success frame; truncated, extra, ignored-range or malformed headers reject.
The native caller additionally compares slice SHA with descriptor index SHA.

`SubprocessBlobStore.get(key,stream,limit,*,range=None)` and
`S3Store.get(key,output,metadata=False,byte_range=None)` are proposed exact host
signature additions. Range never applies to get_metadata. Loopback support is
**`tests/s3_loopback_support.py`**, not nonexistent `tests/s3_fixture.py`; generic
adapter fixtures/conformance are `tests/remote_adapter_fixture.py` and
`tests/check_remote_adapter.py`.

M04 atomically restricts delete_object in native validator, host, S3 and tests to
`^packs/[0-9a-f]{64}$`; M03 leaves the current pieces/manifests restriction until
the engine switches. Metadata, prefixes, unknown keys and old families reject
before I/O. `put_immutable` retains size/hash input verification, a single SDK
PutObject with IfNoneMatch="*" and ChecksumSHA256. created=true performs **zero**
GET readbacks/HEADs; unretried 409/412 yields created=false then native driver
requests exactly one HEAD verifying size+whole SHA. Remove `_object_store.put`'s
current unconditional GET readback in M04, not M03. cas_metadata uses one
IfMatch/or-IfNoneMatch PUT; false unretried conditional response differs from
unknown transport/timeout/retried response. Reject SDK redirects as today.

Routine roles need read/write metadata+packs, not list/delete permissions.
Separate GC role permits ListBucket scoped to prefix and DeleteObject only
`PREFIX/packs/*`, never metadata or unrestricted PREFIX/*. Loopback proves real
SDK conditional/range/checksum request shape, not AWS/IAM/TLS authorization.

## 8. GC and metadata administration

Existing receipt/ref admin signatures remain; packed codec replaces pointer
projection. Exact deletion removes only the head/tag row with captured raw-ID
guard, preserves empty maps and does zero object deletes. Original-ETag one-shot,
exact prune token, no-op age prune, TTL configuration, final-close uncertainty
and one read-only recheck keep existing native semantics.

GC open adds `bool deep` immediately after snapshot:
`dml_cas_gc_open(const dml_cas_snapshot *snapshot, bool deep,
const char *scratch_parent, size_t import_map_size, dml_cas_gc **out,
dml_service_error *error)`. Change inspect/collect exactly as follows; other GC
functions retain their signatures. The fetch/available callbacks are section 6's
pack callbacks. deep is copied, never changes mid-plan.

```c
dml_service_code dml_cas_gc_inspect(dml_cas_gc *plan, dml_cas_gc_list_fn list,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_gc_read_fn read_metadata, void *context, dml_buffer *report,
    dml_service_error *error);
dml_service_code dml_cas_gc_collect(dml_cas_gc *plan, dml_bytes expected,
    bool quiescent, uint64_t now_epoch_s, dml_cas_gc_list_fn list,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_gc_read_fn read_metadata, dml_cas_attempt_fn attempt,
    dml_cas_metadata_fn metadata_cas, dml_cas_gc_delete_fn delete_object,
    void *context, dml_buffer *result, dml_service_error *error);
```
Default inspection validates all metadata-bound indexes, every head/tag root's
membership, exact HEAD checksum/size for catalogued packs, complete ordered
namespace listing and metadata stability. It does **not** claim full closure
validation. `deep=true` independently downloads/validates every catalogued pack
and complete head/tag closure through native scratch import (no cache hiding).
Receipt roots are not inspected for retention. All catalogued packs are live
for GC, even if individual records are unreachable; repack reduces that catalog.
Missing catalogued packs, wrong lengths/hashes, missing roots or broken deep
closure reject. Foreign keys are bounded report findings that set
collectible=false and token=null; duplicate/out-of-order pages and continuation
cycles reject. metadata.json must appear exactly once with current size.

Exact report keys are `profile,target,metadata_etag,deep,heads,tags,receipts,
live,unreachable,foreign_count,foreign_keys,foreign_keys_truncated,collectible,
token`. Profile is `dml-cas-gc-v1`; target is the canonical endpoint object;
metadata_etag is the original quoted ETag; deep/collectible/foreign_keys_truncated
are bools; heads/tags/receipts and foreign_count are uint64 counts. live and
unreachable are exactly `{count:uint64,bytes:uint64}` and count remote **pack
objects**, not records. foreign_keys is the first at most 128 foreign names in
namespace order; foreign_keys_truncated is exactly foreign_count>128. token is
hex64 or null as below; no unbounded foreign-name array.
Token is SHA-256 of canonical JSON
`{profile:"dml-cas-gc-v1",target,metadata_etag,metadata:<parsed complete state>,deep}`
followed by ordered listing lines, each canonical `{key,size}` plus LF. Exact
token bytes change with packed semantics; no old-token compatibility. No token
until listing/validation/stability all finish.

Collect repeats inspection in the same depth mode, requires exact expected
hex64 token and quiescent=true. Optional TTL prune is one original-ETag CAS,
then complete reinspection of that projected snapshot before deletion. Before
each sorted unreachable pack delete and after sweep compare metadata bytes and
ETag; drift aborts. Only unlisted-from-catalog recognized packs are candidates.
Online pushes/repack/readers MUST be stopped throughout collection; guards do
not close a check/delete race. Attempt hooks precede writes; partial counts/
removed-key accessors report acknowledged deletions only, ambiguous last delete
stays unknown. Clean collect result is exactly canonical
`{metadata_etag:<final verified quoted ETag>,removed:uint64,removed_bytes:uint64}`;
a TTL CAS changes which verified ETag is returned. Clean finish required;
failures require explicit reinspection.

## 9. Online repack and public CLI (M05)

Proposed additions to `include/dml/cas.h`, implemented in `src/cas_repack.c`:

```c
typedef struct dml_cas_repack dml_cas_repack;
typedef struct {
  uint64_t kept_packs, replaced_packs, new_packs;
  bool attempted, published, unknown, terminal, closed;
} dml_cas_repack_info;
dml_service_code dml_cas_repack_open(const dml_cas_snapshot *snapshot,
    const char *pack_cache, const char *scratch_parent, size_t import_map_size,
    dml_cas_repack **out, dml_service_error *error);
dml_service_code dml_cas_repack_apply(dml_cas_repack *plan,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_attempt_fn attempt, dml_cas_put_fn put,
    dml_cas_metadata_fn metadata_cas, void *context,
    dml_service_error *error);
dml_service_code dml_cas_repack_finish(dml_cas_repack *plan, bool clean_close,
    dml_service_error *error);
dml_service_code dml_cas_repack_inspect(const dml_cas_repack *plan,
    dml_cas_repack_info *out, dml_service_error *error);
void dml_cas_repack_close(dml_cas_repack *plan);
```

Open copies one snapshot/ETag/paths, owns bounded scratch, no callbacks. Apply
validates indexes and computes exact live all-parent closure from heads+tags,
not receipts. Walk records natively, downloading and verifying necessary packs;
no imaginary “header-only GET” can replace compressed chunk decoding. A pack
with all records live is kept untouched if decoded frame total >=8 MiB or it is
a clean >=1-MiB-record singleton. Never rewrite a live large singleton merely
to improve compression. Fragmented/dead-bearing others contribute only live
records to dependency-first new packs; fully dead packs need no replacement.
Same typed ID across packs requires exact same native bytes when used; select
lexicographically smallest pack SHA for deterministic lookup, do not duplicate
emission. Zero changes yields no CAS. Changed plan uploads fresh packs and CASes
only the packs map once against the **original** ETag, preserving heads, tags,
receipts, TTL byte-semantically. False CAS is conflict, no guard refresh/retry;
new orphan uploads are later GC candidates. No delete callback is accepted.
Old physical packs survive so active readers of old metadata can finish.
Finish applies existing clean-close unknown rules; counts are observations,
not proof of a clean remote ACK. No source user repository required or modified.

Python `origin.repack(*, pack_cache=None, timeout=120.0,
runtime_options=None)` returns copied native `dml_cas_repack_info` fields as a
mapping after clean finish; repository endpoints reject unsupported_profile.
The exact thin proposed bindings are
`core.cas_repack_open(snapshot,pack_cache,scratch_parent,map_size)->handle`,
`core.cas_repack_apply(plan,fetch,available,attempt,put,metadata_cas)->None`,
`core.cas_repack_finish(plan,clean_close)->None`,
`core.cas_repack_info(plan)->dict` and `core.cas_repack_close(plan)->None`.
No Python reachability/repack decisions.

Proposed grammar additions/replacements in `python/daggerml/cli.py`:

* `dml [-R REPO] [--pack-cache PATH] repack --remote NAME` (required named CAS
  endpoint, no --quiescent, no DeleteObject privilege).
* `dml [-R REPO] gc --remote NAME --inspect [--deep]` and
  `gc --remote NAME --expected TOKEN --quiescent [--deep]`; native repository/local
  gc rejects --deep. Depth is part of token; collect must match inspection.
* Replace global `--manifest-cache` and public `manifest_cache` options with
  `--pack-cache`/`pack_cache` atomically in M04; no alias. Existing
  `--piece-budget`/`piece_budget` remain; on packed sessions a unit is one missing
  pack actually transferred, on repository sessions one missing piece.
* Read-only lookup/tip/list/receipt calls may accept runtime cache path but do not
  create/read/write it. Repository/SSH endpoints reject pack_cache explicitly.
  Offline state/staging administration and GC reject cache/budget options as
  today; repack accepts cache but rejects piece budgets and saved-state operands.

Public errors/exit codes/JSON presentation otherwise remain current. M06 updates
as-built specs and LMDB diagram only after implementation, making clear that
scratch, pack cache and external S3 storage are **not repository LMDB entities**.

## 10. Design safety evidence

[`spec/s3_packed_remote_design.qnt`](../../../spec/s3_packed_remote_design.qnt)
is a finite design model, not implementation proof or a new runtime replay.
It includes two writers, unknown+lookup/resume and collision handling, FF/guarded
force/create-only tags, original-snapshot publication, online repack, old reader,
metadata-only admin bump and quiescent GC. Its comments own exact finite bounds,
actions, assumptions and commands. Exhaustive safety and six real transition
mutations are required; neither random samples nor reaching a bounded depth
with states still queued counts as exhaustive. No liveness, codec cryptography,
filesystem/LMDB implementation, SDK or real-cloud claim follows from this model.

Run from the assigned worktree, using Quint **0.33.1** and Java 21:

```sh
nix develop .#quint -c quint --version
nix develop .#quint -c quint typecheck spec/s3_packed_remote_design.qnt
nix develop .#quint -c nix shell nixpkgs#jdk21_headless -c \
  quint verify spec/s3_packed_remote_design.qnt --backend=tlc \
  --invariant=safety --server-endpoint=localhost:8833
```

Repeat the last command with `--step=badSkipEtag`,
`badRepackDeletesOldPack`, `badRepackDropsLive`, `badNonFfWithoutForce`,
`badSkipOpCollision` and `badGcSkipEtagCheck` individually. Each must exit with
an actual `Invariant q_inv is violated` counterexample, not a parser/type/server
error. Use separate endpoints for independent concurrent runs. Record generated,
distinct, queued states and complete search depth; delete temporary
`_apalache-out/` before committing. Reachability targets in the model can be
searched by verifying their negations; these witnesses are not liveness proofs.

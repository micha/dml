# Commit transfer

## Authority boundary

This document owns native DMLL and DMLF framing, bounded snapshot and record export,
atomic file import, caller-transaction frame import, guarded push receipts, local application of a fetched tracking tip, and the C
provenance handoff example. [Records and datums](records.md) owns packed records
and IDs; [repository and transactions](repository.md) owns persistence and refs.
[Native manifests](manifest.md) owns DMLM, typed split/assembly, capture and native
inventory; [incremental sync](incremental-sync.md) owns external staging and transport. [Tracked scale handoff](recorded-scale-transfer.md)
owns the Python request/result workflow.

## Caller-transaction DMLF import

`dml_txn_import_frames_file(txn, path, error)` imports a dependency-ordered delta
into a live caller-owned write transaction. It MUST NOT begin, commit or end a
transaction, or change refs or receipts. The caller may check guards, import,
update tracking and commit atomically in that same writer. No repository-wide
export or complete-closure input is required.

The function checks transaction readiness first. A NULL, read or already poisoned
transaction returns `invalid_state` without inspecting the path or touching any
other transaction. Once a usable writer is established, **every failure** poisons
it, including NULL/empty path, allocation, open/read/close, framing, validation,
storage and spill failures. NULL/empty path returns `invalid_argument`. The caller
MUST abort; attempting commit rejects and rolls back all caller writes, including
records already spilled to unpublished LMDB pages. Success leaves the transaction
open and usable. Paths are trusted local C strings; inputs, transaction/repository
state and optional error storage MUST be disjoint.

### DMLF v1 format and limits

DMLF has a 16-byte header: ASCII `DMLF`, little-endian uint32 version `1`, then
little-endian uint64 frame count. Exactly that many frames follow:

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 2 | Little-endian record type: datum `2`, node `3`, DAG `4`, tree `5`, commit `6` |
| 2 | 2 | Zero reserved |
| 4 | 4 | Little-endian packed-record length |
| 8 | 16 | Raw expected object ID |
| 24 | length | Complete native packed record |

Count MUST be 0–16,777,216, packed length 20–16,777,216 bytes, and complete file
length at most 1 TiB. Count zero with exact EOF is valid and writes nothing.
There are no roots, padding, checksums or trailing bytes. The frame grammar is
shared with `dml_txn_export_record_file()`, which emits **one frame**, not a DMLF
header or complete file. DMLF is neither a DMLL full-closure stream nor a stored
repository entity.

Every frame MUST fully decode, match its header type and recomputed native ID,
and have all direct typed dependencies present in the current transaction or
earlier frames. This includes composite datum members, every ordered commit
parent and the ERROR-node requirement for an ERROR datum target. Forward/missing
edges reject even if a later frame would supply the dependency. Existing and
repeated records are reused only when byte-identical; conflicting stored bytes
MUST NOT be overwritten. Each stored or reused record invokes native transfer
spilling without committing.

The importer owns one reusable at-most-16-MiB record buffer and no
record-count-sized heap index or whole-repository export. Native decoder/cursor
state, LMDB spill-ID metadata, map reservation, page cache and disk are separate
from this payload bound; this is not a constant-RSS promise. Capacity is explicit,
with no map growth or RAM fallback.

| Failure | Status |
| --- | --- |
| Bad magic/version or nonzero frame reserved field | `invalid_header` |
| Truncation, count/length/total limit or nonexact EOF | `invalid_bounds` |
| Unsupported/mismatching type or wrong ERROR target kind | `invalid_kind` |
| Wrong expected ID or conflicting stored bytes | `integrity_error` |
| Missing typed dependency, including composite datum dependency | `not_found` |
| File I/O, including final read/close | `storage_error` |
| Allocation / LMDB capacity | `out_of_memory` / `map_full` |

Malformed packed records retain more specific native decode errors. The first
failure wins even if closing the input also fails.

## Repository behavior

A DMLL stream describes the union of its listed commits' transitive typed object
closures, including every parent commit. It MUST contain one frame per `(type,
ID)`, with all dependencies before their users and no unreachable frames. DMLL
v1 lists 0–256 sorted unique roots using the [sole framing grammar](#dmll-v1-format-and-limits).
A receiver MUST
reject missing dependencies even if it already stores them. Streams contain no
refs, receipt metadata, named remote definitions or external URI resources.
They are external files, not LMDB records or retention roots.

`dml_repo_import_file()` validates the entire stream, then imports atomically
without changing refs. Existing byte-identical objects are reused; conflicting
stored values MUST NOT be replaced. Reimport succeeds while local data agrees.
The repository MUST have no active transactions. Single-ref import variants
require exactly one stream root and a root-ID output. Batch variants return only
status. Failure leaves any output and committed repository state unchanged.
Paths are trusted local C strings. See [disk-backed import](#disk-backed-full-closure-transfer)
for scratch, validation and resource rules shared by every variant.

`dml_txn_export_file()` selects roots and exports their complete typed closure
from one caller-owned read snapshot using bounded private LMDB scratch. Individual
[record exports](#native-incremental-inventory-and-receipt-isolation) remain the
record-local inventory primitive. DMLB, its buffer APIs and the former M1
whole-stream exporters remain removed, not compatibility interfaces. Tag names
and ref kinds are not included in DMLL. Existing head publication, staging,
tracking import and apply APIs remain head-only; explicit tag APIs below never
select a head.

### Atomic staging

`dml_repo_import_file_staged()` imports and creates one local head in the same
write transaction. Names use the [ordinary name profile](objects.md#names-and-canonical-ordering).
An existing head MUST reject, even if it already targets the selected commit.
No other ref changes. The staging ref is an ordinary retention root, not
approval of the commit. Atomic staging prevents collection between object
insertion and pin creation; unpinned import followed by separate ref creation
does not provide that guarantee.

### Guarded publication

`dml_repo_import_file_expected()` atomically compares a head, imports and
publishes it. `NULL expected` requires an absent stored row; otherwise the
stored ID MUST match exactly. Comparisons are by value, not ref generation.
A dangling ref is not absence.

An existing expected tip MUST equal the selected commit or be reachable through
any of its commit-parent edges. Its complete local closure MUST already match
the incoming bytes **before any insertion**. Guarded publication MUST NOT repair
old history. A valid same-tip receive validates the stream, expectation and
old closure, then returns the selected ID without writing. Failure changes no
committed objects or refs; success changes only the named head and needed objects.

`dml_repo_import_file_expected_force()` additionally allows a lease-checked
non-fast-forward head update. An exact non-NULL `expected` is required
(`invalid_argument` otherwise); blind overwrite is not supported. Only ancestry
is relaxed. If the old tip occurs in the stream, its complete local closure MUST
already match; otherwise its direct links MUST validate. Structural damage is
not repaired or ignored. Tags and tracking refs are not selected by this API.

### Receipted guarded publication

`dml_repo_import_incremental_file_expected_receipt()` adds a timestamped **DMLP
v1** acknowledgment. The caller chooses a fresh repository-global
`operation_id` satisfying the ordinary name profile. This namespace is separate
from refs and application-local recorded-scale receipts.

- The receiver MUST validate the complete stream before its write transaction.
  Intent binds kind, `force`, destination head, exact expected tip or absence,
  selected root ID, and SHA-256 of **all DMLL bytes**, including frame order.
  The operands after `operation_id` are `bool force`, `uint64_t now_epoch_s` and
  `uint64_t receipt_ttl_s`. Force requires an exact expected ID and uses the
  structural checks above. Creation time is stored but excluded from matching.
- For an unused ID, ordinary publication guards apply. Objects, head and receipt
  MUST commit atomically. An explicit valid same-tip push records only a receipt.
  Abort or storage failure leaves neither a receipt nor any publication change.
- An existing matching receipt MUST return its historical root without reading
  current refs or graph objects. It does not rewrite that receipt's timestamp.
  With expiry disabled it writes nothing; configured TTL may prune neighbors. A different valid intent rejects
  with `invalid_state`; malformed retained metadata is `integrity_error`.
- Ordinary imports neither create nor consult receipts. A stale ordinary push
  cannot backfill an acknowledgment merely because its candidate is now the tip.

Preserve the original receiver identity, intent operands and exact stream bytes
for an ambiguous retry. Reassembling the same graph with another valid frame
order changes the digest. Do not change the expectation or operation ID to
recover an unknown outcome. A receipt is historical acknowledgment, not proof
of the current tip, object retention, execution correctness or authentication.
Receipts survive ordinary garbage collection without retaining objects. Expiry
is disabled by default. With `receipt_ttl_s > 0`, publication atomically prunes
receipts strictly older than `now_epoch_s - receipt_ttl_s` before matching; failed
publication rolls pruning back, and a newly written receipt never expires in its
own transaction. Explicit [age or exact-value pruning](repository.md#push-receipt-inspection-and-guarded-pruning)
also relinquishes acknowledgment, without cancelling a push or allowing operation
ID reuse. Lookup does not apply TTL itself; after pruning, absence cannot resolve
an unknown outcome. See [receipt metadata](repository.md#push-receipt-metadata).

### Create-only tag publication

`dml_repo_import_incremental_file_tag_receipt(repo, path, scratch, name,
operation_id, now_epoch_s, receipt_ttl_s, out, error)` validates the same complete
DMLL closure, then imports objects, creates only `refs/tags/<name>` and records a
**DMLP v1 receipt with one tag put descriptor** atomically. Timestamp matching and opt-in TTL follow the
head rules; there is no tag force operand. There is no expected argument: every fresh operation
requires absence, even when an existing tag has the identical target. Heads and
neighboring tags are unchanged. Failed validation, occupied tags, capacity errors
and rollback leave no objects, tag or receipt committed.

The repository-global operation-ID namespace is shared with head receipts. Kind
is part of receipt identity: a head receipt cannot acknowledge a tag operation,
or vice versa. After full stream validation, an exact retained tag receipt returns its historical
root without requiring current tags or objects; any different intent rejects.
The import API still requires complete valid stream bytes. Only the separate
lookup API (also used by runtime prelookup) is payload-free. The tag descriptor
requires an absent expectation and forbids force. Other development versions
reject; no receipt is migrated or reinterpreted.

`dml_repo_lookup_incremental_file_tag_push_receipt(repo, operation_id, name,
root, stream_sha256, out, error)` performs the corresponding metadata-only exact
tag lookup. Output/lifetime, digest, missing-row, malformed-row and ambiguity
rules are the same as head lookup. Receipt inspection/pruning accepts both
supported kinds without granting object retention or name recreation.

### Read-only push receipt lookup

`dml_repo_lookup_incremental_file_push_receipt()` takes the original operation
ID, head, expected tip/absence, selected root, exactly 32 raw whole-stream
SHA-256 bytes and `bool force`. Force requires an exact expected ID. It requires no active repository transactions and reads only the
keyed receipt in one read snapshot, never current refs/objects or stream bytes.
Exact match returns the historical root, including after its objects are
collected. A missing row is `not_found` **as of that read**, not proof that a
push failed or an in-flight push cannot commit. Different valid intent is
`invalid_state`; malformed metadata is `integrity_error`. Failure leaves the
output unchanged. Lookup uses normal LMDB locking, not filesystem read-only open.
For metadata-only get/list and exact-byte transactional deletion, see
[receipt inspection and guarded pruning](repository.md#push-receipt-inspection-and-guarded-pruning).
Pruning is separate from retry lookup and does not prove publication failed.

### Atomic multi-ref publication

`dml_repo_apply_batch_file_receipt(repo, path, scratch, updates, count,
operation_id, now_epoch_s, receipt_ttl_s, error)` accepts **1–256** unique
`(kind, name)` descriptors. `dml_ref_update` contains a `DML_REF_HEAD` or
`DML_REF_TAG` kind, name, operation, nullable expected ID and nullable target ID:

| Operation | Guard and target |
| --- | --- |
| `DML_REF_PUT` head | Target required; absence or exact expected ID; target-specific commit-parent fast-forward |
| `DML_REF_FORCE_PUT` head | Exact expected and target required; only ancestry is relaxed |
| `DML_REF_PUT` tag | Target required, expected MUST be NULL; any existing tag rejects |
| `DML_REF_DELETE` head/tag | Exact expected required; target MUST be NULL |

Duplicates, invalid combinations and counts reject with `invalid_argument`.
The stream's unique roots MUST equal the unique non-delete targets. A delete-only
batch uses the empty canonical v1 stream. One shared dependency-first stream is validated
before the receiving writer; every guard and replaced-tip integrity check MUST
pass before any object insertion. A normal head's ancestry MUST be checked from
that descriptor's target, never inferred from membership in a sibling root's
closure. A replaced old tip within the union requires its complete byte-matching
local closure; outside it, direct links must validate. DELETE compares only the
stored raw ID, like ordinary guarded release, and may remove dangling/damaged
refs without validating or repairing their objects.

Missing objects are inserted once. All puts/deletes, one DMLP v1 receipt
and configured TTL pruning commit in **one LMDB transaction**. Any validation,
guard, capacity or commit failure rolls back the whole batch. A valid exact
historical receipt bypasses current refs/objects after stream validation.
Descriptor order does not affect identity; stream byte order does. Single-ref
and batch APIs normalize to the same complete descriptor array and receipt format.
They share the operation-ID namespace; different valid intent is `invalid_state`.
The
[repository receipt contract](repository.md#push-receipt-metadata) owns encoding.

`dml_repo_lookup_batch_push_receipt(repo, operation_id, updates, count,
stream_sha256, error)` performs read-only exact-intent lookup without stream,
current refs/objects or expiry. It returns `ok`, `not_found`, `invalid_state` or
`integrity_error` under the same historical lookup rules. Missing acknowledgment
MUST NOT trigger automatic resubmission of an `outcome_unknown` operation.

### Atomic multi-ref tracking receive

`dml_repo_import_file_tracking_batch_remote_expected(repo, path, scratch,
remote, updates, count, expected_backend, expected_target, error)` receives all
selected tracking heads and tags together. Descriptors use `DML_REF_PUT` only;
tracking tags may have exact present expectations, and rewind/divergence is
allowed for either kind. Root-set, closure and replaced-tip checks follow the
batch rules above, without head ancestry restrictions.

One write transaction compares the pinned named remote backend/target and **all**
original tracking expectations before insertion, imports the shared union once,
and advances all tracking refs. Any failure preserves all committed state. No
local head/tag or receipt changes. Missing remote refs do not delete tracking.
This receive requires 1–256 descriptors and a nonempty union. Empty inventory
fetch instead uses the separate guarded remote-definition plan without a transfer
stream; zero-root streams are reserved for delete-only publication.

### Guarded tracking receive

`dml_repo_import_file_tracking()` uses the same complete validation and atomic
expectation check, but updates only `(remote, name)` in the tracking **head**
namespace `refs/remotes/<remote>/heads/<name>`. It cannot receive a tracking tag.
Matching expectations allow rewind or divergence; a tracking ref does not move
a head. If the old tip occurs in the stream, its entire local closure MUST
already match. Otherwise its direct references MUST pass ordinary target
validation; that case does not walk its full old closure. Valid same-tip receive
writes nothing. Missing remote heads do not imply local deletion.

`dml_repo_import_file_tracking_tag()` has the same operands, validation, expected
raw-ID CAS, old-history checks, rollback and same-tip no-write behavior, but
selects only `refs/remotes/<remote>/tags/<name>`. Rewind/divergence is allowed. It
never changes local tags, heads or tracking heads and creates no receipt. Objects
and the tracking tag commit together, preventing an unpinned import/GC gap. A
concurrent tracking update makes a stale expectation reject the entire receive;
there is no refresh, retry, tag adoption or use of head apply.

### Definition-guarded tracking receive

`dml_repo_import_file_tracking_remote_expected` and
`dml_repo_import_file_tracking_tag_remote_expected` take the respective existing
tracking import operands followed by `expected_backend` and `expected_target`
`dml_bytes`, before output/error. The explicit `remote` operand selects both the
tracking label and the named definition key. Backend uses the native name profile;
target uses the native opaque UTF-8 target bounds. No endpoint or JSON parsing is
performed by C.

After complete stream validation, the receiving write transaction reads that
named definition and compares both byte strings **before any insertion or tracking
publication**, including same-tip receives. Missing/changed definition returns
`invalid_state`; malformed definition retains `integrity_error`; ordinary native
errors retain their status. Definition check, complete import, original tracking
CAS and publication share one writer. Failures preserve all committed objects,
refs, metadata and output. Legacy importers still accept a label without a
saved definition and are unchanged. This is a value guard, not a generation,
endpoint authentication, IO reservation or network-held transaction.

### Guarded local apply

`dml_repo_apply_tracking()` uses only tracking **heads**, no stream or network.
It never selects tracking tags. An expected tracking ID
is required; `NULL expected_head` requires an absent head. All names use the
ordinary name profile, and the repository MUST have no active transactions.
In one write transaction it MUST compare both stored ref IDs, validate the
selected tracking tip's complete closure, and require an existing head to be
that tip or its ancestor through any commit-parent edge. A valid same-tip apply
checks both expectations and the closure without writing.

Only the named head changes. Apply MUST NOT write objects, change the tracking
ref, merge, force, select another tip, retry or execute anything. Missing
tracking rows are `not_found`; stale IDs, presence mismatch and non-fast-forward
history are `invalid_state`. Malformed refs or missing selected-closure objects
are `integrity_error`; other errors preserve their underlying status. Apply
uses closure-sized traversal metadata, not transfer framing limits. Ref
comparisons do not detect movement away and back to the expected ID.

## Selecting and tracking a remote snapshot

The installed [unified CLI](cli.md) observes source tips, then pushes an explicit
immutable commit or fetches a named head at an explicit selected ID. Fetch's
source selection and expected **local tracking tip** are distinct operands.
A source mismatch rejects rather than selecting a new tip. After fetch and
inspection, guarded local apply can run offline. The [incremental contract](incremental-sync.md)
owns snapshot capture, durable external state, exact retry and backend behavior.

## Disk-backed full-closure transfer

Every import takes a fresh nonexisting scratch path. Its private no-lock LMDB
index uses an 8-GiB virtual map on 64-bit POSIX, or 256 MiB on Windows/32-bit.
Windows may reserve that capacity on disk; capacity can reject inputs below
wire limits. Scratch is removed on return; process death may leave it behind.
The caller owns external temporary-state cleanup.

Validation MUST check all framing, packed encodings, typed IDs, dependency order,
uniqueness, exact root closure and EOF before receiving. ERROR datums contribute
one datum dependency; error nodes contribute one datum dependency whose kind MUST
be ERROR. A well-formed, content-addressed error node targeting another datum kind
returns `invalid_kind`, including during guarded local tracking apply. Validated record bytes
are copied into a private temporary spool, so subsequent input mutation cannot
change inserted bytes. One receiving write transaction applies the relevant
staging/head/tracking guard, checks required old history before insertion, then
inserts objects and publishes atomically. No intermediate insertion batch commits.

The receiver uses one 16-MiB record buffer and bounded per-record work, with
fixed-size index entries on disk. After each insertion a private adapter to the
pinned LMDB engine forces eligible **unpublished** dirty payload pages to spill.
It does not enable `MDB_WRITEMAP`, insert dummy objects or weaken rollback.
Spill-ID bookkeeping, mapped page cache, protected pages and concurrent calls
have separate costs: this is not a constant-RSS or constant-disk promise.
The adapter is coupled to `subprojects/lmdb.wrap`; engine upgrades require
independent spill-interface, dirty-payload and rollback/snapshot review even if
compilation succeeds. The spool contains the complete validated payload. No
benchmark establishes the encoded maxima as practical capacity.

### Native bounded snapshot export

`dml_txn_export_file(txn, path, scratch_parent, options, out, error)` requires a
live caller-owned **read** transaction and a fresh trusted output path. It neither
ends the snapshot nor writes repository state. The native service selects and
validates roots, traverses checked typed dependencies including every ordered
commit parent, detects cycles, deduplicates `(kind, ID)` and emits a deterministic
dependency-first DMLL v1 union. Sorted unique roots are visited in ID order;
dependencies retain their packed-record order. Zero roots emits the canonical
empty stream. No Python traversal or SQLite index participates.

`dml_export_options` supplies up to 256 roots, up to 256 selections and
`reachable_only`. Each `dml_export_selection` has an explicit local head/tag
kind, name and nullable `expected` ID. A NULL expectation selects that ref's
current ID and adds it to the root set; a present expectation requires exact
value equality without adding a root. All expectations are checked before
selected-object reads. Selection and traversal share the supplied snapshot, so
later ref movement is never adopted. Supplied and selected roots are sorted and
deduplicated together, with at most 256 distinct results.

With `reachable_only`, every selected root MUST be reachable through commit
parent edges from live local heads or tags **in that same snapshot**. Index refs,
tracking refs, receipts and ordinary GC retention do not authorize recovery.
A root without this authorization returns `not_found`; a missing dependency,
cycle or damaged live-selected closure is an integrity failure. Explicit trusted
local root export does not require a live ref.

Scratch is a newly created owner-only `.dml-export-*` directory beneath the
trusted `scratch_parent` (NULL selects the system temporary directory), containing
only a no-lock LMDB `index` file. The index uses the existing fixed ceiling:
8 GiB on 64-bit POSIX, 256 MiB on Windows/32-bit, with no growth or fallback.
Typed visit state, pending DFS frames, dependency entries and output ordering
are disk-backed. Bounds are 16,777,216 visited records and dependency entries,
16 MiB per packed record, 1 TiB encoded stream and 64-KiB copy/hash blocks.
Map capacity or available disk may reject smaller graphs.

Success fsyncs the complete file and its POSIX parent directory where supported,
then copies roots, frame count, total bytes and whole-stream SHA-256 into inline
`dml_export_result` storage. The result borrows nothing, survives transaction/repository closure and needs no destroy operation.
`out` MUST start zero-initialized and must not alias inputs, repository state or
errors; failure leaves it unchanged. Existing output is never replaced. Every
failure closes handles and removes only service-owned output/scratch; cleanup
failure is reported separately without replacing the primary error. Neither
success nor rejection poisons or ends the reader. Process death can leave scratch
for [external administration](incremental-sync.md#inspection-and-recognized-entries).
Windows directory/power-loss durability is not guaranteed.

This service returns `dml_service_code`, preserving a low-level cause and
secondary cleanup diagnostics in `dml_service_error`. A present selected ref with
an unequal expectation returns `conflict` with `invalid_state` cause; an absent
selected ref returns `not_found`. Allocation/map/filesystem failures return
`resource_error` with their exact cause. The raw-status import and record-export
APIs below retain their existing error contracts.

### Native incremental inventory and receipt isolation

[Native manifests](manifest.md) owns DMLM, complete typed split/assembly,
per-root/union capture and `dml_manifest_inventory()`. These services stage
immutable external files without repository metadata or temporary-repository
import/recapture. The record-local primitive below remains independently public.

`dml_txn_export_record_file()` exports one canonical 24-byte frame header plus
exact packed bytes, **not** a complete DMLL stream. It requires a caller-owned
read transaction, an immutable datum/node/DAG/tree/commit type, ID and fresh
trusted output path. It MUST validate the record's encoding/type/key ID and
16-MiB packed-record bound before copying. It MUST NOT read dependencies or
certify a closure: a small record referencing a missing or oversized child can
be exported, while complete native import still rejects an invalid closure.

The output is exclusive; existing files MUST NOT be replaced. Failure removes
only a file created by that call, does not poison the reader, and leaves the
transaction active. A concurrent GC writer cannot change that read snapshot.
Successful close is not fsync durability or transfer completion. The application
owns strong-hash/size verification and durable immutable staging. Complete source
capture uses the [native snapshot exporter](#native-bounded-snapshot-export).
Native storage has no inventory/progress table, thin importer or additional GC
root. Tracking receive uses complete DMLL without receipts.
Local `refs/index/*` names are excluded from sync inventories and transfer
publication. Their explicitly selected commit/object closures use ordinary DMLL
records, without transporting index names or creating receiver index refs.
DMLP v1 complete descriptors select heads/tags and bind guarded force intent.
Every other development version is malformed metadata, not a migrated
acknowledgment. Lookup/import and collection reject them, while integrity checks
report invalid entries, as specified by
[receipt metadata](repository.md#push-receipt-metadata).

### DMLL v1 format and limits

This is the sole accepted grammar. The former 32-byte single-root header and
version 2 reject; there is no compatibility reader. All integers are unsigned
little-endian; IDs are 16 raw bytes, not hex. The fixed header is 24 bytes:

| Header offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `DMLL` |
| 4 | 4 | Version `1` |
| 8 | 4 | Root count, 0–256 |
| 12 | 4 | Reserved, MUST be zero |
| 16 | 8 | Frame count |
| 24 | `16 * root_count` | Strictly sorted unique raw commit IDs |

Every listed root MUST exist as a commit frame. Frames form one deduplicated
dependency-first union; every frame MUST be reachable from a listed root.
Roots need not be final or independent of each other. Zero roots requires zero
frames and exact EOF; nonzero roots require nonzero frames. Single-ref APIs
require exactly one root. Batch APIs require all unique put targets as roots;
zero roots is valid only for a delete-only operation.

Exactly the declared number of frames follow the roots:

| Frame offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 2 | Record type: `2` datum, `3` node, `4` DAG, `5` tree, `6` commit |
| 2 | 2 | Reserved, MUST be zero |
| 4 | 4 | Packed-record byte length |
| 8 | 16 | Object ID |
| 24 | As declared | Complete packed record, including envelope |

Typed identity, record uniqueness, complete all-parent closure, dependency-first
order, all roots, no extras and totals MUST be validated independently of hashes.
No padding or trailing data is accepted. Limits are **16,777,216 frames**, **16 MiB per
packed record**, and **1 TiB total encoded bytes**, including headers. Scratch,
repository capacity and disk availability may reject smaller inputs. Reopening
with a larger explicit map does not relax a saved expectation. Content IDs do
not authenticate origin.

## Failures

| Condition | Status |
| --- | --- |
| Null required argument, invalid name or empty record-export path | `invalid_argument` |
| Active repository transaction on import/apply, write transaction on record export, occupied staging head, stale guard or non-fast-forward head | `invalid_state` |
| Wrong stream magic/version or nonzero frame reserved field | `invalid_header` |
| Truncation, invalid length/count, encoded limit or trailing bytes | `invalid_bounds` |
| Unsupported type or packed/frame type mismatch | `invalid_kind` |
| Incorrect frame ID, malformed ref or damaged required old closure | `integrity_error` |
| Duplicate, missing, misordered or unrelated frame; missing/non-commit root | `invalid_payload` |
| Missing typed export row or tracking row | `not_found` |
| Filesystem failure or existing output/scratch path | `storage_error` |

Codec and storage failures otherwise preserve their status, including `map_full`.
Apart from specified ordering, callers MUST NOT rely on precedence when several
checks fail. File import errors preserve the root-ID output and committed state.

## Informative example

The [C provenance example](../../examples/provenance_handoff.c) uses a
[caller-side assembler](../../examples/transfer_stream.h) and native file staging.
The assembler is deliberately small: at most 4,096 typed objects and traversal
depth 256, with in-memory metadata/recursive record buffers. It is not the
production application's disk-backed bounded capture implementation.

### Record a result without publishing to `main`

A worker reads an exact staged request, dispatches its selected versioned
operation, writes a `lineage-v1` result commit, and creates `result-pin` in the
same transaction. The result DAG contains an I64 `output` root and STRING
`implementation` binding. The result's sole parent is the request. An occupied
pin rejects the transaction. This is an application convention, not a native
execution API, correctness attestation or captured source code.

### Return and publish the recorded result

The worker assembles the exact pinned result's complete DMLL closure. The source
atomically stages it under `returned`, inspects its parent/request, selector,
datum kinds and implementation ID, and compares `main` with the pinned input
snapshot in a write transaction. A stale expectation aborts without dropping
the staged result. Success publishes the inspected result and releases only
refs whose exact targets still match. Nothing moves worker refs implicitly.

### Resume a handoff across processes

[Request, work and publish](../../README.md#three-process-provenance-handoff) run
as separate invocations. Lineage is **result → request → input snapshot**.
The request's `request-v1` DAG contains STRING bindings `input-entry`,
`input-binding` and root `operation`. The requester pins it as `request-pin`
before assembly. Worker operations are `example.add-one@1` and
`example.subtract-one@1`. Publication checks the independent request pin and
input-tip expectation without recomputing the result. The worker can separately
release `incoming` only at the pinned result's exact request parent; `result-pin`
continues retaining the entire lineage through collection.

#### Inspect a committed checkpoint

`inspect source SOURCE` and `inspect worker WORKER` report refs and request
fields in one read transaction, without files, execution or repository writes.
Source inspection reports pinned request/staged result readiness; publication
still rechecks in its own transaction. Worker inspection follows the result's
request parent even after `incoming` is released, and rejects an unrelated
resolved `incoming`. A missing/unresolvable ref is reported as not found.
Inspection is neither a filesystem read-only open nor an integrity/correctness
scan or prediction of future execution/publication success.

See [transfer.h](../../include/dml/transfer.h),
[transfer_file.c](../../src/transfer_file.c), and [local apply](../../src/transfer.c).

# Native packed CAS

## Authority boundary

This document owns [`dml/cas.h`](../../include/dml/cas.h): DMLK v1, verified
index caches, packed metadata, source validation, native publication planning,
receipt/ref administration, online repack and guarded GC. [Saved operations](operation.md) own
the unified intent and lifecycle envelope; [synchronization](sync.md) owns the
action/event machine and clean-close outcomes. [Remote adapters](remote-adapters.md)
own transport and permissions. Repository-mode DMLM/pieces remain separate
[native manifest services](manifest.md), not a CAS compatibility reader.

<a id="standalone-dmlk-v1-codec"></a>

## DMLK v1 codec

`dml_cas_pack_build`, `dml_cas_pack_validate` and
`dml_cas_pack_index_open/next/close` operate on local files. Inputs, outputs,
handle and error storage must be disjoint. Outputs start zero/NULL and remain
unchanged on failure. Returned buffers are freed with `dml_buffer_free`.

Build consumes one dependency-first [DMLF v1](transfer.md) containing at least
one frame. It exclusively creates one output and flushes/fsyncs it before
success, preserving the source and removing only owned output on failure.
Small-record decoded frame totals are at most 16 MiB per pack. A packed record
at least 1 MiB is a singleton chunk and singleton pack, stored raw. Multi-frame
chunks are at most 256 KiB decoded; a singleton can reach 16 MiB + 24 bytes.

All integers are unsigned little-endian. There is no padding:

| Structure | Fields in order |
| --- | --- |
| File header, 12 bytes | `DMLK`, uint32 version 1, uint32 flags 0 |
| Chunk header, 12 bytes | uint32 stored length, uint32 raw length, uint32 codec |
| Index header, 12 bytes | uint32 codec, uint32 stored length, uint32 entry count |
| Decoded index entry, 36 bytes | uint16 type, uint16 reserved 0, ID (16 bytes), uint64 chunk-header offset, uint32 decoded frame offset, uint32 full frame length |
| Footer, 32 bytes | `DMLK`, uint32 version 1, uint64 index offset, uint64 index bytes, uint32 records, uint32 chunks |

Codec 0 is raw with equal stored/decoded lengths. Codec 1 is exactly one RFC 1950
zlib stream, strictly shorter than the decoded bytes. Dictionaries, gzip,
raw DEFLATE, concatenated streams, trailing input, wrong Adler-32, absent EOF and
wrong output length reject while decoding. Build attempts level-6 compression
for ordinary chunks and the index; interoperability, not compressor bitstream
equality, is required.

A file is over 56 bytes and at most 2 GiB; records are 1..16,777,216 and chunks
1..records. The exact tail includes index header, stored index and footer:
`index_bytes = size - index_offset`, at most 64 MiB. The decoded index is exactly
`36 * records`, also at most 64 MiB. Arithmetic is checked before multiplication,
allocation or seeking. `dml_cas_pack_info` contains whole-file SHA-256, exact-tail
SHA-256, size, index offset, records and chunks.

Full validation requires nonzero chunks and checks both hashes, native record
identities, every frame boundary and dependency-first order for edges internal
to the pack. External edges are allowed; a valid pack is not necessarily a
complete closure. Duplicate typed IDs, omissions, overlap, chunk crossings and
header/footer aliases reject. Index rows sort by numeric `(type,raw ID)`.
Index-open verifies descriptor-bound tail size/SHA, footer and index syntax;
`chunks=0` means unknown only for index-open. A verified tail does **not** prove
remote body presence or integrity. Iteration copies rows and advances position
only when a row exists; EOF leaves the row unchanged. No mmap page survives a
call; close accepts NULL.

Private miniz has bounded explicit stream allocators, static symbols, no system
zlib/miniz dependency and no exported vendor symbols. [Vendor provenance](../../vendor/README.md#miniz)
owns the pin, integration patch, hashes and MIT notice.

<a id="verified-index-cache"></a>

## Bounds, scratch and cache

All record membership, ordering and graph indexes use private ephemeral LMDB,
not repository rows or SQLite. The fixed map is 8 GiB on 64-bit POSIX and 256 MiB
on Windows/32-bit, with no growth or RAM fallback. Entries, graph edges and
continuations are each bounded to 16,777,216. Aggregate frame/operation artifacts
and GC listed bytes are bounded to 1 TiB. Heap payload work uses one record
frame and one chunk/compressor state; index decode streams in 64-KiB blocks.
OS page cache, map reservation, spill-ID metadata and temporary disk are distinct
from heap bounds. `import_map_size` is separate and at least 1 MiB.

Native cache files are exact tails at
`<repository>/.dml-pack-cache/<whole-sha256>.idx`, or a trusted runtime
`pack_cache` override. Every hit verifies size, descriptor SHA, footer and index
syntax. Missing/corrupt bytes are a miss, never authority. A miss fetches the
exact inclusive tail range; native verification precedes exclusive temporary
creation, fsync and atomic replacement. Cache-write errors are reported.
Read-only tip, lookup, receipt and ref-list operations do not consult or create
cache files. [Compaction](repository.md#explicit-compaction) neither copies nor
removes the cache and rejects direct, nested or resolved-alias destinations.

<a id="metadata-and-snapshot-identity"></a>

## Metadata and copied snapshots

Only `metadata.json` and `packs/[0-9a-f]{64}` are recognized remote keys. The
pack key is the SHA-256 of the entire immutable file. Old families are foreign
and block GC; no old-layout reader or migration exists.

Metadata is exact canonical sorted-key ASCII JSON, at most 1 MiB:

```json
{"heads":{},"packs":{},"profile":"dml-cas-packed-v1","receipts":{},"tags":{},"version":1}
```

All maps remain present when empty. The sole optional field is
`receipt_ttl_seconds`: absent/null disables TTL; otherwise it is a positive
uint64. Unknown/duplicate fields and Boolean integers reject. Head/tag values
are lowercase hex32 commit IDs, not pointers. Each packs key is lowercase hex64
with exactly `{index_offset,index_sha256,records,size}` and the DMLK bounds above.
There is no separate fixed pack-count allowance: exact encoded capacity decides.

Receipts are exactly `{created_at:uint64,intent:<complete push intent with local:null>}`.
The map key equals the operation ID and its target equals the snapshot target.
Packed receipts require null stream/manifest digests and `pointers:[]`.

Present metadata requires its original quoted printable ASCII ETag, 2..256
bytes. Absent metadata plus absent ETag produces the empty packed snapshot;
malformed existing metadata never means empty. Snapshots copy metadata, ETag
and target. `dml_cas_snapshot_pack_count/pack` enumerate copied descriptors in
SHA order with `chunks=0`; NULL count is zero, NULL snapshot access is invalid,
and out-of-range indices are `invalid_bounds`.

`dml_cas_snapshot_validate(snapshot,deep,fetch,context,scratch_parent,map_size,error)`
checks all bound indexes and head/tag root membership. Deep mode independently
fetches every catalogued body and validates complete all-parent head/tag closure
through native scratch import. Receipts are never live roots. No repository or
scratch transaction spans a transport callback.

## Source-backed prepare

`dml_cas_source_validate(txn,roots,root_count,scratch_parent,error)` uses one
caller-owned live READ transaction. Roots are 0..256 unique commit IDs; zero is
a no-op after validating the transaction and operands. Checked typed traversal
validates every parent and dependency using bounded private scratch. It never
ends the caller transaction, mutates state, captures DMLL/manifests or creates a
hidden ref. Non-READ handles reject with `core_error/invalid_state`.

CLI/porcelain prepare reads selected tips, pinned remote definition, all tracking
guards and source closures in that same READ snapshot. Its saved intent captures
a nonnull source repository/path identity, not a transfer manifest. Exact
historical receipt recovery remains independent of source/payload existence.

<a id="bounded-root-and-closure-planning"></a>
<a id="publication-lifetime-and-ordering"></a>

## Native publication and transport callbacks

The exact callback shapes are:

- `fetch(context,sha256,size,ranged,start,end,destination,error)`: full size is
  always the whole-pack size; full reads have `ranged=false,start=end=0`.
  The host creates and completely closes the fresh destination. Native code
  verifies actual bytes, descriptor hashes and structure.
- `available(context,packs,count,flags,error)`: 1..256 exact size/whole-SHA HEAD
  assertions. A mismatching object is damage, not absence.
- `put(context,pack,path,created,error)`: one conditional immutable upload.
  `created=true` requires no GET/HEAD; `created=false` requires exactly one
  native-requested size/SHA availability check.

`dml_cas_publication_open` copies snapshot/intent/options and borrows an optional
repository. Exact receipt match/collision precedes ref or payload checks.
Historical success permits `directory=NULL` and opens no source, data directory
or cache. Packed-push operation load and read-only lookup likewise never probe
the captured source: exact historical metadata succeeds with a missing, replaced,
symlinked or unreadable source. After receipt absence, source identity is enforced
before new planning/staging/publication; replaced, symlinked or unreadable sources
reject without fallback or adopting a runtime repository. Only genuine captured-
source path absence plus a complete verified saved plan bypasses attachment.
After valid attachment, an independently proven complete plan may also recover
an unavailable selected source closure; this does not repair or certify intrinsic
source-record health. Post-ACK local tracking still requires exact local identity
and can fail without undoing remote ACK. A data directory names the existing trusted
caller-owned directory containing `plan.json`, `packs` and `downloads` directly.

Prepare checks every semantic guard and local all-parent fast-forward ancestry
before payload work, then loads verified membership indexes and plans native
small-record packs. Same-tip validates source; force is heads-only with an exact
lease; tags are create-only; a batch guard failure is atomic. Preparation does
not run a retained-object HEAD/closure preflight, repair missing old bodies or
re-export the local repository. Duplicate typed IDs used across packs must have
identical native bytes; selection uses the smallest pack SHA deterministically.

`dml_cas_publication_pack_count/pack` expose planned packs in SHA order without
host JSON reconstruction. Pack returns a copied descriptor and an owned path
buffer without a trailing NUL; callers append a private NUL for stage and free
the buffer. Only native-planned unchanged pack/path pairs may be staged. Fresh
staging goes straight to PUT; resumed staging can probe verified saved packs.

Publish requires all planned packs staged/verified, preserves untouched
metadata, applies refs + receipt + strict TTL pruning in one bounded candidate,
and makes **one original-ETag CAS**. Capacity failure precedes CAS. There is no
post-candidate closure scan, guard adoption or same-attempt retry. Attempt hooks
precede possible immutable PUT and metadata CAS; only metadata publication
persists saved ref-publication uncertainty. Replies remain provisional until
clean close/EOF/zero exit and native `FINISH`.

### Saved pack plans and explicit resume

[Closed caller-state grammar](admin.md#caller-state-classification) validates
canonical `dml-packed-plan-v1` files up to 1 MiB, exact intent/action binding,
sorted unique descriptors and every present pack. Missing planned files remain
resumable. Structural, intent, descriptor or payload-byte alterations reject
before replacement or new payload work.

`metadata_sha256` is a **freshness trigger**, not a keyed/tamper-proof seal against
metadata-hash-only edits. A mismatch preserves every original ref guard and
requires full selected all-parent closure and fast-forward proof against current
catalogue plus verified saved packs. An attached source is revalidated/replanned
against current membership so changed catalogues cannot lose dependencies.
Without source, reuse requires complete closures and ancestry still provable
from those verified inputs. Only successful revalidation permits atomic plan
rebinding. Exact historical lookup bypasses all payload work. Receipt absence
alone is not proof of failed publication; an explicit new attempt may adopt a
current ETag only with the original semantic guards unchanged.

<a id="metadata-only-receipt-and-ref-administration"></a>

## Receipts and metadata-only administration

Receipt inspection keeps `dml-push-receipt-v1` with exact fields
`profile,operation_id,created_at,updates,updates_sha256,roots,stream_sha256,token`.
Packed `stream_sha256` is null; the updates digest is `dml_ref_updates_digest`.
The token is lowercase hex of exact canonical stored `{created_at,intent}` bytes,
with the existing 512-KiB token bound. Lists retain the 10-MiB complete-envelope
bound. Exact lookup projects only `local:null`, ignores creation time and reads
no current objects, repository or cache—even after ref deletion/object GC.

Receipts retain **zero packs/objects**. Pruning uses exact tokens or inclusive
`created_at <= cutoff`; publication/GC TTL is strict `created_at < now-ttl`, with
underflow-safe arithmetic and publication's newly inserted receipt excluded.
Setting TTL alone expires nothing. Never reuse an operation ID after evidence
pruning: retained receipt evidence bounds the at-most-once guarantee.

Receipt/ref admin plans retain one original ETag. Exact raw-ID head/tag deletion
removes only that row, preserving maps, other refs, receipts and immutable files,
even for dangling refs. Apply makes at most one metadata CAS; finish records
clean-close uncertainty. A post-false-CAS recheck only classifies latest state,
never changes the original plan or retries. Routine admin does no closure,
list/delete-object or cache work.

## Online repack

`dml_cas_repack_open(snapshot,pack_cache,scratch_parent,import_map_size,out,error)`
copies one metadata snapshot, original ETag and paths into an owning
`dml_cas_repack`. It borrows no user repository. NULL cache means session-only
scratch; porcelain supplies its repository's default cache. Zero import capacity
selects 64 MiB; explicit capacity is at least 1 MiB, without auto-growth.

`dml_cas_repack_apply(plan,fetch,available,attempt,put,metadata_cas,context,error)`
uses the publication callback types and bounded ephemeral LMDB scratch. It
verifies indexes/bodies and exact typed head/tag closure through **all** commit
parents; receipts retain nothing. Duplicate typed IDs used from multiple packs
must have byte-identical records; lookup selects the lowest pack SHA, and new
output emits each typed ID once in dependency-first order.

An all-live pack stays byte-for-byte if decoded frames total at least 8 MiB,
or if it is a clean singleton whose packed record is at least 1 MiB. Other
fragmented/dead-bearing packs contribute only live records to fresh DMLK v1
packs. Fully dead packs leave the catalog without replacement. If the resulting
catalog is unchanged, apply performs zero PUTs and zero metadata CAS calls.

Fresh packs use conditional PUT: created=true is the checksum assertion and
needs no HEAD/GET; created=false requires exactly one size/SHA HEAD. A changed
catalog makes **one original-ETag packs-map-only CAS**, preserving heads, tags,
receipts and optional TTL verbatim. False CAS is terminal conflict; no metadata
refresh or retry occurs. Uploaded packs from a losing CAS are harmless orphans.
There is no delete callback or quiescence operand: old physical packs remain so
readers of old metadata can finish. Later physical reclamation is separate GC.

`dml_cas_repack_inspect(plan,out,error)` copies `dml_cas_repack_info`: uint64
`kept_packs,replaced_packs,new_packs` describe original/final catalog intersection,
removals and additions; bool `attempted,published,unknown,terminal,closed` describe
plan evidence. Counts do not prove remote ACK.
`dml_cas_repack_finish(plan,clean_close,error)` records final transport closure;
failed close after any attempted mutation (immutable PUT or metadata CAS) makes
unknown sticky, including after
a provisional true or false reply. `dml_cas_repack_close(plan)` is NULL-safe and
removes only owned scratch, never cache, user repositories or remote objects.
No repository or scratch transaction spans a callback.

<a id="guarded-gc-planning-and-execution"></a>

## Guarded pack GC

`dml_cas_gc_open(snapshot,deep,scratch_parent,map_size,...)` copies an initialized
snapshot and immutable depth. Default inspection verifies all bound indexes,
root membership, exact catalogued-pack HEAD size/SHA, complete ordered namespace
listing and metadata stability; it does **not** claim complete closure. Deep
inspection independently validates every body and complete head/tag closure.
All catalogued packs are live, even if some contained records are unreachable.
Only recognized packs absent from the catalog are deletion candidates.

Pages have at most 128 rows, keys at most 1024 UTF-8 bytes and continuations at
most 2048 printable nonspace ASCII bytes. Duplicate/out-of-order keys, cycles,
incomplete listings and missing/mis-sized metadata/catalogued packs reject.
Foreign keys are bounded findings: first 128 plus total/truncation flag;
`collectible=false,token=null`. Old `pieces`/`manifests` are foreign too.

Reports have exactly `profile,target,metadata_etag,deep,heads,tags,receipts,live,
unreachable,foreign_count,foreign_keys,foreign_keys_truncated,collectible,token`.
`live`/`unreachable` count pack objects/bytes. Token SHA-256 covers canonical
`{profile,target,metadata_etag,metadata,deep}` followed by ordered canonical
`{key,size}` lines plus LF. Depth is part of the token.

Collect repeats inspection at the same depth, requires exact token and
`quiescent=true`, and compares metadata bytes/ETag before every delete and after
the sweep. Optional TTL pruning makes one original-ETag CAS then fully
reinspects before deletion. Users must remain stopped: checks cannot close a
check/delete race. Only `packs/<hex64>` deletion is accepted by every layer;
metadata and old families are never deletable.

Collection is terminal even on failure. Info and removed-key accessors expose
acknowledged deletions only; the ambiguous last delete is not counted. A clean
result is exactly `{metadata_etag,removed,removed_bytes}`. Failed close, partial
or ambiguous delete requires new inspection; destroy removes owned scratch only.

## Errors and ownership

Unsupported profiles/codecs are `unsupported_profile`; malformed framing is
`protocol_error`; hash-bound damage is `integrity_error`; caller bounds are
`invalid_bounds`; fixed-map/allocation exhaustion is `resource_error` retaining
native `map_full`/`out_of_memory`. Stale ETags are `conflict`; semantic guards and
operation-ID collisions retain `core_error/invalid_state`. First failure wins;
cleanup diagnostics do not replace it. Installed code contains no fault state.

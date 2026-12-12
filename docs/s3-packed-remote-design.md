# Packed CAS Remote Design Specification

Status: Proposed design specification (not yet implemented).

This document defines the replacement packed CAS-store remote architecture for
DML—shared across all `mode: "cas-store"` executable adapters (`dml-remote-s3`
and any third-party `dml-remote-<backend>` plugin such as GCS, Azure Blob, or
R2). Once implemented, the normative behavior will be integrated into the
as-built contracts (`docs/spec/repository.md`, `docs/spec/python.md`,
`docs/spec/remote-adapters.md`, `docs/spec/incremental-sync.md`, and
`docs/spec/cli.md`), replacing the current per-record CAS-store layout outright.

## 1. Goals and Non-Goals

### Goals

- **S3-native request complexity:** Push and fetch perform $O(1)$–$O(\text{new packs})$
  HTTP requests rather than $O(\text{total records})$ `HEAD`/`GET`/`PUT` calls.
- **No per-PUT GET readback:** Rely on S3 server-side `ChecksumSHA256` on
  `PutObject(IfNoneMatch="*")`; probe with a single `HeadObject` only on a
  conditional `created: false` collision.
- **No $O(\text{total repo})$ preflight scans:** Packs are keyed by whole-pack
  SHA-256, so uploading new packs cannot silently repair a missing old pack.
- **Native $O(K)$ delta import:** Insert only the $K$ missing records directly
  into an open LMDB write transaction with dirty-page spilling, without
  re-exporting the $N$ already-local records.
- **Preserve all DML guarantees:** Atomic conditional ref publication, exact
  idempotent receipts (`operation_id`), fast-forward head default, guarded force
  push, create-only tags, atomic multi-ref batches, zero third-party runtime
  dependencies in `daggerml`, thin IO-only `dml-remote-s3`, and least-privilege
  IAM separation between routine sync and GC deletion.
- **Green-field replacement:** Replace the CAS-store layout outright with no
  legacy format coexistence or in-place migration path.

### Non-Goals

- Changing filesystem or restricted-SSH repository-mode sync protocols.
- Eliminating `metadata.json` writer contention with per-ref objects (kept in
  one document so atomic multi-ref batches remain a single conditional PUT).
- Supporting untrusted S3 writers or bucket administrators.

---

## 2. Native C Core Primitive: `dml_txn_import_frames_file`

### 2.1 C Signature (`include/dml/repo.h`)

```c
/* Import 0..16,777,216 dependency-ordered DMLF v1 record frames directly into
 * a caller-owned writable transaction. Each frame's direct references must
 * resolve either to objects already stored in txn or to earlier frames in the
 * same file. Existing byte-identical objects are reused; conflicting stored
 * bytes return DML_INTEGRITY_ERROR. Calls dml_txn_spill_transfer() after each
 * stored record to keep multi-GB imports memory-bounded. Any failure poisons
 * txn; the caller must abort to roll back all writes and spilled pages. */
dml_status dml_txn_import_frames_file(dml_txn *txn, const char *path,
                                      dml_error *error);
```

### 2.2 Python Binding (`python/dml_core.c`)

```python
core.txn_import_frames_file(txn, path) -> None
```

- `txn` MUST be a live writable transaction handle (`core.TXN_WRITE`).
- `path` accepts `str`, `bytes`, or `os.PathLike` using the same filesystem
  encoding conversion as `core.txn_export_record_file`.
- Argument-type errors before calling C raise ordinary Python exceptions and do
  not poison `txn`; C failures raise `core.Error` and poison `txn`.

### 2.3 `DMLF` v1 Input File Format

All integers are unsigned little-endian. A fixed 16-byte header catches
frame-boundary truncation:

| Header offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `DMLF` |
| 4 | 4 | Version `1` |
| 8 | 8 | Frame count (`0 .. 16,777,216`) |

Followed by exactly `frame_count` canonical 24-byte-header record frames (the
exact frame format produced by `dml_txn_export_record_file`):

| Frame offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 2 | Record type: `2` datum, `3` node, `4` DAG, `5` tree, `6` commit |
| 2 | 2 | Reserved, MUST be zero |
| 4 | 4 | Packed record byte length (`DML_HEADER_SIZE .. 16 MiB`) |
| 8 | 16 | Expected 16-byte object ID |
| 24 | `length` | Complete packed native record bytes |

- Total file size MUST NOT exceed **1 TiB** (`1 << 40`).
- Zero frames (`frame_count == 0` with exact EOF) is valid and performs no writes.
- No padding or trailing bytes after the final frame.

### 2.4 Processing and Validation Rules

1. Reject NULL/non-writable/poisoned `txn` (`DML_INVALID_STATE`, does not touch
   other transactions) or NULL/empty `path` (`DML_INVALID_ARGUMENT`, poisons
   `txn` if writable).
2. Allocate one reusable 16-MiB buffer (`DML_OUT_OF_MEMORY` on failure), freed
   on every exit path.
3. Read and validate the 16-byte `DMLF` header.
4. For each frame `0 .. frame_count - 1`:
   - Validate `type` in `DML_REC_DATUM..DML_REC_COMMIT`, `reserved == 0`,
     `DML_HEADER_SIZE <= length <= 16 MiB`, and cumulative byte bound `<= 1 TiB`.
   - Read `length` bytes into the reusable buffer.
   - Compute `dml_object_id_compute(buf, length, &actual, error)`.
   - Verify packed header type == `type` (`DML_INVALID_KIND`) and
     `actual == frame_id` (`DML_INTEGRITY_ERROR`).
   - Call `validate_object_references(txn, type, buf, error)`:
     - Every direct child datum, node, DAG, tree, and parent commit MUST already
       exist in `txn` (either committed prior to `txn` or inserted by an earlier
       frame in `txn`).
     - A `NODE_ERROR` MUST reference a `DATUM_ERROR` (`DML_INVALID_KIND`).
   - Call `dml_txn_store_validated_object(txn, type, &actual, ...)`:
     - Uses `MDB_NOOVERWRITE`. If `(type, actual)` already exists in `txn`,
       verifies exact byte equality (`DML_INTEGRITY_ERROR` on mismatch).
   - Call `dml_txn_spill_transfer(txn, error)` so unpublished dirty pages spill
     cleanly during large clones.
5. Verify exact EOF (`fgetc(file) == EOF`; trailing bytes return
   `DML_INVALID_BOUNDS`).
6. On any error after entering the writable check, set `txn->poisoned = 1` and
   close/free resources; caller aborts `txn` to roll back all writes and spilled
   pages atomically.

### 2.5 Error Classification

| Condition | Status |
| --- | --- |
| Non-writable or poisoned `txn` | `invalid_state` |
| NULL or empty `path` | `invalid_argument` |
| Bad magic, version != 1, or nonzero frame reserved field | `invalid_header` |
| Truncation, count > `16,777,216`, length out of range, > 1 TiB, trailing bytes | `invalid_bounds` |
| Unsupported type, frame/packed type mismatch, or non-ERROR datum on `NODE_ERROR` | `invalid_kind` |
| Frame ID mismatch, duplicate conflicting bytes, or missing/invalid reference | `integrity_error` / `not_found` |
| Open/read failure | `storage_error` |
| LMDB capacity exhausted | `map_full` |

---

## 3. S3 Object Layout and `metadata.json`

### 3.1 Key Space (`s3://<bucket>/<prefix>/`)

Target fields remain `{bucket, prefix, region}` with identical validation rules
(nonempty `prefix` of `1..877` bytes of `/`-separated ASCII names). Only **two**
key shapes are permitted under `<prefix>/`:

```text
s3://<bucket>/<prefix>/
├── metadata.json             # Mutable CAS-guarded catalog (≤ 1 MiB)
└── packs/<64-hex-sha256>     # Immutable self-indexed DMLK v1 packfile (≤ 2 GiB)
```

Any other key under `<prefix>/` is a **foreign key** that blocks GC deletion.

### 3.2 `metadata.json` Schema (`dml-cas-packed-v1`)

Canonical compact sorted-key ASCII JSON, at most **1 MiB** (`1,048,576` bytes):

```json
{
  "heads": {
    "main": "<32-hex commit id>"
  },
  "packs": {
    "<64-hex pack sha256>": {
      "index_offset": 401200,
      "index_sha256": "<64-hex sha256 of bytes [index_offset..size-1]>",
      "records": 1842,
      "size": 412890
    }
  },
  "profile": "dml-cas-packed-v1",
  "receipt_ttl_seconds": null,
  "receipts": {
    "<single_op_id>": {
      "created_at": 1733900000,
      "expected": "<32-hex commit id or null>",
      "force": false,
      "intent_sha256": "<64-hex>",
      "ref": "main",
      "ref_kind": "head",
      "root": "<32-hex commit id>"
    },
    "<batch_op_id>": {
      "batch_count": 2,
      "created_at": 1733900005,
      "intent_sha256": "<64-hex>",
      "result": {
        "heads": {"main": "<32-hex commit id>"},
        "tags": {"v1": "<32-hex commit id>"}
      },
      "updates_sha256": "<64-hex>"
    }
  },
  "tags": {
    "v1": "<32-hex commit id>"
  },
  "version": 1
}
```

#### Field Rules

- `profile`: MUST be `"dml-cas-packed-v1"`.
- `version`: MUST be integer `1`.
- `heads`, `tags`: maps of valid ASCII ref names to 32-lowercase-hex commit IDs.
  Both empty maps (`{}`) MUST be preserved when their last entry is removed.
- `packs`: map of 64-lowercase-hex whole-pack SHA-256 keys to pack descriptors:
  - `size`: integer, `12 + 12 + 32 < size <= 2 GiB` (`OBJECT_MAX`).
  - `index_offset`: integer, `12 < index_offset < size - 32`.
  - `index_sha256`: 64-lowercase-hex SHA-256 of the exact byte slice
    `[index_offset, size - 1]` (index header + index payload + 32-byte footer).
  - `records`: integer, `1 <= records <= 16,777,216`.
- `receipts`: map of valid ASCII `operation_id` names to either a single-ref
  receipt or a batch receipt:
  - Single-ref fields: `created_at` (uint64 epoch seconds), `expected` (32-hex or
    `null`), `force` (bool; MUST be `false` when `ref_kind == "tag"` or
    `expected is None`), `intent_sha256` (64-hex), `ref` (ASCII name), `ref_kind`
    (`"head"` or `"tag"`), `root` (32-hex).
  - Batch fields: `batch_count` (int `1..256`), `created_at` (uint64),
    `intent_sha256` (64-hex), `result` (`{"heads": {...}, "tags": {...}}`),
    `updates_sha256` (64-hex, identical to `_atomic_sync.descriptor_hash`).
  - **Retention:** Receipts are historical acknowledgments only; they do **not**
    retain packs against repack or GC (matching native LMDB repositories).
    `lookup()` reads only `metadata.json` and succeeds even after objects are
    collected.
- `receipt_ttl_seconds`: optional (`null` or omitted disables TTL; otherwise
  positive uint64). Expired receipts (`created_at < now - ttl`, excluding the
  newly written receipt) are pruned atomically during metadata CAS publication.
- **Capacity:** Inline `packs` (~160 B/pack) fits ~5,500+ packs inside 1 MiB.
  Exceeding `1 MiB` rejects cleanly with `invalid_bounds` before sending
  `cas_metadata`; operators run online `repack` or prune old receipts.

---

## 4. Packfile Binary Format (`DMLK` v1)

Every object at `packs/<64-hex-sha256>` is an immutable `DMLK` v1 file whose S3
key equals the SHA-256 digest of the **entire** file from byte `0` to `size - 1`.
All multi-byte integers are unsigned little-endian.

```text
+-------------------------------------------------------------------+
| File Header (12 bytes)                                            |
+-------------------------------------------------------------------+
| Chunk 0 .. Chunk M-1   (M >= 1, sequential)                       |
+-------------------------------------------------------------------+
| Index Header (12 bytes) + Index Payload                           |  <-- index_offset
+-------------------------------------------------------------------+
| File Footer (32 bytes)                                            |  <-- size - 32
+-------------------------------------------------------------------+
```

### 4.1 File Header (12 bytes)

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `DMLK` |
| 4 | 4 | Version `1` |
| 8 | 4 | Flags (`0`, reserved) |

### 4.2 Chunks (`1 .. M` chunks)

Each chunk starts with a 12-byte header followed by `stored_len` bytes:

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | `stored_len` (bytes of chunk payload on wire/disk; `1 <= stored_len`) |
| 4 | 4 | `raw_len` (uncompressed bytes; `24 < raw_len <= 16 MiB + 24` for singleton, or `<= 256 KiB` for multi-record) |
| 8 | 4 | `codec`: `0` = raw, `1` = stdlib `zlib` (`RFC 1950`) |

Decompressing a chunk MUST produce **exactly** `raw_len` bytes consisting of one
or more concatenated canonical 24-byte-header DMLL frames (`[2B type][2B 0][4B rec_len][16B id][<rec_len>B packed record]`), with zero trailing bytes.

- **Compression rule:** When flushing a chunk, compress with `zlib.compress(raw, level=6)`
  only if `raw_len < 1 MiB` (large singleton records ≥ 1 MiB may skip compression
  or attempt it only for non-`BYTES` datums). Store `codec = 1` **only** if
  `len(compressed) < raw_len`; otherwise store `codec = 0` (`stored_len == raw_len`).
- **Decompression safety:** Readers MUST cap decompressed output at `raw_len`
  bytes (`zlib.decompressobj().decompress(data, raw_len)` + verify `eof` and no
  unconsumed tail), preventing zip-bomb memory amplification.
- **Dependency-first invariant:** Within a pack, frames across chunks MUST appear
  in dependency-first order: if record B directly references record A and both
  live in the same pack, A MUST precede B. No duplicate `(type, id)` may appear
  in the same pack.

### 4.3 Index Section (starting at `index_offset`)

Index Header (12 bytes):

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | `codec`: `0` = raw, `1` = `zlib` |
| 4 | 4 | `stored_len` (bytes of index payload; MUST equal `index_bytes - 12 - 32`) |
| 8 | 4 | `entry_count` (MUST equal `footer.record_count`, `>= 1`) |

Index Payload decompresses to exactly `entry_count * 36` bytes, sorted **strictly
ascending** by `(type, object_id)` (no duplicates):

| Entry offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 2 | `type` (`2..6`) |
| 2 | 2 | `reserved` (`0`) |
| 4 | 16 | `object_id` (raw 16 bytes) |
| 20 | 8 | `chunk_offset` (byte offset of chunk header from byte 0 of pack) |
| 28 | 4 | `offset_in_chunk` (byte offset of frame within uncompressed chunk) |
| 32 | 4 | `frame_len` (`24 + packed_record_len`) |

### 4.4 File Footer (32 bytes, fixed at `size - 32`)

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `DMLK` |
| 4 | 4 | Version `1` |
| 8 | 8 | `index_offset` |
| 16 | 8 | `index_bytes` (`== size - index_offset`) |
| 24 | 4 | `record_count` (`>= 1`) |
| 28 | 4 | `chunk_count` (`>= 1`) |

### 4.5 Pack Sizing Policy

| Constant | Value | Rationale |
| --- | --- | --- |
| `CHUNK_TARGET_BYTES` | `256 KiB` | Strong zlib ratio across small records with bounded 256 KiB decompression buffers |
| `LARGE_RECORD_MIN` | `1 MiB` | Records `>= 1 MiB` go into their own 1-record, 1-chunk pack so `repack` never copies large blobs |
| `PACK_TARGET_BYTES` | `16 MiB` | Uncompressed small-record cap per pack; balances low request count with fast incremental fetch and resumable pauses |
| `INDEX_MAX_BYTES` | `64 MiB` | Hard upper bound on a single Range-GET index tail |

Empty packs (`record_count == 0`) are forbidden.

---

## 5. Executable Adapter Protocol & `dml-remote-s3`

Keep `protocol: "dml-remote-adapter-v1"` and `mode: "cas-store"` with minimal,
clean extensions in `python/daggerml/remote_adapter.py` and
`adapters/dml-remote-s3/dml_remote_s3.py`:

### 5.1 Capabilities

```json
{
  "protocol": "dml-remote-adapter-v1",
  "mode": "cas-store",
  "identity": "<64-hex sha256 of canonical target>",
  "checksum": "sha256",
  "limits": {
    "object_max": 2147483648,
    "metadata_max": 1048576,
    "batch_max": 256
  },
  "features": ["head_batch", "get_range", "list_page", "delete_object"]
}
```

- The driver requires `"get_range"` in `features` for packed CAS stores (rejects
  missing feature with `unsupported_profile`).
- Any `cas-store` adapter (`dml-remote-s3` or third-party `PluginRemote`
  adapters) implements only this thin IO contract; backends without native
  SHA-256 on `HEAD` (such as GCS) MAY store the `put_immutable`-verified SHA-256
  in immutable object metadata and return it on `head`.

### 5.2 Wire Operations (`cas-store` mode)

| Op | Request fields | `ok` reply | Adapter (`dml-remote-s3`) behavior |
| --- | --- | --- | --- |
| `head` | `key` | `{exists:false}` or `{exists:true,size,sha256}` | `HeadObject(ChecksumMode="ENABLED")`; accepts 404 `NoSuchKey`/`404` as absent |
| `head_batch` | `keys` (`1..256`) | ordered list of `head` replies | `ThreadPoolExecutor(max_workers=head_workers)` (`1..32`, default `8`) |
| `get` | `key`, optional `range:[start,end]` | `{size,sha256}` then `size` raw bytes | Without `range`: `GetObject` (expects `200`, no `ContentRange`); `sha256` is full-object SHA-256. With `range`: inclusive `[start, end]` (`0 <= start <= end`, `end - start + 1 <= object_max`), `GetObject(Range="bytes=start-end")`, expects `206` and exact matching `ContentRange: bytes start-end/<total>`, `size == end - start + 1`; `sha256` is SHA-256 of the returned slice. Disk-spooled before emitting `ok` header so truncated bodies never emit partial frames. |
| `put_immutable` | `key,size,sha256` then `size` raw bytes | `{created:bool}` | `PutObject(IfNoneMatch="*", ChecksumSHA256=b64(sha256))`, single SDK attempt (`total_max_attempts=1`). `200` → `{created:true}`; unretried `409`/`412` → `{created:false}`. **No post-PUT GET readback.** |
| `get_metadata` | *(none)* | `{exists:false}` or `{exists:true,etag,size}` then raw bytes | `GetObject` on `<prefix>/metadata.json` (`NoSuchKey` → `{exists:false}`) |
| `cas_metadata` | `expected_etag,size` then raw bytes | `{published:bool}` | Single conditional `PutObject` on `<prefix>/metadata.json` (`IfMatch=expected_etag` or `IfNoneMatch="*"` when `expected_etag is null`), `ChecksumSHA256`, single SDK attempt. `200` → `{published:true}`; unretried `409`/`412` (or `404 NoSuchKey` on `IfMatch`) → `{published:false}`; transport/timeout/unclean close → `outcome_unknown`. |
| `list_page` | `continuation,limit` (`1..128`) | `{objects:[{key,size}],continuation}` | `ListObjectsV2(Prefix="<prefix>/", MaxKeys=limit)`; strict ascending UTF-8 order check. |
| `delete_object` | `key` | `null` | **Hard-restricted to `^packs/[0-9a-f]{64}$`** (both client and adapter reject `metadata.json` and any other key before sending to S3). Single `DeleteObject`, expects `204`. |
| `close` | *(none)* | `null` | Closes boto3 client, flushes, exits `0`. |

### 5.3 IAM Policy Boundary

- **Routine sync role:** `s3:GetObject` (and `s3:PutObject` for publishers) on
  `PREFIX/metadata.json` and `PREFIX/packs/*` — **no `s3:DeleteObject`**.
  (`s3:ListBucket` on the bucket is still required by AWS if missing objects
  should return `404 NoSuchKey` instead of `403`.)
- **Separate GC administrator role:** read access + `s3:ListBucket` scoped to
  `PREFIX/` + `s3:DeleteObject` scoped **strictly** to:
  ```json
  {"Effect": "Allow", "Action": "s3:DeleteObject", "Resource": "arn:aws:s3:::BUCKET/PREFIX/packs/*"}
  ```
  Never grant `s3:DeleteObject` on `metadata.json`, `PREFIX/*`, or unrelated prefixes.

---

## 6. Local Pack-Index Cache

Because packs are immutable and `metadata.json` binds each pack's exact
`index_sha256`, cached pack indexes are 100% self-verifying:

- **Storage:** Default per-repository directory `<repo>/.dml-pack-cache/` (excluded
  from LMDB and compaction; never written during read-only operations like
  `lookup` or `tip`). Callers may override with `pack_cache=PATH` /
  `--pack-cache PATH` (replacing `--manifest-cache` / `manifest_cache` in this
  green-field redesign).
- **Entry file:** `<cache>/<pack_sha256>.idx` storing the exact raw tail bytes
  `[index_offset .. size - 1]` (Index Header + Index Payload + 32-byte Footer).
- **Read verification:** On every cache hit, verify:
  1. File size equals `size - index_offset`.
  2. `sha256(file_bytes) == index_sha256` (from `metadata.json`).
  3. Footer matches `DMLK` v1, `index_offset`, `index_bytes`, and `records`.
  If the cached file is missing or fails verification, silently discard it and
  fetch bytes `[index_offset, size - 1]` via `get(key, range=[index_offset, size - 1])`,
  verify `sha256 == index_sha256` + footer/index structure, and atomically
  write `<cache>/<pack_sha256>.idx` via temp-file + `os.replace`.
- **In-session lookup index:** For remotes with many packs, index entries are
  loaded into a disposable disk-backed SQLite database
  (`CREATE TABLE entries (type INTEGER, id BLOB, pack TEXT, PRIMARY KEY (type, id))`
  with `PRAGMA cache_size=-1024; PRAGMA temp_store=FILE`) to bound resident RAM.

---

## 7. Operation Protocols

### 7.1 Saved Sync Intents (`dml-packed-sync-v1` and `dml-packed-batch-v1`)

Packed intents bind **semantic publication identity**, independent of how records
are grouped into packs:

- **Single-ref push intent (`intent.json`):**
  ```json
  {
    "action": "push",
    "expected": "<32-hex or null>",
    "force": false,
    "operation_id": "<operation_id>",
    "profile": "dml-packed-sync-v1",
    "ref": "main",
    "ref_kind": "head",
    "root": "<32-hex>",
    "target": {"backend": "s3", "bucket": "foo", "prefix": "repo", "region": "us-east-1"}
  }
  ```
- **Atomic batch push intent (`intent.json`):**
  ```json
  {
    "action": "push",
    "operation_id": "<operation_id>",
    "profile": "dml-packed-batch-v1",
    "roots": ["<sorted unique 32-hex targets>"],
    "target": {"backend": "s3", "bucket": "foo", "prefix": "repo", "region": "us-east-1"},
    "updates": [{"expected": "...", "kind": "head", "name": "main", "op": "put", "target": "..."}]
  }
  ```
- `intent_sha256 = sha256(canonical_json(intent))` is the exact cryptographic
  retry key stored in `metadata.json`'s `receipts[operation_id]`.
- `seal.json` and porcelain's `porcelain.json`/`porcelain-seal.json` +
  `binding.json` + `attempt.json` + `acknowledged.json` lifecycle markers keep
  their existing sealing, ownership, and cleanup rules.

### 7.2 Push (Single-Ref and Atomic Batch)

1. **`prepare` (offline for heads; capability check for tags/force):**
   - Validates source ref/commit(s) in local LMDB, checks guards (`expected` from
     local tracking ref for heads; `None` for tags; `force=True` requires
     non-null `expected` head).
   - Writes `intent.json`, `seal.json`, and porcelain envelope. (Note: if CLI
     `dml prepare` runs offline and the user may later GC locally before `push`,
     `prepare` pins `root` via no extra ref or copies records only if desired;
     in porcelain, `SyncOperation.resume` binds to the open local `Repository`.)
2. **`resume` — connect & short-circuit:**
   - Writes `attempt.json`.
   - Opens `dml-remote-s3`, checks `capabilities` (`mode == "cas-store"`,
     `"get_range"` in `features`), verifies/writes `binding.json`.
   - Calls `get_metadata()` (1 HTTP GET) → `(etag, state)`.
   - **Receipt check:** if `operation_id` is in `state["receipts"]`:
     - Exact `intent_sha256` match → return historical `root` (or `result`) after
       clean close (0 uploads).
     - Different `intent_sha256` → raise `InvalidStateError` (operation ID collision).
3. **Guards & local fast-forward check (0 extra S3 calls):**
   - Verify every head/tag guard against `state["heads"]` / `state["tags"]`.
   - For every non-force head put with `expected is not None` and
     `expected != target`: walk `target`'s commit parents in the **local LMDB
     repository** (`TXN_READ`) to prove `expected` is an ancestor of `target`.
     Because `target`'s complete parent closure is in local LMDB, failing to
     reach `expected` proves non-fast-forward (`InvalidStateError`) with zero
     remote downloads.
4. **Sync unseen pack indexes:**
   - Load cached indexes for `state["packs"]`; Range-GET any uncached pack's
     tail `[index_offset, size - 1]` and verify `index_sha256`.
5. **Compute delta & build packs:**
   - If `state/plan.json` already exists from a paused attempt (whose
     `state/packs/<sha256>` files are intact), reuse the planned packs!
   - Otherwise, in one local `TXN_READ`, walk the target commit closure(s) in
     dependency-first order, skipping any `(type, id)` already present in the
     remote's pack index table.
   - If 0 records are missing (e.g. pushing a tag for an already-pushed commit,
     same-tip, or delete-only batch), planned pack list is `[]`.
   - Otherwise write the missing records into 1 or more `DMLK` v1 packs in
     `state/packs/<sha256>` (splitting ≥ 1 MiB records into singleton packs and
     small records at `PACK_TARGET_BYTES = 16 MiB`) and write `state/plan.json`.
6. **Upload missing packs:**
   - If resuming a paused plan, probe planned packs with `head_batch` so already
     uploaded packs are skipped.
   - For each remaining pack:
     - If `piece_budget` (now counting packs for packed CAS, or `pack_budget`) is
       reached → raise `PausedError` with `err.operation` retaining `state/`.
     - Call `put_immutable("packs/<sha256>", size, sha256, stream)`.
     - If `created: false` (unretried `409`/`412`), run **1** `head("packs/<sha256>")`
       and verify exact `size` and `sha256`.
     - Write the pack's tail bytes into the local pack-index cache.
7. **Conditional `metadata.json` CAS:**
   - Persist lifecycle `outcome_unknown` on disk before sending `cas_metadata`.
   - Update `state["packs"]`, `state["heads"]`, `state["tags"]`, prune TTL-expired
     receipts (excluding `operation_id`), insert `state["receipts"][operation_id]`,
     and verify `len(encoded(state)) <= 1 MiB`.
   - Send **one** `cas_metadata(expected_etag=etag, data=encoded(state))`.
   - If `published: false`: reread `metadata.json` **once**:
     - Matching `intent_sha256` in `receipts[operation_id]` → return historical
       result.
     - Ref guard now mismatches → raise `InvalidStateError`.
     - Otherwise (concurrent edit to another ref/pack) → raise `ConflictError`.
     - Never automatically issue a second CAS.
8. **Clean close & local tracking update:**
   - Require clean `{op: "close"}` → `{ok: null}`, EOF, exit `0`. Any failure
     after `cas_metadata` reports `OutcomeUnknownError`.
   - Write `acknowledged.json`, set `operation.remote_acknowledged = True`.
   - In one local LMDB `TXN_WRITE`, verify pinned remote definition and advance
     local tracking ref(s) via `txn_tracking_*_advance_expected`. Post-ACK local
     failures raise `ConflictError` while keeping `remote_acknowledged == True`.
   - Delete auto-allocated temp `state/` only on complete success.

### 7.3 Payload-Free `lookup()`

1. Opens `dml-remote-s3`, verifies `capabilities` and `binding.json` (if present).
2. Calls `get_metadata()` (1 HTTP GET).
3. Looks up `state["receipts"].get(operation_id)`:
   - Absent → `NotFoundError` (as of this read; does NOT prove failure).
   - Matching `intent_sha256` → returns historical 16-byte `root` (or batch
     `result` dict) after clean close.
   - Different `intent_sha256` → `InvalidStateError`.
4. Requires neither source repository nor `state/packs/`.

### 7.4 Fetch (Single-Ref and Multi-Ref)

1. Opens `dml-remote-s3`, calls `get_metadata()` (1 HTTP GET), resolves target
   commit ID(s) from `state["heads"]` / `state["tags"]`, verifies explicit
   `commit=` pin if supplied.
2. Syncs any uncached pack indexes (Range-GET verified against `index_sha256`).
   - *Small-pack fast path:* If an uncached pack's total `size <= 256 KiB` and we
     are fetching a ref likely in it, we may fetch the whole pack directly (1 GET
     instead of Range-GET + full GET).
3. **Locate and download only needed packs:**
   - Maintain a work queue initialized with the target commit ID(s).
   - Check each `(type, id)` against local LMDB (`TXN_READ`): if already present
     locally, skip it (LMDB guarantees its entire transitive closure is present).
   - Otherwise, find its `pack_sha256` in the remote pack index table:
     - If not yet downloaded, check budget (`PausedError` if reached), then call
       `get("packs/<pack_sha256>")`, streaming to `state/downloads/<pack_sha256>`
       while computing and verifying whole-file SHA-256 == `pack_sha256` and
       validating the `DMLK` header/footer.
     - Read the record from its chunk (decompressing with `raw_len` cap), check
       packed ID/type, enqueue its direct references (`dml_object_refs`), and
       record it in a local dependency graph for the delta.
   - Repeat until the queue is empty.
4. **Emit `DMLF` v1 delta file & atomic LMDB import:**
   - Close the adapter cleanly (no LMDB write transaction spans network IO).
   - Topologically sort the $K$ missing reachable records (dependency-first) and
     write them to a temporary `DMLF` v1 file (`[16B header][K frames]`).
   - Open **one** `TXN_WRITE` on local LMDB:
     1. Check pinned remote definition (`core.txn_remote_get`) matches
        `(expected_backend, expected_target)`.
     2. Check existing tracking ref(s) match `expected`.
     3. Call `core.txn_import_frames_file(tx, delta_dmlf_path)` (validates every
        frame, resolves dependencies against LMDB + earlier frames, spills dirty
        pages).
     4. Advance tracking ref(s) via `core.txn_tracking_ref_advance_expected` /
        `core.txn_tracking_tag_advance_expected`.
     5. `core.txn_commit(tx)`.

### 7.5 Remote Head/Tag Deletion & Receipt Administration

Unchanged in spirit, simplified by the new schema:
- `delete_head(ref, expected)` / `delete_tag(ref, expected)`: `get_metadata()`,
  verify `state[ns][ref] == expected`, delete entry (preserving `{}`), one
  `cas_metadata(etag, ...)` with single reread on lost CAS. Zero `DeleteObject`
  calls.
- `list_receipts` / `inspect_receipt` / `prune_receipt(op_id, token)` /
  `prune_receipts_older_than(cutoff)` / `set_receipt_ttl(seconds)`: metadata-only
  operations against `state["receipts"]` and `state["receipt_ttl_seconds"]`.
  Prune token is the hex-encoded canonical JSON of `state["receipts"][op_id]`.

### 7.6 Online Repack (`dml repack --remote <name>`)

Repack coalesces fragmented small packs and drops unreachable records **without
requiring quiescence or `s3:DeleteObject` permission**:

1. `get_metadata()` → `(etag, state)`.
2. Sync all pack indexes in `state["packs"]`.
3. Walk reachability from all `state["heads"].values()` and
   `state["tags"].values()` through the pack indexes (downloading only commit,
   tree, DAG, node, and composite datum headers—or the packs being compacted—to
   determine exact live `(type, id)` set).
   - *Note:* Because `packs` are immutable, every pack containing only live
     records and already either `>= PACK_TARGET_BYTES / 2` (8 MiB) or a clean
     singleton `>= 1 MiB` pack is **kept untouched**!
4. Download the remaining fragmented/small packs, extract only their live
   records in dependency-first order, write fresh consolidated ~16 MiB `DMLK` v1
   packs, and upload them with `put_immutable`.
5. Replace only the compacted pack keys in `state["packs"]` with the new pack
   keys and issue **one** `cas_metadata(etag, ...)`.
   - If CAS loses (a concurrent push updated `metadata.json`), abort cleanly with
     `ConflictError`; the newly uploaded packs are harmless unreferenced objects
     reclaimable by GC, and the operator may re-run `repack`.
   - Old replaced packs remain in S3 until explicit GC deletes them, so
     concurrent readers holding the previous `metadata.json` are never broken.

### 7.7 Explicit Quiescent GC (`dml gc --remote <name>`)

Requires `"list_page"` and `"delete_object"` in adapter `features` and a
dedicated GC administrator role:

1. **Inspect (`--inspect`, read-only, zero deletions):**
   - `get_metadata()` → `(etag, state)` (rejects absent `metadata.json` with
     `not_found`).
   - Enumerate `<prefix>/` completely via `list_page` into a disposable SQLite
     index, enforcing strict ascending UTF-8 order and continuation-token
     uniqueness.
   - Classify every key:
     - `metadata.json` → metadata (MUST be present in listing, `0 < size <= 1 MiB`).
     - `packs/<64-hex>` present in `state["packs"]` → **live** (verify listed
       `size == state["packs"][digest]["size"]`; verify `head_batch` reports
       exact `size` and `sha256 == digest`; verify index tail against
       `index_sha256`).
     - `packs/<64-hex>` NOT in `state["packs"]` → **unreachable** deletion
       candidate.
     - Anything else → **foreign key** (sets `collectible = false`, `token = null`).
   - Verify every head and tag root in `state["heads"]` / `state["tags"]` is
     present in the verified live pack indexes. (Optional `--deep` flag downloads
     every live pack and verifies full closure in scratch LMDB for an exhaustive
     cryptographic audit.)
   - Re-check `metadata.json` ETag/body stability.
   - Compute `token = sha256(canonical_json({profile: "dml-cas-gc-v2", target, metadata_etag: etag, metadata: state}) + ordered listing lines)`.
   - Return report with `heads`, `tags`, `receipts`, `live: {count, bytes}`,
     `unreachable: {count, bytes}`, `foreign_count`, `foreign_keys`,
     `collectible`, `token`.
2. **Collect (`--expected <token> --quiescent`):**
   - Re-run inspection; require `collectible == true` and `report.token == expected`.
   - If `receipt_ttl_seconds` expires receipts, publish the pruned `metadata.json`
     via one original-ETag CAS first and re-verify stability.
   - For each unreachable `packs/<64-hex>` in sorted key order:
     - Re-verify `metadata.json` ETag and body match `(etag, state)`.
     - Call `delete_object("packs/<64-hex>")`.
   - Re-verify `metadata.json` ETag and body at completion, require clean adapter
     close, and return `{metadata_etag, removed, removed_bytes}`.
   - Any failure mid-sweep can leave partial deletions; reinspect explicitly.

---

## 8. Concurrency, Crash Safety, and Verification Plan

Per `docs/validation-policy.md`, design invariants should be checked with a
finite Quint/TLC model before modifying runtime code:

### Finite Model Targets (`spec/s3_packed_remote_design.qnt`)

Model two concurrent writers, one online repacker, one reader/fetcher, and one
quiescent GC administrator over a finite S3 store (`metadata.json` + `packs/`):

- **Safety invariants:**
  1. Every ref in `metadata.json` has its complete transitive closure reachable
     across `metadata.json.packs` (no dangling ref, no missing dependency).
  2. Lost CAS never overwrites a concurrent head/tag/pack/receipt update.
  3. An `outcome_unknown` push recovered via `lookup`/`resume` with the same
     `operation_id` publishes at most once and never violates a ref guard.
  4. Online `repack` never removes a pack still needed by any live ref in the
     new `metadata.json`, and never deletes packs from S3 while readers may use
     the old `metadata.json`.
  5. Quiescent GC never deletes any pack referenced by `metadata.json` or
     `metadata.json` itself; ETag drift aborts before deleting.
- **Negative controls:** deliberately break each guard (skip ETag check, delete
  live pack during repack, allow non-FF without force, skip `operation_id`
  collision check) and confirm TLC produces genuine invariant counterexamples.

### Concrete Test Coverage

- **M1 (C core):** native C unit/fault tests + Quint one-C-API replay for
  `dml_txn_import_frames_file` (0 frames, delta resolving against existing LMDB
  objects, cross-frame dependency order, missing dependency, `NODE_ERROR` target
  mismatch, byte-identical reuse, colliding-byte `INTEGRITY_ERROR`, truncation,
  trailing bytes, txn poisoning & rollback, multi-page spill + rollback).
- **M2 (Adapter):** `tests/s3_fixture.py` HTTP `Range` (`206 Partial Content` +
  `Content-Range`) support, `adapters/dml-remote-s3/tests/test_adapter.py`,
  `tests/check_remote_adapter.py` updated for `get_range` and `packs/`-only
  `delete_object`.
- **M3 (Packed engine):** `DMLK` codec unit tests (zlib vs. raw fallback, ≥ 1 MiB
  singleton packs, zip-bomb cap, corrupt footer/index detection, cache
  corruption recovery), single-ref push/fetch/force/tags, atomic multi-ref
  batches, paused push/fetch resume, `OutcomeUnknownError` lookup/resume,
  head/tag deletion, receipt prune/TTL, online repack under concurrent reads,
  and quiescent GC (including foreign keys and ETag drift).
- **M4 (Integration & Gates):** full `nix develop .#quint -c ./scripts/check.sh --quint`,
  `tests/check_packaging.py` (including real SDK S3 loopback and empty
  `Requires-Dist` audit), and updated specs + `walkthrough/`.

---

## 9. Implementation Milestones

| Milestone | Scope | Primary Files |
| --- | --- | --- |
| **M1: Native Delta Import** | `dml_txn_import_frames_file` (`DMLF` v1) + Python `core.txn_import_frames_file` + C/Quint tests + `docs/spec/repository.md` & `docs/spec/python.md` | `include/dml/repo.h`, `src/repo.c`, `python/dml_core.c`, `spec/`, `tests/` |
| **M2: Adapter `get_range` & S3 Updates** | Add `get_range` feature, remove mandatory post-PUT readback, restrict `delete_object` to `packs/<64-hex>`, update `s3_fixture.py` & black-box adapter conformance | `python/daggerml/remote_adapter.py`, `adapters/dml-remote-s3/dml_remote_s3.py`, `tests/s3_fixture.py`, `tests/check_remote_adapter.py` |
| **M3: `DMLK` Pack Codec & Packed CAS Engine** | Quint/TLC design model, `DMLK` v1 pack codec, local index cache, rewrite `_object_store.py` for `dml-cas-packed-v1`, wire push/fetch/batch/repack/GC through `txn_import_frames_file` & CLI/porcelain | `spec/s3_packed_remote_design.qnt`, `python/daggerml/_pack.py`, `python/daggerml/_object_store.py`, `python/daggerml/_incremental_sync.py`, `python/daggerml/_atomic_sync.py`, `python/daggerml/_porcelain_sync.py`, `python/daggerml/cli.py` |
| **M4: Docs, Conformance & Full Gates** | Update `docs/spec/remote-adapters.md`, `docs/spec/incremental-sync.md`, `docs/spec/cli.md`, `walkthrough/`, and pass `scripts/check.sh --quint` + `tests/check_packaging.py` | `docs/spec/*.md`, `tests/run_cas_*.py`, `tests/smoke_*.py`, `tests/check_packaging.py` |

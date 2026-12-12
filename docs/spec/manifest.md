# Native manifests, capture and inventory

## Authority boundary

This document owns canonical DMLM v1, native typed-piece validation, split/assembly,
per-root and union capture, and local native inventory. For DMLL and atomic
receiving transactions, see [commit transfer](transfer.md#dmll-v1-format-and-limits).
For publication, saved state and external staging administration, see
[incremental synchronization](incremental-sync.md).

## Canonical format

DMLM is ASCII and has exactly this grammar:

```text
DMLM 1 ROOT_COUNT RECORD_COUNT TOTAL_BYTES STREAM_SHA256\n
root COMMIT_ID\n
KIND OBJECT_ID FRAME_SHA256 FRAME_BYTES\n
```

Exactly `ROOT_COUNT` root lines precede exactly `RECORD_COUNT` frame rows. Roots
are sorted unique commit IDs; frame rows follow dependency-first stream order,
not digest order. Decimal fields are `0` or a nonzero digit followed by digits,
without signs or leading zeros. Fields have one ASCII space; every line ends in
LF. Extra fields, trailing bytes and other versions reject. IDs have 32 lowercase
hex digits, SHA-256 values 64. Kinds are native immutable record tags 2–6.

`TOTAL_BYTES = 24 + 16*ROOT_COUNT + sum(FRAME_BYTES)`. Bounds are 0–256 roots,
16,777,216 records, 16 MiB per packed record, 1 TiB per stream, 2 GiB per manifest
and 256 bytes per line including LF. Roots are empty if and only if there are
zero records. An empty
union is the delete-only publication representation; host operation validation
MUST NOT treat it as an ordinary empty fetch. A per-root publication pointer has
one root; ref kind is explicit in the operation/pointer, not in DMLM.

## Native API and ownership

The installed [`dml/manifest.h`](../../include/dml/manifest.h) is part of the one
`libdml` archive and is included by `dml/dml.h`.

- `dml_manifest_open` streams and validates the entire file before returning an
  owning handle. An optional expected SHA-256 binds its complete bytes.
  `dml_manifest_get_info` copies roots, counts, sizes and both digests.
  `dml_manifest_next` copies one typed row; exhaustion is repeatable.
  `dml_manifest_close` releases the handle and file. Keep input files unchanged
  while a handle is open; copied results survive handle/repository closure.
- `dml_manifest_validate_reader` applies the same codec to bounded reader input,
  using a bounded read buffer without writing a spool or reopening an
  administered file path.
- `dml_manifest_split` validates DMLL and stages typed frames plus the canonical
  manifest. `dml_manifest_assemble` reconstructs and independently validates the
  declared complete stream into an exclusive fresh output file.
- `dml_manifest_check_piece` checks an actual frame against its requested typed
  row: native kind, exact object ID, packed record validity, exact length and
  SHA-256. `dml_manifest_validate_piece_reader` validates an already-open reader
  and copies its complete typed row. A correct digest MUST NOT conceal a wrong
  typed ID.
- `dml_manifest_capture` uses one caller-owned read snapshot and the
  [native exporter](transfer.md#native-bounded-snapshot-export). It returns the
  union and optionally sorted distinct per-root manifests. Per-root projection
  traverses a native typed disk index, not a temporary repository, receipt or
  import/recapture cycle. Shared records stage once by digest.
- `dml_manifest_union` independently validates source manifests and their full
  streams, then emits a deterministic dependency-first union without opening a
  repository. Zero sources produce the canonical empty union.
- `dml_manifest_inventory` scans a manifest in one caller-owned read snapshot.
  Missing local records remain missing hints. Present local or staged frames
  MUST match the complete typed row before availability is acknowledged.
  Inventory validates individual records, not a thin receiving closure.

Parsing alone does not certify pieces or closure. Split/assembly require unique
records, complete all-parent closure, typed dependency-first order and exact
roots, independently of strong hashes. Receiving publication remains a separate
atomic native operation.

## Resources, errors and staging

Paths are trusted local UTF-8 paths. Staging is an external directory with
immutable `pieces/SHA256` and `manifests/SHA256` files, not repository metadata or
a retention root. Existing names are verified and never replaced. A failed
operation can retain valid completed content, but MUST remove only its owned
temporary files and fresh outputs, never unrelated files or repository data.
Outputs start empty and remain unchanged on failure; output/error/input storage
must be disjoint as documented in the public header.

Native scratch uses private `.dml-manifest-*` directories and bounded ephemeral
LMDB, outside the repository. The fixed map ceiling is 8 GiB on 64-bit POSIX and
256 MiB on Windows/32-bit; there is no automatic growth or SQLite fallback.
Traversal metadata is disk-backed; payload buffers are record-bounded and I/O
blocks are at most 64 KiB. Encoded ceilings and virtual map capacity are not a
constant-RSS promise. Disk/map/allocation failures may reject smaller inputs.
Capture/reconstruction may use multiple complete temporary disk copies.

Services use `dml_service_code` and preserve core causes plus separate cleanup
diagnostics. Malformed identities/closures reject as integrity errors; malformed
complete closures retain the existing `invalid_payload` core cause. An absent
manifest file is `not_found`, while missing declared pieces are integrity damage.
Representation bounds reject as invalid bounds; resource failures retain their
allocation, map or filesystem cause. They never add network statuses to
`dml_status`, end the caller's reader, mutate refs, or span network I/O. File
contents are fsynced before successful installation; POSIX parent directories
are synced where supported. Windows directory/power-loss durability is not
guaranteed. Abrupt process death can leave owned temporary files.

Python's private sync adapters only convert arguments, own transaction/iterator
lifetimes and copy results. Production DMLM parsing/building, split/assembly,
typed-piece checks, native inventory and capture delegate to C. Independent test
codecs remain separate oracles. CAS metadata and saved-operation JSON authority
are separate contracts, not changed by the native manifest boundary.

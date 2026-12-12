# Native CAS metadata and bounded planning

## Authority boundary

This document owns the installed [`dml/cas.h`](../../include/dml/cas.h)
metadata-v1 parser, copied snapshot identity, bounded root plan and read-only
callback-driven closure validation. [Saved-operation identity](operation.md)
owns receipt-intent codecs; [native manifests](manifest.md) owns DMLM and typed
piece validation. [Remote adapters](remote-adapters.md#shared-repository-authority)
owns transport, original-ETag publication and administration;
[incremental sync](incremental-sync.md#explicit-cas-garbage-collection) owns GC.

## Metadata and snapshot identity

`dml_cas_snapshot_open` accepts at most 1 MiB of canonical ASCII JSON with exactly
`profile:"dml-cas-typed-refs-v1"`, `inventory_scope:"typed-sha256"`, `version:1`,
`heads`, `tags` and `receipts`, plus optional positive uint64
`receipt_ttl_seconds`. Unsupported versions, unknown fields and implicit pointer
kinds reject; no historical layout is migrated.

Head and tag maps use native names and exactly
`{ref_kind,root,manifest_sha256,stream_sha256}` pointers. IDs and SHA-256 values
are lowercase hexadecimal with their complete native widths. Each stored receipt
is `{intent,created_at}` with a uint64 timestamp and the complete current push
intent with `local:null`. Its map key equals its operation ID and its target
matches the snapshot's validated target selector, including the explicit backend.

Present metadata requires its original quoted ASCII ETag, 2–256 bytes. Absent
metadata and absent ETag together produce the current empty metadata snapshot.
The owning snapshot copies metadata, target, ETag and typed pointers. Accessors
copy detached buffers or inline pointer values; `dml_buffer_free` releases copied
buffers and `dml_cas_snapshot_close` releases the snapshot. Outputs must start
empty, remain empty on failure and be disjoint from inputs/error storage.

## Bounded root and closure planning

The deterministic root plan includes live heads, tags and every retained
receipt-only pointer. Exact typed pointers are deduplicated. Cross-pointer
identity conflicts for a manifest digest reject at closure validation before
scratch creation or callbacks, not during metadata parsing. This preserves
metadata-only exact deletion of dangling/inconsistent refs without dereferencing
their payloads. More than 256 distinct typed pointers returns
`invalid_bounds`, never a truncated successful report.

`dml_cas_snapshot_validate` fetches distinct manifests and pieces through host
callbacks into fresh service-owned paths. Optional availability probes contain at
most 256 rows, with exact sizes and digests; a durable cache must not conceal
missing remote data. Hosts own credentials, SDK calls and bounded byte transport.
No network/SDK code is linked into libdml and no repository or scratch transaction
spans a callback. Callbacks must not reenter the snapshot or stage/repair remote
objects.

Native validation checks manifest hash, explicit single root and stream identity,
then deduplicates typed piece identities in a private LMDB index. Complete typed
piece checks, dependency-first assembly and native import into a private scratch
repository validate every retained closure, including all commit parents. Hash
agreement alone is not a closure verdict. Validation never mutates a user
repository, publishes metadata or issues PUT/list/delete operations.

Scratch indexes use the native fixed map ceiling: 8 GiB on 64-bit POSIX,
256 MiB on Windows/32-bit, with no automatic growth or SQLite fallback. The
scratch repository's import map size is a separate explicit argument, at least
1 MiB. The distinct-piece plan is bounded to 16,777,216 records and 1 TiB of
aggregate frame bytes. The existing manifest limits also apply: 1 TiB per
stream, 2 GiB manifest, 16 MiB packed record and 64 KiB copy blocks. These are
bounds, not a guarantee that every bounded inventory fits its map or disk.

Failures close native handles and remove only service-owned scratch artifacts;
cleanup diagnostics preserve the first operation failure. Resource errors retain
native causes such as `map_full`, `out_of_memory` and `storage_error`. Test-only
fault injection is not part of the installed library.

## Host workflow boundary

Python's shared object-store endpoint delegates metadata validity, target/receipt
identity, bounded roots and preflight closure planning to this service. Python
still owns transport/cache I/O, expiry decisions, staging, original-ETag
publication and metadata administration. The separate GC inventory remains
host-owned; this service does not implement sweep or GC tokens. Planning never
refreshes the captured publication ETag or retries a mutation.

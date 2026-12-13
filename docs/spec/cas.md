# Native CAS metadata, publication, administration and GC

## Authority boundary

This document owns the installed [`dml/cas.h`](../../include/dml/cas.h)
metadata-v1 parser, copied snapshot/publication identity, bounded root plan,
callback-driven closure validation, immutable staging, original-ETag
publication, metadata-only receipt/ref administration and guarded GC planning,
tokens and execution. [Saved-operation identity](operation.md) owns receipt-intent codecs;
[native manifests](manifest.md) owns DMLM and typed piece validation.
[Remote adapters](remote-adapters.md#shared-repository-authority)
owns transport and permissions;
[incremental sync](incremental-sync.md#explicit-cas-garbage-collection) owns GC
retention, operator quiescence and collection scope.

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

## Publication lifetime and ordering

`dml_cas_publication_open` copies a snapshot, complete canonical push intent,
original ETag, scratch-parent path and import-map size, applies strict optional
receipt expiry at the supplied time and checks complete receipt identity or
original ref guards. The snapshot can then be closed. Single, batch, delete-only and exact historical receipt retries
use the same publication service. `dml_cas_publication_inspect` copies prepared,
historical, attempted, published, unknown and terminal flags (`attempted` includes
immutable PUTs as well as metadata CAS);
`dml_cas_publication_close` releases the plan and its private inventory.

`dml_cas_publication_prepare` validates **every retained published closure before
any PUT** using that already-checked, expiry-projected original snapshot. Fetch and availability-probe
callbacks are mandatory; a verified local cache cannot hide remote absence.
Preparation never repairs a published object.

`dml_cas_publication_stage` accepts one local immutable path, its exact typed row
and the captured union-manifest path. It builds a bounded disk-backed membership
index from the captured union; pieces must match its kind, ID, digest and size.
Only the captured union/per-root manifest digests may be staged. Native byte
validation precedes a fresh availability probe; only absent objects reach the
PUT callback. The host conditionally creates the immutable key and performs an
independent full GET readback. No list/delete permission is required.

`dml_cas_publication_publish` re-evaluates expiry and receipt/guard matching at the
final caller-supplied time without rereading metadata. An exact receipt that has
expired can no longer bypass the original guards. Native validation imports all
remaining old closures before inserting any candidate, then independently checks
candidate per-root closures, the exact captured union, remote availability and
target-specific native batch rules, including all-parent fast-forward ancestry,
exact-lease force, create-only tags and guarded deletion. After complete
old-before-candidate scratch validation, a fresh bounded availability pass checks
the candidate union, per-root manifests and every distinct retained old closure
before metadata CAS. It reuses checked files without payload GETs. The service
constructs updated refs, one complete receipt and TTL pruning under the 1-MiB
metadata limit.
The sole metadata callback receives **the original ETag**, never a newer token.
A false CAS is terminal conflict: there is no metadata refresh, adoption or retry.
Historical success without expiry needs no write.

The mandatory attempt callback runs immediately before each possible PUT/CAS.
For a subprocess transport the actual-write hook reports the attempt after
complete local framing/operand validation. Write callback failure is terminal
sticky uncertainty; the host separately establishes clean close/EOF/exit through
the [native sync outcome boundary](sync.md). A reply alone is not a durable ACK.
A successful immutable staging attempt does not persist the saved operation's
metadata-publication attempt marker, so budget pauses remain resumable; failed
staging write, or failed close after a write, still makes that session unknown.

The staging membership index lives until publication or close and is closed
before final validation. Final old and candidate validators may own two bounded
private inventories concurrently. No LMDB transaction spans any transport
callback. Failures remove only owned scratch and preserve the first diagnostic;
output and aliasing rules are the same as for snapshots. Fault injection remains
test-only.

## Metadata-only receipt and ref administration

`dml_cas_receipt_inspect`, `dml_cas_receipt_list` and
`dml_cas_receipt_lookup` return owned canonical JSON projections with the same
complete descriptor identity as [native receipts](repository.md#push-receipt-metadata).
`dml_cas_receipt_inspect_value` validates and projects one stored receipt without
a snapshot. A token is lowercase hex of the complete canonical stored JSON,
including its creation timestamp, with a 512-KiB encoded ceiling. Listing is
sorted by operation ID and bounds the complete `{"ok":[...]}` envelope to 10 MiB;
no truncated success is returned. Lookup compares the complete target-bound push
intent with `local:null`, ignores only creation time and does not consult current
refs or objects. Absence is `not_found`; an ID collision preserves native
`invalid_state`. Inspection and lookup never expire or repair state. An absent or
pruned receipt is not evidence that publication failed and cannot resolve an
unknown outcome.

`dml_cas_admin_request_validate` and `dml_cas_receipt_lookup_validate` validate
complete local operands and explicit target identity before transport I/O. `dml_cas_admin_open` copies one snapshot's
metadata, original ETag and complete request into an independently owning plan:

- Exact pruning compares the complete validated token, operation ID and target.
- Age pruning removes receipts with `created_at <= cutoff`, inclusively, without
  uint64 addition or subtraction. No matching rows means no mutation callback.
- TTL configuration accepts a positive uint64 duration or explicitly disables
  TTL. It does not expire existing rows; publication's strict TTL expiry and
  GC's separate expiry projection are unchanged.
- Head/tag deletion compares an explicit expected root and removes only that
  typed ref. Dangling or mutually inconsistent pointers remain removable without
  reading a manifest or immutable object. Equal-named refs of the other kind,
  receipts, metadata policy and immutable objects remain untouched.

`dml_cas_admin_apply` invokes the attempt hook and exactly one metadata CAS using
that original ETag. There is no automatic retry, rebase or guard adoption.
`dml_cas_admin_finish` requires the host's clean-close verdict; the shared native
session-outcome reducer makes attempted-write errors or failed closes sticky
unknown, overriding a plausible success or rejection. The copied
`dml_cas_admin_inspect` flags distinguish attempted/published/unknown/closed and
include the planned removal count, which is not evidence of publication. After a definite CAS loss and clean close,
`dml_cas_admin_recheck` may classify one new metadata snapshot: selected absence
is `not_found`, a changed token/root preserves `invalid_state`, and an unchanged
matching value is `conflict`. It never changes the original plan or retries.
`dml_cas_admin_close` frees only owned memory; it neither cancels I/O nor creates
tombstones.

All outputs start empty, remain empty on failure and are detached from their
inputs and source snapshots. Metadata remains bounded to 1 MiB. Administration
uses no repository transaction, closure validation, staging, immutable repair,
list/delete-object callback or GC permission. Pruning releases only the selected
CAS receipt's retained put-root closures; native receipts retain no objects.

## Guarded GC planning and execution

`dml_cas_gc_open` copies an initialized snapshot, scratch parent and explicit
import-map size. An absent original ETag is `not_found`, never an empty store
eligible for collection. The original snapshot may close immediately afterward.
`dml_cas_gc_inspect` performs complete namespace enumeration and validates every
live head/tag/receipt-only all-parent closure through the same native scratch
import used by snapshot validation. Its fetch callback must read the remote
store; a durable cache cannot substitute. No repository or scratch transaction
spans list, fetch, metadata-read, metadata-CAS or deletion callbacks.

The private bounded LMDB inventory indexes immutable key/size/liveness and
continuation-token identities. It uses the fixed scratch-map ceilings above,
without automatic growth. Pages contain at most 128 entries, key strings at most
1024 UTF-8 bytes and continuation strings at most 2048 printable ASCII bytes.
The complete scan is bounded to 16,777,216 entries/pages and 1 TiB of listed
logical bytes. Empty truncated pages, duplicate or out-of-order keys, cycles,
invalid page fields and oversized entries reject. Only exact digest-named
immutable keys and `metadata.json` are recognized. Foreign names are read-only
findings: at most 128 copied names are reported, with a total and truncation flag;
any foreign name makes the report noncollectible and its token null.

The owned canonical `dml-cas-gc-v1` report retains the existing schema. Its exact
SHA-256 token covers canonical target, original metadata ETag/content and every
ordered inventory key/size row. Inspection rereads original metadata after live
closure validation. `dml_cas_gc_report` copies the last completed inspection;
report buffers remain detached after closing the plan.

`dml_cas_gc_request_validate` checks the exact lowercase 64-hex token and explicit
quiescence before I/O. `dml_cas_gc_collect` repeats complete inspection, compares
the exact token and performs ordered one-key deletions only after all guards and
closures pass. Optional TTL projection preserves publication's strict boundary
(`created_at < now - ttl`), distinct from administration's inclusive age cutoff.
If receipts expire, one original-ETag metadata CAS releases their
pins, then a separate complete scan and validation plans the resulting state.
The collector never adopts an unrelated metadata change. Original metadata is
rechecked before each deletion and at completion; quiescence remains mandatory
because those checks cannot close the check/delete race.

A collect call is terminal, including failure. `dml_cas_gc_get_info` copies exact
acknowledged deletion counts/bytes and attempted, unknown, terminal and closed
flags. `dml_cas_gc_removed_key` copies one acknowledged key by index from the disk
inventory, exposing the exact partial subset without a heap-sized key array.
An uncertain last request is not counted. `dml_cas_gc_finish` records final clean
transport closure through the shared outcome reducer; failed closure after any
write makes uncertainty sticky. Failure outputs remain empty, and cleanup never
replaces the primary operation failure. Close frees only owned scratch. Partial
or unknown sweeps require a new inspection and explicit new execution; the old
plan cannot retry. No routine synchronization path invokes this service.

## Host workflow boundary

Python's `_object_store`, CAS paths in `_atomic_sync` and `_sync_driver` delegate
preflight, receipt expiry during push, typed staging and publication to this
service. The transport-neutral sync driver still owns action order, deduplication,
probe bounds and transfer budgets. Python owns bounded transport/cache I/O, SDKs,
credentials and process cleanup, not publication or receipt/ref administration
decisions. `_push_receipts` delegates CAS stored-value projections to the native
service; `_object_store` forwards metadata bytes and callbacks. Explicit GC also
delegates its inventory, expiry projection, exact token/report and guarded sweep
to native code. Python retains report conversion and operator confirmation, not
a second GC policy or SQLite inventory.

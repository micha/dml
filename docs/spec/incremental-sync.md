# Incremental repository sync

## Authority boundary

This document owns the private incremental sync implementation behind the
public [`dml` CLI](cli.md) and [Python synchronization porcelain](python.md#guarded-synchronization-porcelain), typed inventory negotiation, versioned manifest, external staging,
and filesystem/restricted SSH/executable-adapter workflows, including guarded remote head and tag deletion.
[Remote adapters](remote-adapters.md) owns executable discovery, the two-mode
wire protocol, process lifecycle and shared CAS-store validation.
[Native transfer](transfer.md#disk-backed-full-closure-transfer)
owns complete DMLL validation, bounded snapshot/record export and atomic publication;
[repositories](repository.md) owns native objects, retention and GC.
DMLB, whole-stream M1 export APIs and their remote commands are not supported.
There is no format or saved-state migration promise.
The former private `_incremental_s3` embedded-client bridge is test-only, not an
installed alternative to executable S3 adapters.

## Selection, identity and publication

The existing head profile and SSH command token are `dml-incremental-sync-v1`.
Explicit filesystem/restricted-SSH and safely negotiated executable/CAS tag
operations use the separate saved-intent profile `dml-incremental-tags-v1`; the fixed SSH command token is unchanged.
These single-ref profiles select one immutable commit and its **complete typed closure, including all
parents**. Inventory determines which complete record frames need transport;
it is never a closure-validity or publication authority. The final input is
still a complete self-contained DMLL v1 stream, not a native thin import.

Preparation captures an immutable source offline, except for the narrow new
executable-tag negotiation described below; fetch captures the explicitly
selected remote kind/name. Saved state binds the exact original operation across
new-process resume and ambiguous acknowledgments:

- Head and explicit tag state use the sole DMLM **version 1** grammar.
  The tag profile and explicit `ref_kind: "tag"` select tag operations, not a
  manifest variant.
  Full-sync/unsupported state, capabilities, completion scopes and layouts are
  not migrated or reinterpreted. Unsupported capabilities/layouts reject before staging.
- All native push uses **DMLP version 1**, normalizing single and batch operations
  to complete canonical descriptors. The receipt binds every kind, operation,
  destination, expectation, target and exact complete DMLL SHA-256, and records
  caller-supplied UTC epoch seconds. Retry identity ignores only the timestamp;
  exact-token deletion includes it. The sealed application intent additionally
  binds profile, canonical manifest digest and original endpoint.
- Missing-record negotiation works across different selected streams and across
  arbitrary matching native receiver objects, not only earlier transfers.
  Completion files are global within this new profile's external directory.

Head operations publish only the named head and fetch only its guarded tracking
**head**. Explicit tag operations publish only the named create-only tag and fetch
only its guarded tracking **tag**, including rewind/divergence. Fetch never
changes local heads/tags, adopts a tag or invokes head apply. Equal names in both
kinds remain independent. Fresh tag publication requires absence even at the same
ID; only an exact historical kind-bound receipt can recover a previous success.
Complete assembly
rechecks typed identity, strong frame hash, size and stream digest. Native final
import independently checks exact closure, ordering, every parent, existing
byte agreement, destination guard and old published history **before insertion**.
Damaged native old history cannot be repaired by incoming or reused data.
Objects, ref and optional receipt commit atomically in one native write
transaction, without intermediate commits or WRITEMAP. The pinned LMDB spill
adapter and [upgrade-review obligation](transfer.md#dmll-v1-format-and-limits)
are unchanged. No native write transaction spans network I/O.

An explicit retry can acknowledge an exact historical receipt without source,
payload, graph or current-head access. Publication is not automatically retried
after an ambiguous final response. Inspection and [guarded local apply](transfer.md#guarded-local-apply)
are separate offline operations.

## Guarded force push and receipt expiry

A push intent MAY contain `force: true`; normal push omits this field. Force
requires a head and an exact non-absent expected commit ID. It relaxes only
all-parent fast-forward ancestry, not the lease CAS, replaced-tip structural
checks, candidate closure validation, byte agreement, or original-ETag CAS.
Tags reject force. Force and ordinary receipts cannot match one another.

Single-ref receipt inspection exposes `created_at` (uint64 UTC epoch seconds) and `force`.
Batch inspection exposes the timestamp, count, canonical descriptor digest and stream digest.
Explicit age pruning removes timestamps **at or before** the supplied cutoff in
one native write transaction or one original-ETag CAS. Malformed native receipts
abort the whole prune. Lookup does not expire receipts or consult moving refs.
After expiry, absence cannot certify whether an ambiguous publication succeeded.

Automatic receipt expiry is opt-in: native SSH `serve --receipt-ttl DURATION`
and CAS `receipt_ttl_seconds` policy; both default off. Positive durations use
strict `<N>s|m|h|d` syntax. During publication, expired receipts are removed in
the same transaction/CAS as publication, never the new receipt. Expired means
`created_at < now - ttl` (strict; subtraction is guarded). Failed publication
rolls expiry back. CAS collection may atomically release expired pins under the
inspected original ETag, then independently revalidate/replan before sweeping;
inspection alone never expires receipts. Expiry releases historical receipt pins,
not live head/tag pins or native immutable objects.

## Atomic typed batches

The `dml-atomic-sync-v1` profile publishes 1–256 unique `(kind, name)` descriptors
in one operation. Each descriptor has exactly `kind` (`head` or `tag`), `name`,
`op` (`put`, `force_put` or `delete`), `expected` and `target`. IDs are lowercase
32-hex strings; `null` expected means absence. Puts require a target; deletes
require an exact expected ID and null target. Tags are create-only; force puts
require an exact head lease. Equal names in different kinds remain independent.
Duplicate typed destinations reject before capture or mutation.

All guards and replacement-history validation precede object insertion. Normal
head puts require commit-parent ancestry from **that descriptor's target**;
membership under another batch root is not ancestry. One native transaction
commits every ref/object change, one DMLP v1 receipt and optional TTL pruning, or
none. Receipt identity includes the complete canonical sorted descriptors, their
validated digest and whole-stream SHA-256, excluding creation time. Single and
batch operations share the operation-ID namespace and the sole receipt format.
The [native transfer contract](transfer.md) owns exact DMLL/DMLP bytes.

Filesystem, restricted SSH and repository adapters require `atomic_batch` before
state creation/source capture and again during execution. SSH/adapters expose
`select_batch(updates)`, `publish_batch(intent)` and `lookup_batch(intent)`; batch
requests/replies and saved intent/envelope JSON are bounded to 256 KiB. Missing
support rejects without per-ref fallback. One lost reply or failed close is
`outcome_unknown`, never automatic resubmission or local tracking publication.
Metadata-only exact historical lookup does not require current refs or payload.

A batch captures one deduplicated dependency-first DMLL v1 union with the sorted
unique put targets as roots; delete-only batches have zero roots/frames. It uses
the sole [DMLM v1 grammar](#manifest-and-bounded-inventory), also recognized by
local no-follow staging inspection and guarded cleanup.
Batch capture also derives ordinary per-root manifests in a disposable
native repository: live CAS pointers remain independently single-ref selectable.
This costs additional temporary disk IO, not third-party runtime dependencies.

CAS batches validate all retained publication pointers before staging, upload
shared pieces once, validate old/candidate closures natively, and publish every
put/delete plus one batch receipt in **one original-preflight-ETag metadata CAS**.
No conflicting snapshot is adopted and no second CAS is attempted. Unlike native
raw-ID batch deletion and standalone metadata-only CAS deletion, a CAS batch's
unified all-published preflight also requires intact deleted-pointer payloads;
use standalone guarded deletion to release a damaged CAS pointer first. Batch receipts
include the saved batch intent and timestamp; their per-root pointers retain every
put root for later preflight/GC, even after live ref deletion. Delete-only receipts
retain no closure. No routine operation lists/deletes immutable CAS objects.

All-head/tag fetch pins one typed inventory and original local tracking guards,
then selects the complete set or rejects; more than 256 refs rejects without
partial publication. Filesystem/SSH/repository sources export one union. CAS
sources pin ordinary root pointers, download shared pieces once and assemble the
union locally. After clean source close, one definition-guarded native writer
imports objects and compares/advances **all** tracking refs atomically. Empty
fetch still checks the pinned definition through a definition-only native plan,
without a zero-root transfer stream. Missing remote refs do not prune local
tracking. Filesystem resume can reconstruct exact retained batch staging;
SSH/repository adapters require the separate
[reachable recovery capability](#reachable-only-wire-fetch-recovery).

## Explicit native tag identity and compatibility

Tag intents MUST include `ref_kind: "tag"`, the tag profile and an absent expected
value for pushes. Manifest bytes do not encode ref kind: a canonical one-root
manifest may be shared by head and tag pointers to the same commit. Missing or
mixed operation/pointer kind identity, unsupported profiles, obsolete manifest
versions, old tag layouts and altered saved state reject without migration or
tag-as-head fallback. Deduplicating immutable records does
not deduplicate ref names, operation IDs or receipt identity.

Native capabilities explicitly advertise `ref_kinds: ["head", "tag"]`. A tag
client requires that exact support before source selection or remote staging.
Base-only capabilities remain head-only; they never authorize tag requests.
Restricted SSH adds `tip_tag`, `select_tag`, `list_refs` and separately
capability-gated `delete_tag` allowlisted operations. Existing `tip`, `select`, `list_heads`, head deletion and local apply
remain head-only. `list_refs` returns separate `heads` and `tags` maps; typed
selection uses the observed kind/name and exact pinned source ID in one read
snapshot, never an ID-to-name inference. Source integrity, every-parent capture,
native inventory, exact stream/manifest verification, missing-only transfer,
conservative unknown outcomes and explicit recovery rules apply to both kinds.

Executable repository adapters require the explicit exact typed-ref capability
in the [adapter contract](remote-adapters.md#repository-mode); older adapters
remain head-only. Shared CAS orchestration supports tags only under its new exact
[typed metadata boundary](#cas-store-layout-and-integrity-boundary). Generic CAS
IO remains kind-agnostic; it is not a native head-to-tag fallback.

**Executable-tag prepare exception:** after validating all local operands, target,
kind/name and absent-only guard, new executable-tag preparation performs only
capability and bounded read-only metadata negotiation and a verified clean close
**before** creating state or capturing source objects. No source transaction spans
this exchange; no staging/cache/inventory/upload/CAS/delete or repository/ref
initialization is authorized. Unsupported capability/layout or failed close leaves
no capture/state and reports a pre-mutation failure, not publication ambiguity.
Normal head preparation and filesystem/SSH tag preparation remain offline.
Force preparation negotiates explicit `force_push` support before state creation
or source capture, including SSH/repository adapters; resume rechecks support. Descriptor/ref
lookup remains offline; [typed descriptor CRUD/lazy selectors](python.md#typed-remote-definitions-and-lazy-selectors)
add no implicit handshake. Explicit porcelain synchronization is separately
owned by the Python contract.
This handshake is not publication, acknowledgement, reservation or an ETag/lifetime
guarantee. Execute/resume independently revalidates support and current metadata,
then uses the original typed identity and one guarded publication without hidden
retry. Runtime options remain external and follow the ordinary adapter deadline
and error/clean-close contract.

## Guarded remote head deletion

An explicit remote delete selects one head name and an exact 32-digit lowercase
hexadecimal expected commit ID. An absent/blind guard, force option or automatic
retry is not supported. Filesystem endpoints use `txn_ref_delete_expected` and
commit in one native write transaction: absence is `not_found`, mismatch is
`invalid_state`. The comparison uses the raw 16-byte ref value, so a correctly
sized dangling head can be removed without loading its graph. Failure aborts the
transaction. No native write transaction spans network IO.

Restricted SSH advertises optional `head_delete` alongside `has_batch`,
`list_heads` and `push_receipts`; `delete_head` takes exactly `ref` and `expected`
and returns `null` after commit. Clients MUST reject missing support with
`unsupported_profile` before sending deletion, never emulate it with publication.
Executable repository adapters and CAS metadata deletion follow the
[adapter contract](remote-adapters.md#guarded-head-deletion).

Deletion removes only the selected remote head. It MUST NOT change local heads,
local tags, tracking refs or remote definitions; remote objects, staging, manifests, pieces
and historical receipts remain untouched. It does not cancel concurrent push or
fetch, reclaim storage, or create a deletion receipt/tombstone. A previously
selected fetch can still receive its immutable selection if retained content is
available. A retained push receipt still acknowledges its original publication,
not the head's continued presence; replaying that receipt does not recreate the
head. A new explicitly guarded publication can recreate the name.

From the first attempted mutation RPC/CAS write, any framing, transport,
timeout, interruption, close or process-exit failure MUST report
`outcome_unknown`, without success output or automatic retry. Framed rejection
is authoritative only after clean close. Before a CAS write, a read/close failure
is `transport_error`, even if a local mismatch was already detected. Inspect the
remote explicitly after ambiguity; absence does not establish who deleted it.
Repeating a completed deletion returns `not_found`, not a second success.
Guards compare content IDs, not generations: delete/recreate at the same ID is
indistinguishable. No generation or remote-GC guarantee is added.

## Guarded remote tag deletion

Explicit remote tag deletion follows the [guarded head deletion contract](#guarded-remote-head-deletion),
including exact-ID guards, absent/mismatch statuses, ambiguity after the first
attempted write, no automatic retry and no deletion receipt or tombstone. The
selected namespace is always tags, never inferred from an equal-named head.
Filesystem endpoints use `txn_tag_delete_expected` in one native write
transaction; raw correctly sized dangling tags can be released without graph access.

Restricted SSH and repository adapters MUST advertise typed refs and the separate
`tag_delete` feature before a client sends `delete_tag(ref, expected)`. The RPC
requires exactly `ref` and `expected`, returning `null` after commit. Missing
support rejects with `unsupported_profile` before mutation; `head_delete` or
typed publication support alone does not authorize tag deletion.

Deletion MUST preserve every remote head, other tag, historical receipt and
immutable object/staging file, and every local head, tag, tracking ref and remote
definition. A historical tag-push receipt continues to acknowledge its original
publication without recreating a deleted tag. Shared CAS metadata deletion uses
one original-ETag write and retains `tags:{}` after the last tag; the
[adapter deletion contract](remote-adapters.md#guarded-tag-deletion) owns its CAS details.
The [Python contract](python.md#guarded-synchronization-porcelain) owns tracking-only
porcelain guards; neither remote tip inspection nor a local same-name tag is a
substitute for that guard.

## Saved state and explicit resume

A caller-owned fresh state directory contains `intent.json` (profile, action,
canonical target, selected root, destination ref, original expectation, stream
and manifest digests; push operation ID or fetch local repository/tracking label),
`seal.json` (canonical intent SHA-256), `binding.json` (intent hash and observed
receiver identity, plus receiving-local identity for fetch), and verified
`data/pieces`/`data/manifests` files. Binding precedes payload mutation. Changed
identity/profile/intent rejects before mutation; editing trusted state files is
not a supported operation change. Only completed capture plus intent/seal is a
resumable checkpoint; incomplete initial capture may require fresh state and the
original selected source.

Filesystem/SSH identity hashes canonical repository path and `data.mdb`
device/inode. It detects ordinary path replacement, not inode reuse or hostile
administrators. CAS identity binds the canonical target, not a bucket/prefix
incarnation. Credentials and SSH configuration stay external. These are trusted
endpoints, not protection against authorized malicious writers.

Completed files are fsynced, exclusively installed without replacement and
rehashed before reuse. Directory fsync is used where supported; power loss can
lose names elsewhere. Missing completion requires revalidation/retransmission,
never early publication; corrupt completion rejects. Temporary names are not
completion evidence. `--piece-budget N` pauses after at most N new payload pieces
before publication if work remains. A new process resumes the exact same state.

`lookup STATE` reads only the original push receipt, without selecting a head,
reading graph objects or requiring source/pieces. Receipt success is historical,
not a current-head or retention promise. `not_found` is not proof of failure:
an earlier in-flight request may still finish. Explicit retry keeps the same
operation ID, target, selection, stream and original guard; never silently
regenerate or resubmit an ambiguous final publication.

## Manifest and bounded inventory

The sole canonical ASCII grammar is:

```text
DMLM 1 ROOT_COUNT RECORD_COUNT TOTAL_BYTES STREAM_SHA256\n
root COMMIT_ID\n
KIND OBJECT_ID FRAME_SHA256 FRAME_BYTES\n
```

Exactly `ROOT_COUNT` strictly sorted unique root lines precede exactly
`RECORD_COUNT` frame rows in dependency-first **stream order**, not digest order.
Roots are 0–256 and are empty iff there are no records; an empty union is valid
only for a delete-only operation. Per-root publication pointers require exactly
one root; batch manifests contain all unique put roots. Ref kind belongs to
explicit operation updates and pointers, never an implicit-head manifest variant.
DMLM 2/3/4 and every alternate grammar reject without migration or origin detection.

Decimal fields are `0` or a nonzero digit followed by digits, without signs or
leading zeros. Fields use exactly one ASCII space and every line ends in LF;
extra fields/lines reject. `TOTAL_BYTES = 24 + 16*ROOT_COUNT + sum(FRAME_BYTES)`.
`KIND` is the decimal native record tag 2–6; IDs are 32 lowercase hex digits;
hashes are 64 lowercase hex digits. SHA-256 covers the complete canonical stream
or manifest bytes. Syntax and DMLL reconstruction obey these bounds:
16-MiB packed record, 16-MiB+24-byte frame, 16,777,216 frames, 1-TiB stream,
2-GiB manifest, 256-byte lines, 4096-byte control JSON and 64-KiB payload blocks.
A frame's SHA-256 includes its complete typed 24-byte header and packed record.
Assembly compares the manifest's type/ID/size with that actual header, not merely
with inventory claims. Native validation remains independent.

For filesystem/SSH push, the manifest is uploaded first. `inventory` scans it
under one native **read snapshot**, exporting matching records to external
immutable frame files with the [bounded record-local API](transfer.md#native-incremental-inventory-and-receipt-isolation).
It checks the requested record's own type, key/content ID and record-size limit,
not its dependencies. Each reusable frame is strongly hashed and size checked,
fsynced and exclusively installed before availability is acknowledged. The
snapshot ends before any subsequent network exchange. Native GC/deletion or
concurrent publication cannot invalidate these copied files: transfer progress
is not a retention root. No native inventory index or pin is installed.

Fetch materializes matching local native records in the same way, even with a
fresh state and no old payload cache. Remaining frames are requested normally. Before local tracking publication,
fetch also verifies availability/hash/size of the selected remote manifest and
**every** selected frame, including locally reused frames. CAS stores use full-object
checksum HEAD; filesystem/SSH sources rehash external files. Availability uses
bounded ordered batches when negotiated, with scalar fallback. Local reuse cannot conceal
corrupt selected source staging. Missing built-in filesystem source staging can
be [reconstructed from native records](#external-staging-administration);
SSH/adapter reconstruction is [live-reachable only](#reachable-only-wire-fetch-recovery).
CAS source staging still rejects. These are additional linear control
checks, not unchanged-record body downloads. Later offline inspect/apply uses
only the published local repository and needs no source or staging.
Missing native records do not count as availability. Damaged native or completed
external files reject; a missing external file must be obtained and verified
again. A stale or lying availability reply, or deletion/corruption after probing,
cannot authorize early refs or a partial import. Explicit caller repair of a
fixture-owned damaged file is not automatic protocol repair.

Source capture delegates to the [native bounded snapshot exporter](transfer.md#native-bounded-snapshot-export).
One caller-owned read snapshot covers root/ref selection, original expectation
checks, live-head/tag recovery authorization and the complete all-parent typed
closure. Native private LMDB scratch owns DFS, deduplication and output order;
Python only converts arguments, holds the transaction lifetime and consumes the
copied result. Cycles, missing dependencies and corrupt records reject; a
ref-selected missing closure reports integrity failure. No source transaction
spans network I/O.

Payload/manifest traversal is streamed; native and application indices use disk.
Traversal buffers and dependency lists are bounded by one packed record, not the
closure. Temporary full streams, native validated spools and scratch indices use
disk; capture/reassembly/import may need multiple complete copies plus destination
LMDB growth. Space exhaustion fails closed, without deleting unrelated data.
Killed processes may leave temporary files. Repository and disposable-import
maps default to 4 GiB on 64-bit POSIX, or 256 MiB on Windows/32-bit (Windows can
extend files to map size). `--map-size BYTES` selects that capacity; SSH
administrators choose endpoint capacity. Native export/import index ceilings
are separate: 8 GiB on 64-bit POSIX, 256 MiB on Windows/32-bit. There is no
automatic growth or SQLite fallback. `map_full` requires explicit reopening
with sufficient capacity. Encoded limits, bounded buffers and virtual map size
are not constant total RSS guarantees: mapped pages, LMDB spill bookkeeping,
allocator/SDK state and OS cache are separate. External pieces grow with
distinct staged/captured records, manifests with captured streams, native LMDB
with retained objects and receipts. There is no cache expiry, implicit GC or
automatic unrelated deletion. Explicit
[external staging administration](#external-staging-administration) is separate
from native collection/compaction and caller-owned operation state.

## Filesystem and restricted SSH layout

Both require an initialized native repository. Only this profile uses:

```text
.dml-incremental-sync-v1/pieces/PIECE_SHA256
.dml-incremental-sync-v1/manifests/MANIFEST_SHA256
```

These immutable files are external staging, not LMDB entities or retention refs.
Older staging layouts are not queried or migrated.

## External staging administration

The [`staging` commands](cli.md#external-staging-inspection-and-cleanup)
inspect and optionally remove only the selected local or native remote repository's
`.dml-incremental-sync-v1` sidecar. The sidecar inspection/cleanup implementation
MUST NOT open LMDB, read/hash/write `data.mdb`, inspect/change `lock.mdb`, or mutate
objects/refs/metadata/receipts. Local commands do not contact a remote; remote
name resolution and capability negotiation may separately open LMDB. An ordinary `data.mdb` directory entry is checked only as a
selection marker; this is not repository/schema or graph validation. No schema,
core API or installed fault-injection state is added.

Caller-owned `--state` directories (sealed intent, binding, captured push payload
and fetch cache), explicit CAS manifest caches, S3/CAS objects and other staging
profiles are outside this operation. Remote administration uses the separately
[privilege-gated native maintenance operations](#remote-native-maintenance).
Removing a caller's saved state manually
can lose the only push capture or the information needed for ambiguous-outcome
lookup; sidecar cleanup does neither.

### Inspection and recognized entries

Inspection MUST NOT intentionally write, create or unlink anything. OS access-time
updates from ordinary reads are not a no-atime guarantee. It reports presence,
counts and logical byte lengths of SHA-256-valid completed pieces/manifests,
recognized temporary files/directories, and sorted issues. A completed piece must
also have a bounded, well-shaped typed frame header; a completed manifest must
satisfy the sole canonical DMLM v1 multi-root header and row/count/total grammar.
This is not a native object integrity audit or proof that every manifest dependency is present.

The sidecar root permits only `pieces`, `manifests` and the following current
DML temporary directories. Python temporary suffixes are exactly eight lowercase
letters, digits or underscores (`SUFFIX`). Native export suffixes (`EXPORT_SUFFIX`)
are six ASCII letters/digits on POSIX, or three hyphen-separated decimal fields
of 1–10 digits on Windows. The directory/file grammar is closed:

| Directory | Permitted files/directories |
|---|---|
| `pieces`, `manifests` | Completed lowercase 64-hex digest files; `.incoming-SUFFIX` regular files |
| `.capture-SUFFIX` | `capture.dmll`, `manifest`; `dml-inventory-SUFFIX`, `.dml-export-EXPORT_SUFFIX` directories |
| `.inventory-SUFFIX` | `frame` |
| `.publish-SUFFIX` | `input.dmll`, `scratch` (regular native scratch file, not the repository) |
| `.receive-SUFFIX` | `piece` |
| `.manifest-SUFFIX` | `manifest` |
| `.capture-SUFFIX/dml-inventory-SUFFIX` | `rows`, `piece` |
| `.capture-SUFFIX/.dml-export-EXPORT_SUFFIX` | `index` (regular native LMDB scratch file) |

Temporary contents may be partial and are not decoded. Their bytes and identities
are nevertheless included in the guard; each file is limited to the 1-TiB stream
bound. Unknown directories are opaque, never recursively explored. Unexpected
names, wrong types, malformed completed files, hardlinked regular files, symlinks,
Windows reparse points and unreadable files block the **entire** cleanup. This
includes the sidecar root, its permanent subdirectories and temporary children.
Repository path components must also be ordinary non-link directories; parent
aliases such as a platform's `/tmp` symlink must be spelled by their resolved
ordinary path. No link/reparse point is followed. Unix traversal uses anchored
no-follow directory descriptors; Windows uses no-follow handles and holds every
ancestor directory without delete sharing. No `rmtree` or generic recursive
deletion is used.

### Quiescence, guards and partial failure

Before cleanup the operator MUST stop **every** local/SSH/adapter sync process
that can use this sidecar, and keep its path entries trusted and stable until the
command ends. `--quiescent` is an explicit operator assertion, **not** a process
lock, active-session detector, cancellation request or authorization mechanism.
A recent-looking temporary file can be active or interrupted; its name/age never
proves quiescence. Read-only inspection need not stop writers but may reject an
observed unstable scan.

A safe, stable inspection yields an opaque SHA-256 token over the absolute
sidecar path, repository identity, presence and full recognized inventory,
including file/directory identities, sizes, timestamps and file content hashes.
Cleanup MUST rescan everything and match `--expected` before its first deletion.
An absent sidecar is a guarded zero-removal no-op, not an implicit creation.
Observed changes or unsafe entries reject. Identical-byte/identity ABA is not a
generation guarantee. This is not an atomic filesystem snapshot or a security
boundary against a hostile actor replacing entries between validation and unlink;
operator quiescence and stable administrator-controlled paths are preconditions.

After preflight, cleanup unlinks only enumerated recognized regular files and
removes only enumerated empty recognized temporary directories, rechecking
attachment/identity as it proceeds. It leaves the sidecar root and any `pieces`
and `manifests` directories. File handles are closed before unlink; temporary
directory handles are closed before removal, including on Windows. An external
open handle may still deny deletion on Windows: the command fails rather than
forcing closure, moving files or claiming success. Interruption, storage errors
and observed mid-flight changes can leave a **partial subset removed**; there is
no rollback or automatic retry. Reinspect and explicitly clean the remainder
with its new token. `removed_bytes` counts removed logical file lengths, not
allocated blocks or guaranteed immediately reusable disk space; open handles,
filesystem allocation and durability can differ.

### Resuming after cleanup

Cleanup is not publication, GC, receipt pruning or a retention operation. It
cannot authorize early refs, repair native rows or make incomplete streams valid.
A paused push retains its immutable capture in the caller's separate `--state`.
Filesystem and restricted-SSH push resume upload the manifest, re-inventory native
records and retransmit missing frames before full validation/atomic publication.

For a **built-in local filesystem fetch**, resume first validates the saved
receiver/destination bindings. Missing source manifests are recaptured from the
exact saved native root, not a possibly moved current ref; the root, complete
stream hash and manifest hash MUST match the sealed selection. Missing source
frames can be rematerialized from native records. Existing corrupt completed
files are never overwritten; missing/GCed/damaged native records reject. Recovery
is external staging only and never starts a native write transaction. All selected
source availability checks, complete stream assembly and atomic guarded tracking
publication still apply. A concurrent/interrupted cleanup or rematerialization
may cause clean rejection, never a partial native publication.

Restricted SSH/repository adapters use
[reachable-only wire recovery](#reachable-only-wire-fetch-recovery), not arbitrary
historical-root capture. CAS stores retain their independent selected-source and
preflight integrity rules.

Push `lookup` after an ambiguous final reply remains independent of all source,
sidecar and caller payload files: the sealed intent and existing receiver binding
suffice to inspect the historical receipt. Cleanup never prunes that receipt,
infers cancellation, reuses an operation ID or resubmits publication.

## Reachable-only wire fetch recovery

`reachable_recovery` explicitly authorizes `recover_select` on restricted SSH
and executable repository adapters. Missing source manifests or any saved source
piece trigger reconstruction only when this capability is present; absence
returns `unsupported_profile`. Existing corrupt completed files reject without
replacement. A complete available source selection does not require recovery.

For a single selection, the request binds the original kind/name/root and both
saved SHA-256 digests. For a batch, it binds all saved typed updates and union
digests; every distinct saved put root MUST be reachable. In **one source read
transaction**, the server searches all-parent ancestry from current live heads and
tags, authorizes all requested roots, and exports their exact closure union. A different
live head/tag may authorize an old selection; tracking/index refs and native
receipts do not. After head advance an ancestor remains authorized, including a
non-first-parent ancestor. A deleted or force-pushed-away root without another
live path returns `not_found`, even if native bytes remain. One unreachable batch
root rejects the whole reconstruction, without advancing any local tracking.

Reconstructed ordinary manifests, batch union/root list and per-kind/root
pointers MUST match the sealed selection; stream/manifest digest drift returns
`invalid_state`. The server never substitutes current ref tips, repairs native
objects or publishes refs. Derived per-root batch manifests come from the exported
union, not a second moving-source read. Successful recovery is staging only;
complete validation and clean source close still precede atomic tracking receive.
The filesystem path endpoint retains its trusted historical-root recovery rules.

## Remote native maintenance

Filesystem endpoints expose native maintenance directly. Restricted SSH requires
administrator opt-in `serve --allow-gc` for `native_gc`, and
`serve --allow-staging-cleanup` for `staging_admin`; both flags default **off**.
Executable repository adapters MUST advertise these features only when their
administrator enables the corresponding privilege. Clients reject missing
features before sending operations, and servers reject unauthorized direct RPCs
with `unsupported_profile`. Routine synchronization does not imply either grant.

`gc_inspect` returns `{report,stats,clean}` using one read-only native transaction:
the nine integrity counters, 25 statistics fields and damage-derived clean flag.
`gc_collect` independently calls `txn_collect_garbage` and commits in one native
writer, returning `{removed}` only after commit. It blocks all integrity damage,
never uses a stale inspection as a deletion plan, and never sweeps external
staging. Native DMLP v1 receipts retain **no** objects;
[CAS receipts retain every put-root closure](#explicit-cas-garbage-collection).

`staging_inspect` and `staging_cleanup(expected,quiescent)` delegate to the exact
[sidecar inspection/cleanup contract](#external-staging-administration), including
DMLM v1, no-follow containment, exact inspected token, explicit quiescence, and
partial failure requiring reinspection. CAS endpoints do not support these RPCs.
Filesystem maintenance rejects physical repositories already open through the
porcelain unless explicitly borrowing that handle; named-remote CLI maintenance
also rejects a filesystem self-target. No C-core or storage-format change is added.

Native mutations share the transport's sticky first-write-through-clean-close
`outcome_unknown` rule. They are never automatically retried. After ambiguous
GC, inspect again; after partial/ambiguous staging cleanup, reinspect and explicitly
submit the new token while quiescent. There is no mutation receipt or rollback
claim for filesystem cleanup.

## Restricted OpenSSH deployment (informative)

Use a dedicated service account and a forced command fixed to one initialized
repository, for example one administrator-controlled `authorized_keys` line:

```text
restrict,command="/opt/dml/venv/bin/dml serve /srv/dml/project" ssh-ed25519 <key>
```

Install the package for that executable and grant LMDB locking/read/write
access. Keep executable, package, key configuration and repository path under
administrator control; never derive them from `SSH_ORIGINAL_COMMAND`. The server
requires that variable to equal `dml-incremental-sync-v1` exactly, never executes
its contents, never initializes a repository, and accepts no remote server path.
Restrict every account authentication path: disable password/keyboard-interactive
login, unrestricted credentials/subsystems and client-controlled environment or
startup configuration. Keep `PermitTunnel no`; with `ForceCommand`, separately
disable forwarding, PTY and user RC scripts. Verify host keys out of band and
provision known-hosts before connecting. A permitted identity can read/push any
head and inspect or guarded-prune receipts; there is no per-ref authorization. Isolate trust domains
and apply normal SSH session/resource limits. Content IDs are not authentication.
The client uses strict host-key checking and batch authentication and disables
sharing, forwarding and PTY allocation; identity/user/port belong in trusted
runtime SSH configuration.

### SSH framing

Requests/replies are canonical compact ASCII JSON objects plus newline; duplicate
members, noise, unknown fields, truncation or oversized frames reject. Payloads
follow their declared byte length without delimiters, using 64-KiB copy blocks.
An acknowledgment is authoritative only after clean close, stdout EOF and exit
zero. After attempted publication, framing/timeout/exit failure is
`outcome_unknown`; no automatic publication retry occurs. Before publication it
is `transport_error`. One deadline covers the SSH session. Bounds are: ordinary requests and replies are at most 4096 bytes;
`has_batch` requests/replies are at most 64 KiB;
`select_batch`, `publish_batch` and `lookup_batch` requests/replies are at most
256 KiB; `recover_select` requests/replies also use 256 KiB;
`prune_receipt` requests and `inspect_receipt`/`staging_inspect` replies are at most 1 MiB; `list_heads`, `list_refs` and `list_receipts` replies may be at most
10 MiB (10,485,760 bytes). Each bound includes the JSON
envelope and excludes the newline. `list_heads` and `list_refs` requests retain the ordinary
4096-byte bound. Enumeration is not paginated: if the complete reply exceeds
10 MiB, the server sends a bounded terminal `invalid_bounds` error and exits
cleanly, without partial heads. A client rejects an oversized peer reply as a
transport failure and reaps the subprocess. These exceptions do not change
the separate 1-MiB CAS `metadata.json` limit.

The first `capabilities` request requires this exact profile. Its base reply has
`profile`, `inventory_scope: typed-sha256`, `identity`, and the piece, manifest,
count and total bounds. New endpoints additionally advertise `features` containing
`has_batch`, `list_heads`, `push_receipts` and `atomic_batch` (plus separately
specified delete/force/expiry and `reachable_recovery` features, plus the
administrator-gated `native_gc`/`staging_admin` grants), and `batch_max:256`. New clients accept an older
base-only reply and use scalar probes; unsupported head enumeration rejects
without guessing. Unknown/missing/extra fields otherwise reject. The additional
request is `{op: inventory, manifest_sha256: DIGEST}`, acknowledged with JSON
`null` only after materialization and snapshot close. `has`/`put`/`get` retain
kind/digest/size fields but require JSON **null** `scope` for both pieces and
manifests. The remaining select/tip/publish/lookup/close operations and conservative
lost-final-reply classification follow these same rules. The optional
`push_receipts` feature adds `list_receipts` (no fields), `inspect_receipt`
(`operation_id`) and `prune_receipt` (`operation_id,token`), with the
[unified native/CAS CLI inspection schema](cli.md#push-receipt-inspection-and-guarded-pruning) and
JSON null prune acknowledgement. Prune is a mutation for lost-reply classification;
missing support rejects before sending it. Unsupported profiles reject without downgrade.

## CAS-store layout and integrity boundary

Incremental S3 dispatches through the separately installed `dml-remote-s3`, not
an SDK dependency of daggerml. Other CAS adapters use the same
[shared validator](remote-adapters.md#shared-repository-authority) and relative
key layout below. For S3, use a dedicated initially empty prefix in an existing
AWS S3 general-purpose bucket. The [S3 deployment restrictions](remote-adapters.md#s3-deployment-and-limits)
apply, including the 877-byte prefix bound. Unknown/older metadata rejects before
any staging PUT.

| Key relative to prefix | Content |
| --- | --- |
| `metadata.json` | Bounded JSON with exactly `profile: dml-cas-typed-refs-v1`, `inventory_scope: typed-sha256`, `version: 2`, `heads`, `tags`, `receipts` |
| `pieces/PIECE_SHA256` | Immutable complete typed frame, shared across streams |
| `manifests/MANIFEST_SHA256` | Immutable canonical DMLM v1 manifest |

Each pointer contains exactly `ref_kind` (`head` or `tag`, matching its map),
root, manifest SHA-256 and stream SHA-256. Receipts retain exact saved push intents.
All previous CAS version-1 layouts and unknown/mixed fields reject untouched,
before staging PUT/CAS/delete. There is no in-place upgrade or metadata repair;
use a new authorized empty namespace without deleting unrelated data. Existing
head-profile saved intents remain head-only against this layout and require the
current canonical manifest grammar.
The [adapter checksum and CAS rules](remote-adapters.md#cas-store-mode) apply; keys are global and **all published history is protected before any
staging PUT**:

1. Read bounded metadata and check the original destination guard.
2. Iterate every head/tag pointer **and every root pointer of each retained receipt**, including
   historical manifests no longer named by a head. Obtain each manifest from
   verified local bytes or a full digest-checked GET, and independently check its
   remote full-object SHA-256 and size with checksum HEAD.
3. Check every distinct referenced record piece with full-object SHA-256 and
   exact-size HEAD. A temporary SQLite disk index deduplicates manifest pointers
   and typed piece identities, with a 1-MiB configured page cache. Conflicting
   type/ID/hash/size claims reject. This is a disposable index, not validation or
   durable availability authority. Missing/corrupt published data fails before
   upload, even if an incoming candidate could recreate its global key, or the
   damage belongs only to another head or historical manifest.
4. Upload only missing candidate frames conditionally, with full-object checksum
   and independent bounded full GET readback. Immutable keys are never replaced.
5. Before publication, reconstruct and natively validate the destination's old
   and candidate complete closures in scratch LMDB, recheck their remote objects,
   then publish ref and receipt together with **one** original metadata ETag CAS.
   A metadata change after the captured snapshot, including another head/tag, makes
   this attempt lose its CAS; no hidden resubmission.

For a valid fast-forward, the candidate's captured all-parent closure already
contains the old payload bytes locally. Strong service-validated checksum/size
HEAD establishes remote byte agreement without GETting those old record bodies.
An untrusted claimed manifest hash or an ETag is **not** this evidence. A cold
validation path without those local old bytes, including a rejected divergent
push, must download them; it is not a missing-only payload result.

The promise is **missing-only required record payload**, not sublinear control
work. Each new push reads bounded metadata, scans all distinct published manifests
and their rows, and HEAD-checks distinct published records before staging.
Final destination/candidate checks add further HEADs. Retained receipts grow
this control scope and the bounded metadata object. Explicit
[guarded receipt pruning](cli.md#push-receipt-inspection-and-guarded-pruning)
releases selected receipt-only pointers and metadata capacity. All live heads/tags
and remaining receipts still receive complete preflight checks, with no missing-piece
repair. Prune itself reads metadata only and never deletes immutable content;
[explicit CAS GC](#explicit-cas-garbage-collection) is separate.

`--manifest-cache PATH` explicitly enables a durable **CAS publication-control**
manifest cache shared across fresh operation states. Files are locally rehashed
and remote checksum/size checked before use. Loss means reacquisition; corruption
rejects, never authorizes validation. Without this flag, fresh states can GET
unchanged historical control manifests. Fetch's selected manifest is still
captured into its own saved state. There are no hidden home-cache writes,
credentials in cache/state, or automatic cleanup. Changing the runtime cache path
cannot change a saved selection, guard, endpoint identity or receipt intent.

Under the [S3 trust boundary](remote-adapters.md#s3-deployment-and-limits),
completed objects are immutable and retained during routine sync: publishers do
not delete, overwrite, expire or roll back them. Only separate explicitly guarded,
quiescent [CAS collection](#explicit-cas-garbage-collection) may remove unreachable keys. Arbitrary administrator deletion after a
checksum check is not supported. Metadata CAS is **not a cross-object transaction**.
Historical receipt lookup remains metadata-only even if payloads have been
removed out of protocol. No real AWS/IAM/TLS result follows from loopback tests.

## Explicit CAS garbage collection

This section owns CAS retention roots, operator quiescence and collection scope.
The [shared validator and optional IO](remote-adapters.md#optional-collection-io)
own the algorithm/wire bounds; the [CLI contract](cli.md#guarded-remote-cas-garbage-collection)
owns commands, guards, schemas and exit codes.

CAS GC is explicit and supports only initialized CAS-store namespaces, including
S3. It is not native remote repository GC, local sidecar cleanup, caller-state
cleanup or implicit sync maintenance. Routine push/fetch/tip/ls-remote/lookup,
receipt administration and remote head/tag deletion never list or delete immutable
keys. Missing optional collection capabilities fail without downgrade.

The live set is the union of **every current head, every current tag and every
retained receipt's complete manifest and piece closure**. Historical receipts
therefore retain CAS objects even after head advancement/deletion; native receipt retention is a
different contract. Exact head or tag deletion releases only that selected ref's
pin. Guarded receipt pruning releases only that receipt's pin. Shared pieces remain live if
any remaining manifest references them. Unpublished uploads and pruned,
unreferenced history can become unreachable; no age/grace-period policy applies.

Inspection is read-only: it scans the entire selected namespace, validates all
live content and reports logical live/unreachable counts/bytes, metadata ETag,
foreign names and an exact safe inspection token. Missing/invalid metadata or
missing/damaged live content MUST refuse collection, never initialize an empty
store or silently skip a root. Foreign, malformed or unrecognized **key names**
block collection even if every live object is intact. Only exact
`pieces/<64 lowercase hex>` and `manifests/<64 lowercase hex>` keys outside the
live set are eligible. `metadata.json` is never deleted, even with zero heads,
tags and receipts. Unreachable bytes need not be valid records; their recognized immutable
names establish scope, not liveness.

Before collection the caller MUST stop **all** namespace users: publishers,
resumes, fetch/read sessions, head/receipt administrators and other collectors.
Keep them stopped until collection and clean adapter close finish. The required
`--quiescent` assertion is an operator promise, not a process lock or active-user
detector. ETag/token guards catch observed changes before deletion but cannot
close the check/delete race, protect in-flight staged uploads, prevent an
identical-byte ABA or authorize concurrent administrator mutation. An in-flight
publisher can make a scanned orphan live between an ETag check and deletion if
this precondition is violated. Do not resume old operations blindly afterward:
explicit push resume rechecks/retransmits missing candidate records; old fetches
whose selected history was released may reject and need a fresh selection.
Historical lookup remains metadata-only until its receipt is explicitly pruned.

Execution repeats complete inspection/validation against the original token and
metadata ETag; it never adopts a changed guard or retries a delete. Full preflight
must finish before any deletion. Interruption, service denial or transport/close
ambiguity can leave an arbitrary swept subset, with the last deletion unknown.
No rollback, cancellation, tombstone or inferred deletion count exists. Inspect
again and use its **new** token while still quiescent; an unchanged old token is
not permission for a blind retry. Success counts logical acknowledged key/bytes,
not allocated or billed storage reclaimed. S3 versioned objects may retain old
versions; no version purge is provided. Deployment requires a dedicated GC role,
not new delete privileges for routine publishers; see the
[S3 permission boundary](remote-adapters.md#s3-deployment-and-limits).

## Commands

Use [`dml` commands and operands](cli.md#sync-and-saved-state): `prepare`, `push`,
`fetch`, `resume`, `lookup`, `tip`, `ls-remote`, `receipt list/inspect/prune`,
explicit remote native/CAS `gc`, native remote `staging`, and restricted `serve`.
`daggerml._incremental_sync` is private implementation/test plumbing, not a public
CLI. Global `--map-size`, `--ssh-config`, `--timeout`, `--piece-budget`,
`--manifest-cache`, and `--runtime-option KEY=JSON` are runtime controls, not saved
credentials or changed intent. Manifest caches apply only to CAS stores; other
endpoints reject them before mutation. Named remote definitions are resolved and
sealed by the CLI. Sync does not merge, force, delete refs, publish multiple refs
or transfer URI artifacts.

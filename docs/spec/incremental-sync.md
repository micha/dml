# Incremental repository sync

## Authority boundary

This document owns filesystem/restricted SSH/executable synchronization
workflows, external staging/recovery, operator quiescence and remote deletion.
[Saved operations](operation.md) own intent/lifecycle; [native sync](sync.md) owns
actions/outcomes; [native transfer](transfer.md) owns DMLL/DMLF and atomic imports;
[manifests](manifest.md) own repository-mode capture/inventory; [native CAS](cas.md)
owns packed planning/metadata/GC; [remote adapters](remote-adapters.md) own wire,
processes and S3 permissions; [administration](admin.md) owns offline containment
and cleanup. The public entries are [CLI](cli.md) and [Python porcelain](python.md).
There is no old format/layout/state migration or installed embedded S3 client.

## Selection, identity and publication

All saved operations use `dml-sync-operation-v1` with explicit typed descriptors.
Protocol tokens remain `dml-incremental-sync-v1` for SSH and
`dml-remote-adapter-v1` for executable adapters; they do not select intent modes.
Every selection fixes complete all-parent typed history. Inventory is transfer
membership, never closure validity or publication authority.

Repository endpoints use nonnull stream/manifest digests, complete DMLM capture
and self-contained DMLL final import. Packed endpoints use null/null digests and
`pointers:[]`, source-backed prepare and native DMLK planning. Neither accepts the
other payload mode. External executable prepare negotiates mode/capabilities and
cleanly closes before state allocation; it does not reserve refs or an ETag.
No source transaction spans that exchange.

Heads publish only the selected head and fetch only guarded tracking heads.
Tags publish create-only, including same-tip fresh operations, and fetch only
guarded tracking tags, including rewind/divergence. Fetch never moves local
heads/tags or invokes local apply. Equal names in different kinds never alias.

Repository native import independently validates complete closure, ordering,
existing-byte agreement, old history and guards before insertion. Packed native
prepare validates selected source/plan closure, all semantic guards and ancestry
before payload writes, without a retained-object closure/HEAD preflight. Final
publication is one repository writer or one original-ETag packed metadata CAS.
No network action spans a receiving writer. An exact historical receipt needs
no source/current refs/payload; unknown publication is never automatically retried.
[Guarded local apply](transfer.md#guarded-local-apply) stays separate and offline.

## Guarded force push and receipt expiry

A `force_put` descriptor is heads-only with an exact nonnull expected lease. It
relaxes only all-parent fast-forward ancestry, not CAS, candidate validation,
identity or atomicity. Force/ordinary receipts never match. Tags reject force.

Receipt age pruning is inclusive `created_at <= cutoff`; publication/GC TTL is
strict `created_at < now-ttl` with underflow-safe subtraction. Native serve
`--receipt-ttl` and packed metadata `receipt_ttl_seconds` default off. Setting a
policy alone expires nothing; publication atomically inserts its new receipt
and expires eligible old rows, excluding the new row. Failed publication does
not claim expiry. GC TTL pruning makes one original CAS then reinspects before
any deletion. **Both native and packed receipts retain zero objects.**

Lookup never expires evidence. Absence after pruning/TTL cannot certify whether
an earlier unknown publication succeeded. Never reuse operation IDs after
relinquishing evidence. [Native CAS admin](cas.md#receipts-and-metadata-only-administration)
owns exact tokens, null packed stream projection and metadata-only plans.

## Atomic typed batches

One intent contains 1..256 unique sorted `(kind,name)` rows, exactly
`{kind,name,op,expected,target}`. Puts have a target; deletes require nonnull
expected and null target; tags are absent-only, force heads-only. Every guard
precedes new payload mutation. Each ordinary head's own target must descend
through all parents from its expected ID; another batch root is not ancestry.

Repository batches capture a dependency-first deduplicated DMLL union with
ordinary per-root DMLM pointers. Delete-only has zero roots/frames but both empty
stream digests. One native writer commits objects/all refs/receipt/TTL or none.
Packed batches use native selected-record packs and one refs+receipt+TTL metadata
CAS. Delete-only creates no pack; receipts retain no payload. No routine operation
lists/deletes immutable CAS keys. No endpoint emulates atomic batch with
sequential scalar publications.

All-ref fetch fixes typed inventory and all local tracking guards, rejecting
more than 256 refs rather than partially updating. Repository sources export
one union; packed sources select raw IDs and native missing records. After clean
source close, one guards-first definition+ALL-tracking writer imports and applies
tracking atomically. Missing remote refs do not prune local tracking. An empty
fetch checks the pinned definition and creates no saved transfer operation.

## Explicit native tag identity and compatibility

Repository capabilities require exact `ref_kinds:["head","tag"]`; packed metadata
has separate raw-ID maps. Kind lives in descriptors/receipt identity, not native
record bytes. Missing kinds, mixed payload modes, old layouts/versions and
altered intent/state reject without tag-as-head fallback or migration.

Executable (`s3`/plugin) head and tag prepare validates local operands, negotiates
capabilities to select repository versus CAS-store mode, and cleanly closes
**before** source validation/state creation. Packed mode requires `get_range`.
This capabilities-only subprocess makes zero remote metadata/payload HTTP
requests; S3 uses local validation/model inspection only, never an S3 HTTP call.
Force support and typed deletion permissions are independently checked. This
exchange performs no staging/cache/upload/CAS/delete or repository/ref
initialization, and is not a reservation or lifetime guarantee. Filesystem/SSH
head prepare remains fully offline. Fresh executable push therefore uses one
prepare subprocess and one independently negotiated resume subprocess. Descriptor CRUD
and lazy remote selectors remain offline. Resume revalidates support without
changing the original semantic identity.

## Guarded remote head deletion

Deletion requires a valid head name and exact lowercase hex32 ID, never a blind
or absent guard. Filesystem uses one `txn_ref_delete_expected` writer, including
correctly sized dangling targets. SSH/repository adapters require `head_delete`;
CAS uses metadata-only raw-ID expected deletion under one original ETag.

Only that remote ref is removed. Local heads/tags/tracking/definitions, other
remote refs, receipts, objects and staging stay untouched. There is no deletion
receipt, tombstone, cancellation or storage reclamation. Historical lookup still
acknowledges its old publication without recreating the ref. Absence is not_found;
mismatch invalid_state. A false CAS may classify one reread but never retry.
Any failed framing/transport/close after attempted mutation is unknown; inspect
explicitly. Content-ID guards are not generations and cannot distinguish ABA.

## Guarded remote tag deletion

Tag deletion has the same exact-ID/no-retry/unknown rules, separately gated by
`tag_delete`; head deletion or tag publication does not imply it. Native writers
use `txn_tag_delete_expected`; CAS compares `tags[name]` directly. Equal-named
heads and all other state remain unchanged. Payload is not read or deleted.
Porcelain uses the captured tracking-tag lease, not a same-name local tag.

## Saved state and explicit resume

A checkpoint has native directory identity, complete canonical intent/seal,
optional receiver/destination binding and bounded lifecycle markers. Repository
`data` retains verified pieces/manifests; packed `data` retains only its strict
plan, packs and downloads. [Operation](operation.md) and [admin](admin.md) own
exact schemas/closed grammars. Temporary installation names are incomplete,
inspectable issues—not completion evidence or automatic cleanup permission.

Identity includes canonical path and actual opened POSIX device/inode or Win32
volume/file ID. It detects ordinary replacement, not identifier reuse/hostile
administrators. CAS identity binds the canonical target, not a bucket incarnation.
Credentials/SSH/runtime options remain external. Files are exclusively installed,
fsynced and verified before reuse; supported POSIX directories are also synced.
These rules are not a universal power-loss guarantee.

Packed prepare captures source path/identity and validates source closure,
definition and all tracking guards in one READ snapshot without DMLL capture or
hidden refs. Saved plan files are at most 1 MiB. Every present payload is verified
before new planning; missing declared files are resumable. Metadata hash mismatch
is a freshness trigger, not a keyed seal: [native revalidation](cas.md#saved-pack-plans-and-explicit-resume)
preserves guards and proves current closure/ancestry before atomic rebinding.
A complete verified plan may recover source loss; otherwise absent-receipt resume
rejects before new payload work. The current CLI `-R` is never a new source.

`--piece-budget` counts actually transferred missing packs on packed sessions or
missing pieces on repository sessions. Index I/O/already-present resumed payload
does not consume the budget. A new process resumes the same identity.
`lookup STATE` is read-only historical receipt inspection, independent of
source/payload/cache. Envelope load never scans packs before lookup. Receipt
absence alone proves nothing. Explicit new attempts may use a current ETag after
absence only with original ref guards unchanged; no same-attempt second CAS.

## Manifest and bounded inventory

[Native manifests](manifest.md) define repository-mode DMLM, typed frames,
streamed split/assembly/capture and disk inventory. Source selection, original
expectations, reachable authorization and all-parent capture share one READ
snapshot. Inventory checks each record's own type/key/native ID/size, copies
verified frames to immutable external files and closes before network I/O.
Sealed fetch materializes matching local records similarly. Final source checks
and complete native import still validate closure/bytes/guards atomically.

Packed SELECT is metadata-only; FETCH performs native verified-index/body lookup
and dependency-first DMLF extraction. It does not construct a manifest union,
run old all-published preflight or export the whole local repository. Receiving
records and all tracking refs commit in one writer after clean source close.

Membership/ordering/graph scratch is fixed LMDB, not SQLite or RAM fallback.
Working payload buffers are record/chunk bounded; temporary streams, packs,
spools and import environments use disk. OS cache, map reservation, allocator
and spill bookkeeping are separate from heap bounds. Capacity/disk exhaustion
fails closed without unrelated deletion or map auto-growth; reopen explicitly
with a suitable receiving/import capacity. [Transfer](transfer.md) and
[CAS bounds](cas.md#bounds-scratch-and-cache) own exact limits.

## Filesystem and restricted SSH layout

Repository external staging remains:

```text
.dml-incremental-sync-v1/pieces/PIECE_SHA256
.dml-incremental-sync-v1/manifests/MANIFEST_SHA256
```

It is outside repository LMDB and distinct from caller `--state`, packed index
cache and remote CAS objects. Native compaction copies only LMDB, not sidecars
or caches. Restricted SSH uses the initialized repository selected by its forced
command, never a client-supplied server path.

## External staging administration

### Inspection and recognized entries

[Native admin](admin.md) inventories only recognized repository sidecar files,
hashes/validates complete DMLM/pieces and classifies exact temporary grammar.
It never opens LMDB or traverses unknown directories. Caller state and pack
caches are separate selections. Unknown/link/reparse/hardlink/invalid entries
block cleanup; no generic recursive deletion is used.

### Quiescence, guards and partial failure

Stop every sidecar user and keep paths trusted/stable. Exact token cleanup
reinspects no-follow identities/content, deletes acknowledged planned files then
empty temporary directories, keeping sidecar roots/pieces/manifests. It is not
atomic, a process lock, publication, receipt pruning, cancellation or GC. Partial
mutation exposes only acknowledged prefixes and requires new inspection/token.

### Resuming after cleanup

Paused repository push retains its caller-owned capture, re-inventories native
records and retransmits missing staging. Built-in filesystem fetch can recapture
the exact saved historical root and rematerialize missing frames; root/stream/
manifest must still match. Existing corrupt files are not overwritten and
missing/GCed/damaged native records reject. No receiving writer spans recovery.
SSH/repository adapters instead require reachable-only recovery. Packed CAS uses
its independent plan/index/body recovery, never a manifest bridge. Lookup after
unknown remains independent of all payload/sidecar files.

## Reachable-only wire fetch recovery

`reachable_recovery` explicitly authorizes repository `recover_select`. Single
requests bind kind/name/root and both saved digests; batch binds every update
and union digest with null scalar selectors. In one READ, every saved root must
be reachable through **all-parent** ancestry of current live heads/tags. An
ancestor on a non-first parent qualifies; tracking/index/receipts do not.

An unreachable root rejects the entire reconstruction even if detached bytes
exist. Returned roots/pointers/digests must equal the sealed selection; no moving
tip substitution, native repair or publication occurs. Reconstructed staging
still needs complete validation/clean close before atomic tracking receive.
Filesystem retains its trusted historical-root recovery scope.

## Remote native maintenance

Filesystem exposes native maintenance directly. SSH requires opt-in
`serve --allow-gc` / `--allow-staging-cleanup`, default off; executable repository
adapters advertise grants only when authorized and enforce them server-side.
Missing grants reject before mutation. `gc_inspect` is one read-only integrity/
statistics snapshot; `gc_collect` independently validates and collects in one
native writer, returning counts after commit. It does not sweep staging.
Native and packed receipts retain no objects.

Staging maintenance delegates the exact no-follow/token/quiescence contract.
CAS rejects repository maintenance/staging RPCs. Filesystem self-maintenance or
reuse of a physically open repository rejects unless explicitly borrowing its
handle. Mutation/close ambiguity is unknown and requires reinspection, never
automatic retry; filesystem cleanup has no receipt/rollback promise.

## Restricted OpenSSH deployment (informative)

Use a dedicated account with an administrator-controlled forced command, e.g.:

```text
restrict,command="/opt/dml/venv/bin/dml serve /srv/dml/project" ssh-ed25519 <key>
```

Protect executable/package/key/repository paths and LMDB locking permissions.
The server requires `SSH_ORIGINAL_COMMAND` exactly `dml-incremental-sync-v1`,
never executes it, initializes a repository or accepts a server path. Restrict
all authentication paths, environment/startup configuration, forwarding, PTY,
user RC and tunnels; verify/provision host keys out of band. The client uses
strict host-key checks, batch authentication and no sharing/forwarding/PTY.
Identity/user/port belong to trusted runtime SSH config. A permitted identity
has repository-wide read/publish/receipt access, not per-ref authorization;
isolate trust domains and resource limits. Content IDs are not authentication.

### SSH framing

Requests are canonical ASCII JSON+LF; replies `{ok:VALUE}` or
`{error:STATUS,terminal:BOOL}`. Payloads have exact declared length, no delimiter,
64-KiB blocks. Bounds and repository verb fields match
[repository adapter framing](remote-adapters.md#repository-mode). Oversized
complete enumeration sends bounded terminal invalid_bounds and clean exit,
never partial refs. First request is
`{op:"capabilities",profile:"dml-incremental-sync-v1"}`; reply has exact profile,
typed-sha256 scope, identity, native limits, typed refs, features and batchmax256.
No scalar downgrade/emulated batch probes. `inventory` acknowledges after native
snapshot close; has/put/get use null `scope`. Native endpoint C validates/dispatches;
Python owns pipes, deadline, termination and reaping. No transaction spans I/O.

## CAS-store layout and integrity boundary

Executable CAS/S3 emits only metadata.json plus `packs/<whole-sha256>`.
The sole [packed metadata](cas.md#metadata-and-copied-snapshots) is version1
`dml-cas-packed-v1`, raw head/tag commit IDs, bounded pack catalog and complete
unified receipts. Old families/profile/pointer intents reject before staging;
foreign old keys block collection. There is no transitional reader or repair.

Native code checks receipt/guards/source ancestry, verifies bounded indexes,
plans selected missing records and conditionally uploads packs. Fresh created
packs require zero GET/HEAD readback; create conflicts require one size/SHA HEAD.
Cold indexes use ranges; hot verified index caches need zero network index reads.
No old-object HEAD scan or retained closure preflight remains. Whole-body validity
and complete closure are separate from a valid tail. Metadata CAS publishes all
refs/receipt/TTL atomically against the original ETag, not a cross-object
transaction. Routine roles never list/delete objects.

Default cache is `<repo>/.dml-pack-cache/<sha>.idx`; `--pack-cache` is a runtime
override, not an alias for a manifest cache. Every hit is reverified; corruption
is a miss with verified replacement. Read-only tip/list/lookup/receipts do not
consult/write it. Repository/SSH endpoints reject this option. Cache writes can
fail the operation, never authorize unverified membership. Native compaction
excludes it. Loopback verifies protocol/SDK shape, not real AWS/IAM/TLS.

## Online CAS repack

`dml repack --remote NAME` and `origin.repack(...)` invoke the
[native online repack contract](cas.md#online-repack), not a Python graph or
metadata planner. They consolidate live head/tag/all-parent records and remove
fully dead catalog entries without deleting any physical pack. Receipts do not
retain objects. Readers of older metadata can continue; a concurrent writer
wins or loses the single original-ETag CAS without lost updates or hidden retry.
Repack needs ordinary read/write permissions, no quiescence or DeleteObject.
Uncatalogued old/new-orphan packs remain until separate quiescent GC.

## Explicit CAS garbage collection

This section owns retention/quiescence/scope; [native GC](cas.md#guarded-pack-gc)
owns reports/tokens/algorithm and [adapter I/O](remote-adapters.md#optional-collection-io)
owns permissions. Only initialized valid namespaces qualify. Routine sync,
lookup and receipt/ref admin never invoke list/delete.

**Every catalogued pack is live; receipts retain zero packs/objects.** GC only
removes recognized packs absent from the catalog. It does not remove individual
dead records from live packs or infer liveness from receipt roots. Metadata is
never deleted. Default inspection validates all indexes, head/tag membership,
exact catalogued HEAD size/SHA, ordered complete listing and metadata stability.
`--deep` independently validates every body and full head/tag closure; it is part
of the token. Default inspection is not a closure audit. Missing/damaged live
state rejects; foreign names—including pieces/manifests—block collection.

Stop **all** publishers/resumes/readers/admins/collectors until collection and
clean close finish. Quiescence is an operator promise, not a lock or race/ABA
protection. A concurrent writer can make an apparent orphan live after a check.
Collection repeats inspection at the same depth, compares exact token, rereads
metadata before each sorted pack deletion and after sweep. TTL CAS requires
fresh full reinspection. No implicit retry or rollback. Partial/ambiguous
mutation exposes acknowledged counts/keys only; inspect again for a new token.
Versioned S3 can retain old versions/delete markers; counts are logical, not
physical/billed recovery. Use a separate narrowly scoped GC role.

## Commands

Use public `prepare,push,fetch,resume,lookup,tip,ls-remote`, receipt admin, explicit
online repack, remote GC/staging and restricted `serve`; underscored modules have no alternate
client parser. Global `--map-size`, `--ssh-config`, `--timeout`, `--piece-budget`,
`--pack-cache` and runtime options do not change saved identity or capture
credentials. Old manifest-cache aliases are not accepted. GC/state/staging
reject cache/budget controls as [CLI](cli.md) specifies. Sync does not transfer
external URI artifacts.

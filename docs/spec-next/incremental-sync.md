# Incremental repository sync

## Authority boundary

This document owns the installed `python -m daggerml.incremental_sync`
application, typed inventory negotiation, versioned manifest, external staging,
and filesystem/restricted SSH/executable-adapter workflows.
[Remote adapters](remote-adapters.md) owns executable discovery, the two-mode
wire protocol, process lifecycle and shared CAS-store validation.
[Native transfer](transfer.md#disk-backed-full-closure-transfer)
owns complete DMLL validation, bounded record export and atomic publication;
[repositories](repository.md) owns native objects, retention and GC.
[Full sync](full-sync.md) owns the separate, unchanged M1 exact-stream profile.
Legacy DMLB commands and receipt identities are unchanged; their entry points
follow the [compatibility policy](README.md#transfer-entry-points-and-compatibility).
The former private `_incremental_s3` embedded-client bridge is test-only, not an
installed alternative to executable S3 adapters.

## Selection, identity and publication

The explicit profile and SSH command token are `dml-incremental-sync-v1`.
It selects one immutable commit and its **complete typed closure, including all
parents**. Inventory determines which complete record frames need transport;
it is never a closure-validity or publication authority. The final input is
still a complete self-contained DMLL v1 stream, not a native thin import.

Preparation, captured fetch selection, exact saved intent/seal/binding, receiver
identity, explicit new-process resume, operation IDs, ambiguous acknowledgments,
and source/payload-independent receipt lookup follow the [full-sync state
contract](full-sync.md#saved-state-and-explicit-resume), with these differences:

- State requires the incremental profile and a DMLM **version 2** manifest.
  Full-sync state, capabilities, completion scopes and layouts are not migrated
  or reinterpreted. Unsupported capabilities/layouts reject before staging.
- Repository-mode push uses native **receipt profile 3**, isolated from legacy
  profile 1 and M1 profile 2. The receipt binds the original head, expectation,
  root and exact complete DMLL SHA-256; the sealed application intent additionally
  binds profile, canonical manifest digest and original endpoint.
- Missing-record negotiation works across different selected streams and across
  arbitrary matching native receiver objects, not only earlier transfers.
  Completion files are global within this new profile's external directory.

Only the named destination head is published. Fetch changes only its guarded
tracking ref, even for rewind/divergence, never any local head. Complete assembly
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

## Manifest and bounded inventory

A canonical ASCII manifest starts with:

```text
DMLM 2 ROOT COUNT TOTAL FRAME_BYTES STREAM_SHA256\n
```

Exactly `COUNT` rows follow in dependency-first stream order:

```text
KIND OBJECT_ID PIECE_SHA256 SIZE\n
```

`KIND` is the decimal native record tag 2–6; `OBJECT_ID` is 32 lowercase hex
digits; hashes are 64 lowercase hex digits. Other fields, canonical decimal
syntax, DMLL reconstruction and limits are the [M1 manifest bounds](full-sync.md#pieces-and-manifest):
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
missing/corrupt selected source staging. These are additional linear control
checks, not unchanged-record body downloads. Later offline inspect/apply uses
only the published local repository and needs no source or staging.
Missing native records do not count as availability. Damaged native or completed
external files reject; a missing external file must be obtained and verified
again. A stale or lying availability reply, or deletion/corruption after probing,
cannot authorize early refs or a partial import. Explicit caller repair of a
fixture-owned damaged file is not automatic protocol repair.

Payload/manifest traversal is streamed; native and application indices use disk.
The map capacities, scratch/stream copies, record-bounded buffers, allocation
qualifications and nonconstant mapped-page/SDK RSS caveats are the [full-sync
resource contract](full-sync.md#pieces-and-manifest). External pieces grow with
distinct staged/captured records, manifests with captured streams, native LMDB
with retained objects and receipts. There is no cache expiry, staging cleanup,
remote GC or automatic unrelated deletion.

## Filesystem and restricted SSH layout

Both require an initialized native repository. Only this profile uses:

```text
.dml-incremental-sync-v1/pieces/PIECE_SHA256
.dml-incremental-sync-v1/manifests/MANIFEST_SHA256
```

These immutable files are external staging, not LMDB entities or retention refs.
M1's `.dml-full-sync-v1/snapshots/...` availability is not queried or migrated.

The restricted endpoint uses the [existing OpenSSH deployment restrictions](ssh-transfer.md#deployment-informative),
but a dedicated forced command such as:

```text
restrict,command="/opt/dml/venv/bin/python -I -m daggerml.incremental_sync serve /srv/dml/project" ssh-ed25519 <key>
```

`SSH_ORIGINAL_COMMAND` must equal the incremental token exactly. Requests/replies
use the [JSON/binary framing](full-sync.md#filesystem-and-restricted-ssh), with
incremental-only bounds: ordinary requests and replies are at most 4096 bytes;
`has_batch` requests and replies are at most 64 KiB; only the `list_heads`
reply may be at most 10 MiB (10,485,760 bytes). Each bound includes the JSON
envelope and excludes the newline. `list_heads` requests retain the ordinary
4096-byte bound. Enumeration is not paginated: if the complete reply exceeds
10 MiB, the server sends a bounded terminal `invalid_bounds` error and exits
cleanly, without partial heads. A client rejects an oversized peer reply as a
transport failure and reaps the subprocess. These exceptions do not change
full-sync framing or the separate 1-MiB CAS `metadata.json` limit.

The first `capabilities` request requires this exact profile. Its base reply has
`profile`, `inventory_scope: typed-sha256`, `identity`, and the piece, manifest,
count and total bounds. New endpoints additionally advertise `features` containing
`has_batch` and `list_heads`, and `batch_max:256`. New clients accept an older
base-only reply and use scalar probes; unsupported head enumeration rejects
without guessing. Unknown/missing/extra fields otherwise reject. The additional
request is `{op: inventory, manifest_sha256: DIGEST}`, acknowledged with JSON
`null` only after materialization and snapshot close. `has`/`put`/`get` retain
kind/digest/size fields but require JSON **null** `scope` for both pieces and
manifests. The remaining select/tip/publish/lookup/close operations and conservative
lost-final-reply classification are unchanged. Neither token downgrades to the
other profile or to DMLB.

## CAS-store layout and integrity boundary

Incremental S3 dispatches through the separately installed `dml-remote-s3`, not
an SDK dependency of daggerml. Other CAS adapters use the same
[shared validator](remote-adapters.md#shared-repository-authority) and relative
key layout below. For S3, use a dedicated initially empty prefix in an existing
AWS S3 general-purpose bucket. The [legacy address and trusted-writer restrictions](s3-transfer.md#remote-and-layout)
apply; this application conservatively retains M1's 877-byte prefix bound.
Existing legacy/M1/unknown metadata rejects before any staging PUT.

| Key relative to prefix | Content |
| --- | --- |
| `metadata.json` | Bounded JSON with exactly `profile`, `inventory_scope: typed-sha256`, `version: 1`, `heads`, `receipts` |
| `pieces/PIECE_SHA256` | Immutable complete typed frame, shared across streams |
| `manifests/MANIFEST_SHA256` | Immutable canonical DMLM 2 manifest |

Head pointers contain root, manifest SHA-256 and stream SHA-256. Receipts retain
exact saved push intents. The [adapter checksum and CAS rules](remote-adapters.md#cas-store-mode)
apply; keys are global and **all published history is protected before any
staging PUT**:

1. Read bounded metadata and check the original destination guard.
2. Iterate every head pointer **and retained receipt intent**, including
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
   A metadata change after the captured snapshot, including another head, makes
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
this control scope and the bounded metadata object; no pruning is provided.

`--manifest-cache PATH` explicitly enables a durable **CAS publication-control**
manifest cache shared across fresh operation states. Files are locally rehashed
and remote checksum/size checked before use. Loss means reacquisition; corruption
rejects, never authorizes validation. Without this flag, fresh states can GET
unchanged historical control manifests. Fetch's selected manifest is still
captured into its own saved state. There are no hidden home-cache writes,
credentials in cache/state, or automatic cleanup. Changing the runtime cache path
cannot change a saved selection, guard, endpoint identity or receipt intent.

As in the [existing S3 trust boundary](s3-transfer.md#deployment-and-limits),
completed objects are immutable and retained: protocol writers do not delete,
overwrite, expire or roll back them. Arbitrary administrator deletion after a
checksum check is not supported. Metadata CAS is **not a cross-object transaction**.
Historical receipt lookup remains metadata-only even if payloads have been
removed out of protocol. No real AWS/IAM/TLS result follows from loopback tests.

## Commands

Use the [full-sync command operands and explicit remote selectors](full-sync.md#commands),
but invoke `python -m daggerml.incremental_sync`. The commands are `prepare`,
`push`, `fetch`, `resume`, `lookup`, `tip`, and restricted `serve`. Global
`--map-size`, `--ssh-config`, `--timeout`, and `--piece-budget` retain their
meanings. Optional global `--manifest-cache PATH` applies only to CAS stores;
filesystem, SSH, repository adapters and `serve` reject it before mutation. Use
`--backend NAME --target-json '{...}'` for plugin targets (without backend).
The existing `--repository`, `--host`, `--bucket`, `--prefix`, `--region` selectors
remain supported. Repeat global `--runtime-option KEY=JSON` for ephemeral adapter
options; none are persisted or sealed. Target JSON and legacy selectors cannot
be mixed. Targets use canonical remote-helper validation and credential/runtime
exclusions. No operation configures named remotes, merges, forces, deletes refs,
publishes multiple refs or transfers URI artifacts.

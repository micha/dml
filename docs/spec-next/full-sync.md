# Resumable full repository sync

## Authority boundary

This document owns the installed `python -m daggerml.full_sync` application,
its versioned filesystem, restricted SSH and direct AWS S3 workflows, external
staging, manifests and resume state. [Commit transfer](transfer.md#disk-backed-full-closure-transfer)
owns native DMLL validation/publication and its receipt profile;
[local repositories](repository.md) owns live LMDB objects, refs and collection.
Legacy DMLB, filesystem, SSH and S3 commands/profiles remain unchanged.
The separate [incremental profile](incremental-sync.md) owns cross-snapshot
missing-record negotiation; it does not alter this M1 exact-stream contract.
This application is frozen transitional compatibility under the
[entry-point lifecycle policy](README.md#transfer-entry-points-and-compatibility).
Its private `_sync_s3` implementation remains installed; new incremental S3
workflows use the [executable adapter](remote-adapters.md#standalone-aws-s3-adapter).

## Selection and publication

The explicit `dml-full-sync-v1` profile transfers the **complete typed closure**
of one immutable commit, including **every parent**, not just the current tree
or first-parent history. It is a full transfer, not receiver inventory or
missing-record negotiation between different snapshots.

- `prepare` captures the selected local ID in one native read snapshot into
  durable external pieces and a manifest. It never contacts a remote or selects
  a moving ref. A later push needs neither the source nor its refs/objects.
- Initial `fetch` captures a named remote head and requires its captured ID to
  equal the supplied selection. This check precedes opening the local receiver.
  The saved immutable manifest is used by subsequent `resume`; moving the
  original source head or collecting its old live objects cannot change it.
- Uploading, capturing or verifying a piece is **not publication** and creates
  no receipt. Filesystem/SSH staging is outside LMDB. Native final import
  independently validates the complete self-contained typed closure and checks
  the original destination expectation inside the **same write transaction**
  as insertion, named ref change and optional receipt. Old history cannot be
  repaired by the incoming closure. Stale guards reject; unrelated refs stay
  untouched. Same-tip requests still validate the closure and expectation.
- Push publishes only the named head and always requests a receipt using the
  caller's fresh operation ID. Fetch uses guarded tracking receive and **never
  changes a local head**, including a head with the same name. Fetch permits
  remote rewind/divergence subject to its explicit local tracking guard.
- No repository write transaction spans network I/O. Interrupted external
  staging is not published history, is not a live retention root, and is not
  invalidated by native GC. Native final import holds the writer lock through
  publication, so GC cannot intervene between its insertions and ref update.

Inspection and [guarded local apply](transfer.md#guarded-local-apply) remain
separate, offline operations. For example, use the existing
[`filesystem_sync.py inspect/apply`](../../README.md#inspect-and-apply-a-fetched-tip)
commands or `core.repo_apply_tracking` with the inspected tracking ID and an
explicit local head expectation. Apply does not negotiate or retry a transfer.
Its existing in-memory closure **metadata** traversal is not the disk-backed
transfer traversal; neither route buffers a complete payload bundle.

## Pieces and manifest

A piece is **one complete typed frame** from [DMLL v1](transfer.md#disk-backed-full-closure-transfer):
24 framing bytes followed by one packed record. Its name is lowercase SHA-256
of all those bytes. These are stable, independently verified record pieces,
not arbitrary offsets of a legacy monolithic bundle. Dependency-first ordering
is recorded in the manifest, without an in-memory manifest list. **Receiver
completion is scoped to the exact DMLL stream SHA-256**, not just the root or
piece hash. Another stream's pieces never count as this stream's progress:
a new receiver scope receives every selected frame even when its hashes match
another snapshot. This milestone deliberately provides no cross-snapshot
missing-piece inventory/negotiation. Stable hashes remain suitable for a future
incremental protocol.

The canonical manifest is ASCII with exactly this bounded header line:

```text
DMLM 1 ROOT COUNT TOTAL FRAME_BYTES STREAM_SHA256\n
```

It is followed by exactly `COUNT` lines of `PIECE_SHA256 SIZE\n`, in stream
order. Fields are single-space separated; IDs/digests are lowercase hex;
positive decimal numbers have no leading zeros. `ROOT` is 32 hex digits,
digests 64. `TOTAL` includes the 32-byte DMLL header; `FRAME_BYTES = TOTAL-32`.
The header plus manifest rows determines the exact reconstructed DMLL bytes.
Readers check manifest digest, row count, sizes, total and reconstructed stream
SHA-256 before native import; the native core independently checks encoding,
IDs, ordering, exact closure and old stored history.

| Bound | Limit |
| --- | ---: |
| Packed record | 16 MiB |
| Piece/frame | 16 MiB + 24 bytes |
| Frames | 16,777,216 |
| Complete DMLL stream | 1 TiB |
| Manifest | 2 GiB; each line at most 256 bytes |
| Intent/control JSON | 4096 bytes |
| Python payload copy block | 64 KiB |
| S3 metadata | 1 MiB before parsing and replacement |

Manifest hashing, reading, writing and iteration use disk and bounded blocks,
not a closure-sized Python list/dict. Temporary full streams and native validated
spools use disk. External complete pieces occupy approximately one stream's
payload; capture/reassembly and native import may temporarily need multiple
full disk copies, native scratch index space and destination LMDB growth.
Space exhaustion fails closed; it does not authorize deleting unrelated data.
There is no staging expiry or automatic cleanup API. A killed process may leave
its own temporary files as well as completed pieces.

Native traversal/index bounds and LMDB working memory are documented in
[the native file contract](transfer.md#disk-backed-full-closure-transfer).
The application opens local/scratch repositories with an explicit **4 GiB
virtual map** by default on 64-bit POSIX, or **256 MiB** on Windows/32-bit;
Windows LMDB can extend files to the map size. `--map-size BYTES` chooses
another capacity. The SSH
administrator chooses the endpoint's capacity. There is no automatic growth;
`map_full` requires explicitly reopening/retrying with sufficient capacity.
Encoded size, fixed payload buffers and virtual map size are **not a constant
total RSS guarantee**: mapped pages, LMDB spill bookkeeping, allocator behavior,
SDK imports and operating-system cache are separate. See recorded measurements
in [validation evidence](../full-sync-validation.md).

## Saved state and explicit resume

A caller-owned new `STATE` directory contains:

- `intent.json`: exact profile, action, target, selected root, expected tip or
  absence, stream and manifest digests, destination ref and operation ID (push),
  or local repository and tracking label (fetch).
- `seal.json`: hash of the canonical original intent. Changing an operand alone
  rejects before any endpoint mutation; editing these trusted files is not a
  supported way to change an operation.
- `binding.json`: the original intent hash, observed receiver identity, and
  receiving local repository identity for fetch. The binding is saved before
  payload mutation. Resume refuses a changed identity/profile/intent.
- `data/pieces/<sha256>` and `data/manifests/<sha256>`: immutable verified files.

Only a completed capture with saved intent/seal is a resumable checkpoint;
interruption during initial capture may require a new state directory while
retaining the original selected source. External residues alone do not encode
a complete operation.

The target is a canonical filesystem path, SSH alias, or S3 bucket/prefix/region.
No credentials or SSH configuration contents are copied into the intent. Supply
trusted SSH configuration at runtime; use Boto3's normal credential chain.
Filesystem/SSH identity hashes the receiver's canonical repository path and
`data.mdb` device/inode. It detects ordinary path replacement, not inode reuse
or hostile administrators. S3 identity is the exact bucket/prefix/region, **not
an incarnation identifier**; losing/restoring metadata or deleting/recreating
a bucket/prefix can lose receipts. These are trusted storage endpoints, not
protection against a malicious authorized writer.

Completed files are fsynced, exclusively installed without replacement, and
rehashed before reuse. An explicit `--piece-budget N` pauses after at most N
**new** payload pieces, before publication if work remains. A new process uses
the same state with `resume`; it skips completed, currently verified pieces.
A corrupt completed file rejects instead of silently trusting a progress bit.
A missing file must be obtained and verified again. Unfinished temporary names
are never completion evidence. File fsync plus directory fsync where supported
improves durability; power loss can still lose directory names on platforms
without directory fsync. Loss of a completion name requires revalidation and
possibly retransmission, never early publication.

Exact retries are explicit. No final publication request is automatically
resubmitted to hide ambiguity. `lookup STATE` reads only the saved push receipt,
without selecting a head, consulting graph objects or needing source/pieces.
The filesystem/SSH publication intent is the native DMLL receipt profile,
operation ID, ref, original expectation, selected root and exact DMLL SHA-256;
the canonical manifest digest additionally binds the resume plan. S3 receipts
bind the complete saved intent in metadata. Receipt success is **historical
publication acknowledgment**, not a claim about today's head or graph retention.
A missing receipt is only absence as of that read, not proof an earlier push
failed or that an in-flight write cannot commit. ID collision rejects. Keep
state and original target through an ambiguous result; do not change the guard,
operation ID or selection to recover it.

## Filesystem and restricted SSH

Both use an already initialized native repository. Completed external pieces
live under `.dml-full-sync-v1/snapshots/STREAM_SHA256/pieces/PIECE_SHA256` and
`.dml-full-sync-v1/manifests/MANIFEST_SHA256` in its directory, separate from
LMDB keys. Source-side capture can also retain an internal content-addressed
capture cache and hardlink its verified files into an exact captured stream's
namespace; that cache is not exposed as receiver availability across streams. Only the new protocol uses that directory. No native graph/ref change
occurs until the final guarded import.

The SSH client uses the same strict host-key, noninteractive authentication,
no-forwarding/no-PTY OpenSSH options as [legacy SSH](ssh-transfer.md#deployment-informative),
with a **different fixed token**, `dml-full-sync-v1`. Install a dedicated forced
command, for example:

```text
restrict,command="/opt/dml/venv/bin/python -I -m daggerml.full_sync serve /srv/dml/project" ssh-ed25519 <key>
```

The server requires `SSH_ORIGINAL_COMMAND` to match exactly, uses only the
administrator-configured repository, and never executes the token or client
paths. Apply the legacy deployment's restrictions to **every** authentication
path. The endpoint permits reading/pushing any head and querying repository-wide
receipts; it is not per-ref authorization. `--timeout` bounds each SSH session
(default 120 seconds), not source capture or local import; remote validation
also happens inside that session deadline.

One authenticated session carries bounded canonical JSON lines (maximum 4096
bytes excluding newline). A request is `{op: ..., ...}`. First request must be
`capabilities` with `profile`; its exact reply includes profile,
`progress_scope: stream-sha256`, identity and piece/manifest/count/total bounds.
An endpoint lacking the exact-stream completion capability is unsupported. Unsupported capability is refused before
staging mutation. No downgrade to DMLB occurs. Subsequent operations are `has`,
`put`, `get` (kind, digest, size, scope), `select` (ref, root), `tip` (ref), `lookup` and
`publish` (intent), then `close`. Unknown/missing/extra fields reject.

Each piece request requires the exact stream SHA-256 `scope`; manifests
require JSON `null` scope. Publication derives its scope independently from
the saved intent and verified manifest, never a preceding session setting.
`put` is followed by exactly the declared payload bytes, then an acknowledgment.
`get` replies with the bounded size followed by exactly that many bytes.
Other replies are `{ok: value}` or `{error: known_status, terminal: boolean}`;
terminal rejection ends the session, ordinary native rejection permits another
request. The client checks returned IDs/selections, exact framing, close reply,
EOF and clean SSH exit. A missing/malformed publication reply or nonzero exit
after submission is `outcome_unknown`, even if publication committed. A failed
prepublication exchange is a transport failure, not a receipt.

## AWS S3

Use a **dedicated initially empty prefix** in an existing AWS S3 general-purpose
bucket, with the [legacy S3 address restrictions and trust assumptions](s3-transfer.md#remote-and-layout),
except this profile limits the ASCII prefix to **877 bytes** so the longest
stream-scoped piece key fits S3's 1024-byte key limit. Longer prefixes reject
before capture or network access; the legacy profile's limit is unchanged.
This is an explicit **incompatible new prefix profile**, not an implicit migration
or fallback. Existing legacy/unknown metadata, including metadata without the
exact `progress_scope: stream-sha256` capability, is refused before uploading
any piece. No bucket provisioning, listing, multipart upload, deletion, resources,
real AWS endpoint override or remote garbage collection is provided.

| Key relative to prefix | Content |
| --- | --- |
| `metadata.json` | Bounded JSON: `profile: dml-full-sync-v1`, `progress_scope: stream-sha256`, `version: 1`, `heads`, `receipts` |
| `snapshots/<stream-sha256>/pieces/<piece-sha256>` | Immutable complete frame; completion belongs only to this exact stream |
| `manifests/<sha256>` | Immutable canonical manifest |

A head pointer contains exactly `root`, `manifest_sha256`, `stream_sha256`.
Receipts map operation IDs to exact saved push intents. Readers reject malformed
metadata and preserve **all** unrelated heads and receipts when publishing.
Only `404 NoSuchKey` from metadata GET means uninitialized; permissions, missing
bucket and other errors do not. Metadata and its opaque ETag are from one GET.

Pieces/manifests use conditional `PutObject(IfNoneMatch='*')`, full-object
SHA-256 checksums and bounded independent full GET readback, including after a
conditional collision. They are never overwritten. Completed immutable remote
pieces can be revalidated on resume using `HeadObject(ChecksumMode='ENABLED')`
with exact full-object SHA-256 and length, **without retransferring their bodies**.
HEAD/GET/PUT keys include the exact captured stream; there is no global piece
availability query or cross-stream missing-piece optimization. Old and candidate
validation use their own pointer's stream namespace. Fetch reuses rehashed local
completed pieces without requesting their bodies.
Missing/corrupt content fails before publication or is explicitly reacquired.

Before publication the client checks the saved guard against one metadata
snapshot, obtains/validates the old committed full closure in scratch LMDB,
then applies native guarded import of the candidate. It rechecks remote immutable
object existence/checksums even when local payloads were cached. Only after
complete validation does one metadata `PutObject` publish the new head and
receipt together, using the snapshot ETag `IfMatch` (or `IfNoneMatch='*'` for
initial creation). A concurrent metadata change, even an unrelated head, loses
that CAS rather than overwriting it. On definite `409/412`, one read may find an
exact historical receipt; otherwise the original guard is checked and the
command reports stale/conflict. There is **no automatic CAS resubmission**.
Uploads and losing CAS operations may leave unreferenced staging objects.
Network/unknown final PUT results are `outcome_unknown`, not success or a hidden
retry. Receipt lookup reads metadata only, never manifests or pieces.

The optional installed Boto3 SDK must support conditional PUT and HEAD checksum
mode. It uses one SDK attempt, normal credentials/TLS and the caller's exact
region; redirects and configured endpoint overrides are refused. IAM needs
GetObject/PutObject for these key families; HEAD uses GetObject permissions,
and checksum reads can require KMS permissions. As with legacy S3, distinguishable
NoSuchKey responses require appropriate bucket permissions. No local loopback
validation establishes AWS service behavior, IAM, TLS or production deployment.

## Commands

Global options precede the subcommand: `--map-size BYTES`, `--ssh-config PATH`,
`--timeout SECONDS`, `--piece-budget N`. `EXPECTED` is `absent` or a 32-digit ID.
A remote selector is exactly one of:

- `--backend filesystem --repository EXISTING_REPOSITORY`
- `--backend ssh --host HOST_ALIAS`
- `--backend s3 --bucket BUCKET --prefix PREFIX --region REGION`

| Command | Effect |
| --- | --- |
| `prepare SOURCE SOURCE_ID STATE REF EXPECTED OPERATION_ID REMOTE_SELECTOR` | Offline capture and new exact push state; never overwrite state. |
| `push STATE` | Explicit original push/retry; historical receipt may acknowledge without payload. |
| `fetch STATE SOURCE_ID LOCAL_REPOSITORY REMOTE_LABEL REF EXPECTED REMOTE_SELECTOR` | Capture selected source head, save new state, receive only the tracking ref. |
| `resume STATE` | Continue the exact saved push or fetch in a new process, without reselecting. |
| `lookup STATE` | Read historical exact push receipt without source or payload. |
| `tip REF REMOTE_SELECTOR` | Observe a head ID; not a reservation or full closure integrity scan. |

Success prints one lowercase root ID. Failure exits nonzero with a status
including `paused`, `unsupported_profile`, `invalid_state`, `integrity_error`,
`map_full`, transport errors or `outcome_unknown`. No command merges, forces,
executes snapshots, transfers URI-addressed artifacts, provisions resources,
configures named remotes or negotiates missing records across snapshots.

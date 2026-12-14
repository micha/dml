# Executable remote adapters

## Authority boundary

This document owns the installed `daggerml.remote_adapter` executable protocol,
subprocess lifecycle, shared CAS publication/administration, and standalone `dml-remote-s3`
IO adapter. [Native endpoints](endpoint.md) own transport-neutral protocol validation
and repository-server dispatch. [Native synchronization](sync.md) owns source
selection and captured-intent action ordering, bounded missing-piece planning,
original-snapshot publication transitions and shared first-write/reply/closure
aggregation. [Native CAS](cas.md) owns metadata parsing, copied identity and bounded
callback-driven closure planning. [Saved-operation identity](operation.md) owns intent/seal/binding/state
codecs and receipt-intent identity. [Incremental sync](incremental-sync.md) owns manifests,
selection and native publication. [Repository metadata](repository.md#named-remotes)
owns saved named remotes; [native structured data](structured.md) owns canonical
JSON and offline target schemas. The unified [`dml` CLI](cli.md) is the public sync entry point.

The installed `_sync_driver` interpreter executes typed actions over repository
or retained per-record CAS adapters. CAS preflight and publication receive the
same native snapshot and original ETag; the IO bridge rejects a missing or changed
preflight rather than falling back to a fresh guard. A transient first-write hook
uses native operation classification and runs only at the actual publication
request write, after local candidate validation. Adapter spawning, pipes,
deadlines and reaping stay in the host; no repository or scratch transaction
spans these actions. The [native driver contract](sync.md#transport-neutral-driver)
is authoritative for their ordering and outcome rules.

## Discovery, targets and trust

`filesystem` uses in-process `LocalEndpoint`; `ssh` uses stdlib OpenSSH. Every
other incremental backend, **including `s3`**, MUST resolve with
`shutil.which('dml-remote-' + backend)`. Backends MUST satisfy the native ASCII
name grammar `[A-Za-z0-9][A-Za-z0-9._-]{0,127}`. The driver executes `[executable]`
without a shell, arguments or a derived path. PATH and installed adapters are
trusted code, not a sandbox. `daggerml` has no third-party runtime dependencies.

A target follows the [native structured target rules](structured.md#remote-target-rules).
Backend is a separate selector; reserved runtime/credential fields reject
recursively only inside target subtrees, not general protocol documents.
Built-in filesystem/SSH/S3 schemas are checked offline; other schemas are checked
by the adapter handshake. Python
[descriptor construction and lazy ref selection](python.md#typed-remote-definitions-and-lazy-selectors)
never perform that handshake or discover an executable. Credentials and
runtime options MUST NOT be saved in remote definitions, intent seals or binding
files. Runtime options MAY vary between explicitly resumed sessions; they MUST
NOT change endpoint identity. Arbitrary plugin-specific secret field names
cannot be inferred by the driver: adapter authors/callers own this boundary.
The complete capability request (including target and runtime options) must fit
the single-header bound. A target that fits the 4096-byte metadata storage bound
can still be too large for that request; it fails cleanly before staging.

## Framing and lifecycle (normative)

Each session runs exactly one long-lived binary child with stdin/stdout pipes;
stderr is diagnostic only. One deadline covers spawn-completed handshake,
operations and clean close. Timeout kills the process. Every completion, framing
error, transport error, interruption and timeout MUST close pipes and reap the
child; failures MUST NOT trigger automatic publication retries.

Requests use [canonical JSON](structured.md#canonical-json) objects followed by
`\n`. The standalone S3 adapter retains an independent stdlib codec and parity
vectors, not a dependency on libdml.
Replies are exactly `{"ok":VALUE}` or `{"error":STATUS}`. Duplicate members,
noncanonical encodings, unknown statuses/fields, stdout noise, overlong headers,
truncation and unexpected process exits reject. All request headers and replies
are at most 4096 bytes (excluding newline), with only these exceptions:
`has_batch`/`head_batch` requests and replies are at most 64 KiB;
`select_batch`/`publish_batch`/`lookup_batch`/`recover_select` requests and replies are at most
256 KiB; scalar `publish`/`lookup` requests also allow 256 KiB for the same
saved-operation identity (their replies remain at most 4096 bytes);
`prune_receipt` requests, `inspect_receipt`/`staging_inspect` replies and `list_page` replies are at most
1 MiB; `list_heads`/`list_refs`/`list_receipts` replies are at most 10 MiB.
Listing requests retain the 4096-byte bound.
An overlong wire reply is a transport failure, not a framed rejection.
Payloads are **exactly** the declared raw binary length,
without delimiters; embedded newline/JSON/NUL bytes have no framing meaning.
Payload transfers use at most 64-KiB copy blocks; whole manifests are not buffered.

The first request MUST be:

```text
{op: capabilities, protocol: dml-remote-adapter-v1, backend: NAME,
 target: OBJECT, runtime_options: OBJECT}
```

The capability reply MUST have precisely the fields below, the exact protocol,
a stable `identity` (opaque lowercase 64-hex, or a native `posix:`/`windows:`
prefix followed by lowercase 64-hex), unique known feature names and all required
limits. Repository limits MUST exactly equal `piece_max:16777240`,
`manifest_max:2147483648`, `count_max:16777216` and `total_max:1099511627776`;
CAS limits MUST support at least a 2-GiB object and 1-MiB metadata.
`batch_max` MUST be the integer 256 in either mode. No staging or publication is
allowed before this validation. Omitted, unknown or mixed declarations and
scalar-only peers reject with `unsupported_profile`; there is no downgrade.

The host reports validated request/reply and process-closure events to the
[shared native outcome reducer](sync.md); it retains no separate publication
attempt/outcome state. Python still owns pipes, deadlines, termination and reaping.
A successful session ends with `{op:close}`, reply `{ok:null}`, stdin close,
stdout EOF and child exit status zero. An operation acknowledgment is not final
until this clean end. Before any publication request is sent, malformed framing,
EOF, timeout or nonzero exit reports `transport_error`. From the first attempted
write of `publish`, `publish_batch`, `prune_receipt`, `prune_receipts_older_than`, `delete_head`, `delete_tag`, `delete_object`, `gc_collect`, `staging_cleanup` or `cas_metadata`, **any** protocol/transport/close/exit failure
reports `outcome_unknown`, even after a plausible success or rejection reply.
Recognized framed rejections are authoritative only after clean close. An
unconfirmed/absent receipt does not establish that publication failed.

## Repository mode

Capabilities:

```text
{protocol, mode: repository, identity,
 limits: {piece_max, manifest_max, count_max, total_max, batch_max},
 features: [has_batch, list_heads, push_receipts, atomic_batch,
            head_delete?, tag_delete?, force_push?, receipt_expiry?, reachable_recovery?, native_gc?, staging_admin?],
 ref_kinds: [head, tag]}
```

The mandatory `ref_kinds` field MUST be exactly `["head","tag"]`.
`has_batch`, `list_heads`, `push_receipts` and `atomic_batch` are mandatory features;
all other listed features remain independently optional permissions. Missing
mandatory support rejects negotiation, not only a later tag or batch operation.
A tag intent MUST retain explicit `kind:"tag"` descriptors, typed pointers and
absent-only put guards. Head intents and RPCs remain head-only. Equal names never
alias. The server MUST implement the native create-only tag and guarded tracking
boundaries, not route tags through head publication.

The repository/server owns native all-parent closure validation, head
fast-forward/create-only tag publication, atomic guards and exact historical receipts. The adapter MUST
implement these requests (field names are normative; braces below omit `op`):

| Operation | Request fields | `ok` value |
| --- | --- | --- |
| `tip` | `ref` | lowercase head commit ID |
| `tip_tag` (typed refs) | `ref` | lowercase tag commit ID |
| `list_heads` | none | object mapping head names to commit IDs |
| `list_refs` (typed refs) | none | exactly `{heads: HEADS, tags: TAGS}`, separate name-to-ID maps |
| `delete_head` (optional) | `ref, expected` | `null` after guarded native commit |
| `delete_tag` (typed refs, optional) | `ref, expected` | `null` after guarded native tag commit |
| `select` | `ref, root` | head `{root, manifest_sha256, stream_sha256}` |
| `select_tag` (typed refs) | `ref, root` | tag `{root, manifest_sha256, stream_sha256}` |
| `inventory` | `manifest_sha256` | `null` after read snapshot closes |
| `has` | `kind, digest, size` | boolean |
| `has_batch` | `kind, items:[{digest,size}]` | ordered boolean list |
| `put` | `kind, digest, size`, then bytes | `null` |
| `get` | `kind, digest, size` | `{size}`, then bytes |
| `publish` | `intent` | exact intent root |
| `lookup` | `intent` | exact historical root, or `not_found`/collision rejection |
| `select_batch` (`atomic_batch`) | `updates` | `{roots,pointers,manifest_sha256,stream_sha256}` for one native union |
| `publish_batch` (`atomic_batch`) | `intent` | `{heads:{name:ID},tags:{name:ID}}` for non-delete descriptors |
| `lookup_batch` (`atomic_batch`) | `intent` | same exact historical batch result, or `not_found`/collision rejection |
| `recover_select` (`reachable_recovery`) | `ref_kind, ref, root, stream_sha256, manifest_sha256, updates` | exact single selection or batch union/pointers |
| `gc_inspect` (`native_gc`) | none | `{report,stats,clean}` |
| `gc_collect` (`native_gc`) | none | `{removed}` after atomic native commit |
| `staging_inspect` (`staging_admin`) | none | exact external staging report |
| `staging_cleanup` (`staging_admin`) | `expected, quiescent` | `{path,removed_files,removed_directories,removed_bytes}` |
| `list_receipts` | none | ordered receipt inspection array |
| `inspect_receipt` | `operation_id` | receipt inspection record |
| `prune_receipt` | `operation_id, token` | `null` after exact guarded commit |
| `prune_receipts_older_than` (optional) | `cutoff` (uint64 epoch seconds) | nonnegative removed count |

`kind` is `pieces` or `manifests`; `size` MAY be null for unknown read/probe size.
Digest/ID checks and complete downloaded SHA-256 verification remain independent
in the driver. `has_batch` uses 1–256 items, with exact reply count/type/order.
Clients MUST NOT emulate a missing batch operation with scalar `has` calls or
infer a missing head enumeration.
The complete encoded `list_heads` or `list_refs` reply envelope MUST fit the
10-MiB reply bound.
This is separate from CAS-store `metadata.json`'s unchanged 1-MiB bound.
If it cannot, the adapter MUST reply `{"error":"invalid_bounds"}` and support
clean close; only after clean close is this rejection authoritative.

The mandatory `atomic_batch` feature authorizes the
[atomic batch contract](incremental-sync.md#atomic-typed-batches), never emulation
with sequential single-ref operations. `updates` is a bounded typed descriptor
array; selection checks every requested kind/name against its exact target in
one read snapshot. Batch source selection/staging is not publication. Publication
and one complete-descriptor DMLP v1 receipt share a native writer; clean close is required before any
caller tracking ACK. Batch lookup is metadata-only and cannot silently expire
receipts. Ordinary single-ref wire verbs and profiles are unchanged.

`force_push` advertises guarded heads-only non-fast-forward publication;
clients MUST reject missing support before source capture or staging.
Batch deletion likewise requires each selected kind's `head_delete` or
`tag_delete` permission before source capture or staging.
`receipt_expiry` advertises `prune_receipts_older_than`, with inclusive cutoff
and one atomic native transaction. Both are also explicit restricted-SSH features.
Native server TTL is administrator-configured and disabled by default; CAS
policy and expiry semantics are owned by
[incremental sync](incremental-sync.md#guarded-force-push-and-receipt-expiry).
The mandatory `push_receipts` feature includes inspection, listing and guarded
pruning; it does not imply `receipt_expiry` permission. Records and opaque exact-value tokens
follow the [receipt inspection contract](cli.md#push-receipt-inspection-and-guarded-pruning).
Enumeration MUST be complete, sorted and unique and fit the 10-MiB envelope;
otherwise return bounded `invalid_bounds` without partial results. Pruning MUST
compare exact validated stored identity in the same atomic write as deletion,
without head/object/staging/unrelated-receipt mutation. No automatic retry,
tombstone or cancellation is implied; IDs remain permanently caller-unique.

### Reachable recovery and native maintenance

`recover_select` requires the separate `reachable_recovery` capability. Single
requests use `ref_kind:head|tag`, the original valid `ref`, exact `root` and null
`updates`. Batch requests use null `ref_kind`, `ref`, `root` and the saved typed
`updates` array. Both include exact saved stream and manifest SHA-256 digests.
The server MUST authorize **all distinct roots** from live head/tag ancestry and
export in one read snapshot, never grant arbitrary historical-object access.
The returned single pointer or batch `{roots,pointers,manifest_sha256,stream_sha256}`
MUST match saved selection exactly. See the
[reachable recovery contract](incremental-sync.md#reachable-only-wire-fetch-recovery).

`native_gc` and `staging_admin` are independent, administrator-enabled grants,
not routine-sync capabilities. Missing support returns `unsupported_profile`
before mutation; servers MUST independently enforce the grants. Restricted SSH
uses the same RPC fields and `serve --allow-gc` / `--allow-staging-cleanup` flags,
both disabled by default. Filesystem endpoints need no wire grant.

GC inspection validates exact native integrity/statistics fields and a consistent
`clean` boolean. Collection returns only a nonnegative integer `removed`, after
one integrity-checked native transaction. Native receipt records do not pin
objects. Staging inspection uses a bounded 1-MiB reply; cleanup requires the
exact 64-hex token and boolean `quiescent:true`. It uses the same sorted report,
closed grammar and partial-failure/reinspection rules as
[local sidecar administration](incremental-sync.md#external-staging-administration).
The [native maintenance contract](incremental-sync.md#remote-native-maintenance)
owns atomicity, open-handle guards and retention. Neither mutation creates a
receipt or permits automatic retry after ambiguity. CAS mode rejects native
maintenance/staging features and retains its separate guarded GC protocol.

### Guarded head deletion

`head_delete` advertises the repository-mode `delete_head` RPC. Both fields are
required: `ref` is a valid native name and `expected` is exactly 32 lowercase
hexadecimal digits, never null or `absent`. Missing support MUST return
`unsupported_profile` before mutation. The server MUST use one native
`txn_ref_delete_expected` write transaction, including dangling 16-byte targets;
absence is `not_found`, mismatch `invalid_state`. It MUST NOT emulate deletion by
publishing a replacement commit or changing tracking/receipt/object/staging rows.
The [incremental deletion contract](incremental-sync.md#guarded-remote-head-deletion)
owns selection, concurrency, side-effect and ambiguity rules.

CAS stores need no new capability or low-level verb. `ObjectStoreEndpoint`
forwards one metadata body/ETag to the
[native metadata-only administration service](cas.md#metadata-only-receipt-and-ref-administration),
which requires exact
`heads[ref].root == expected`, removes only that head entry and attempts exactly
one `cas_metadata` with the observed ETag. It preserves `heads:{}` after deleting
the last head, all profile fields, other heads, every tag and every receipt. Deletion is
metadata-only; unavailable payload does not block removing an exact head.
A definite lost CAS permits one metadata reread: absent selected head is
`not_found`, changed root is `invalid_state`, unchanged matching root is
`conflict`. There is no second CAS or stale-snapshot overwrite.

Removing a head releases only that live-head preflight pin. Every surviving head
and retained receipt still protects its publication from later repair; deletion
never bypasses subsequent all-published preflight. Pruning a retained receipt is
a separate exact-token operation. No immutable data or staging is deleted.
S3 head deletion uses the existing conditional `PutObject` on `metadata.json`;
it never invokes listing or `DeleteObject`, or requires deletion permission.

### Guarded tag deletion

`tag_delete` separately advertises repository-mode `delete_tag`; it requires the
exact typed-ref capability as well. `head_delete` and typed tag publication do
not imply deletion support. The request/response fields and guard format match
`delete_head`, but the server MUST call `txn_tag_delete_expected` in one write
transaction and MUST NOT change equal-named heads, other tags, receipts, objects
or staging. Missing support rejects before sending mutation. Selection, local
isolation and unknown-outcome/no-retry rules are owned by the
[incremental tag deletion contract](incremental-sync.md#guarded-remote-tag-deletion).

CAS stores require no new low-level feature or verb. Shared orchestration forwards
one metadata body/ETag to the [native administration service](cas.md#metadata-only-receipt-and-ref-administration),
which requires `tags[ref].root == expected` and removes
only that tag entry, then attempts one `cas_metadata` using the original ETag.
It MUST preserve `tags:{}` after the last tag, every head, other tag, receipt and
profile field. Payload is not read or deleted. After a definite CAS loss, one
metadata reread reports `not_found` for absence, `invalid_state` for a changed
root or `conflict` for an unchanged matching root, never another write.
S3 uses the existing conditional metadata `PutObject`, with no listing,
`DeleteObject` or additional deletion permission.

## CAS-store mode

Capabilities:

```text
{protocol, mode: cas-store, identity, checksum: sha256,
 limits: {object_max, metadata_max, batch_max},
 features: [head_batch, get_range?, list_page?, delete_object?]}
```

`head_batch` and all immutable/metadata verbs below are mandatory. `get_range`
is optional and authorizes inclusive ranged immutable GETs; existing per-record
synchronization does not require it. Repository-mode declarations are unchanged.
`list_page` and `delete_object` MUST be advertised together or both omitted;
they remain optional CAS GC permission, not a repository-mode feature.
Keys are relative to the selected target; metadata verbs always address
`metadata.json`. The driver uses `pieces/DIGEST` and `manifests/DIGEST`.

| Operation | Request fields | `ok` value |
| --- | --- | --- |
| `head` | `key` | `{exists:false}` or `{exists:true,size,sha256}` |
| `head_batch` | `keys` | ordered list of `head` values |
| `get` | `key`, optional `range:[start,end]` | `{size,sha256}`, then bytes; absent is `not_found` |
| `put_immutable` | `key,size,sha256`, then bytes | `{created:bool}` |
| `get_metadata` | none | `{exists:false}` or `{exists:true,etag,size}`, then bytes |
| `cas_metadata` | `expected_etag,size`, then bytes | `{published:bool}` |
| `list_page` (optional) | `continuation,limit` | `{objects:[{key,size}],continuation}` |
| `delete_object` (optional) | `key` | `null` after one acknowledged deletion |

Immutable puts MUST be create-only (`If-None-Match:*`), never replacement.
`created:false` requires independent exact full GET readback, just like creation.
HEAD, full GET and PUT checksum claims MUST describe full-object SHA-256, not
multipart/composite checksums or opaque ETags. Ranged GET uses the slice SHA-256. Batch bounds/order match repository mode; missing
batch support rejects rather than falling back to scalar HEAD. Metadata GET returns one consistent body/ETag pair. The ETag is opaque,
quoted printable ASCII, at most 256 bytes; null expectation means required
absence. CAS MUST perform exactly one conditional write against the original
ETag. `published:false` is a definite conditional conflict; `write_rejected` is a
definite unretried recognized 4xx. Ambiguous writes report `outcome_unknown`.

### Optional ranged reads

A full GET request is exactly `{op:"get",key}`. With advertised `get_range`, it
MAY instead be exactly `{op:"get",key,range:[start,end]}`. Both bounds MUST be
uint64 integers, not booleans, with `0 <= start <= end` and
`end-start+1 <= 2147483648`. Null, reversed, suffix, open-ended and partial
ranges reject. Metadata GET never accepts a range; unknown fields reject.
The success envelope remains `{ok:{size,sha256}}`, followed by exactly `size`
bytes, but size and digest describe only the requested slice. The host verifies
that size equals `end-start+1` and hashes the complete payload.

The host API is `SubprocessBlobStore.get(key,stream,limit,*,range=None)`;
`None` retains full GET and a two-element list or tuple selects a range. Missing
`get_range` rejects before sending a ranged request. These additive transport
operations do not change the active per-record CAS layout or PUT readback policy.

### Optional collection IO

The paired `list_page` and `delete_object` features are required for explicit CAS
GC. If both are absent, collection returns `unsupported_profile`, never an inferred
inventory or unconditional fallback. Routine push/fetch/tip/head enumeration/lookup/receipt
administration/head/tag deletion MUST NOT invoke either operation.

`list_page` enumerates the **entire** selected namespace, including
`metadata.json` and foreign keys, not only recognized immutable objects. `limit`
is an integer 1–128; replies contain at most that many objects and fit the 1-MiB
canonical envelope. Keys are nonempty, NUL-free UTF-8 strings of at most 1024
bytes. Sizes are integers 0–9223372036854775807. Keys MUST be strictly ascending
by UTF-8 bytes within and across pages; duplicate/unordered keys reject.
Continuation is null initially and on completion, otherwise 1–2048 nonspace
printable ASCII characters. A truncated page MUST be nonempty and advance to a
previously unseen token. Continuation tokens are opaque, not keys or paths.
The shared engine also checks cross-page ordering and token cycles with a disk
index. Unknown names, including traversal-looking relative names, are inventory
findings that block collection, never deletion operands.

`delete_object` accepts **only** exact `pieces/<64 lowercase hex>` or
`manifests/<64 lowercase hex>`. Both client and adapter MUST reject all other
operands, especially `metadata.json`, before sending a deletion. One request
performs one service deletion without retry; null acknowledges only that request,
not an atomic sweep. Missing replies, malformed responses and failed close remain
`outcome_unknown`. No batch result may imply unconfirmed removals.

### Shared repository authority

`_object_store.ObjectStoreEndpoint` delegates strict metadata/ETag parsing,
target-bound receipt identity, bounded typed closure validation, push expiry,
absent-only staging, original-ETag publication, metadata-only receipt/ref
administration and guarded GC to the installed [native CAS service](cas.md). Python supplies
bounded cache/transport callbacks; it does not implement a second publication or
administration policy. Receipt inspection, listing, exact pruning, inclusive age
pruning, TTL configuration and exact-ID head/tag deletion require only metadata
GET/CAS permissions, never `list_page` or `delete_object`. The separate GC
inventory and sweep retain their explicit permission boundary. Its sole accepted metadata shape remains
`dml-cas-typed-refs-v1` version **1**; this changes authority, not layout.
Manifests are ref-kind agnostic. A missing metadata object is initialized by
successful publication or explicit CAS receipt-TTL policy configuration.

Each receipt is exactly `{intent,created_at}` under its matching operation-ID
key; the native [receipt-intent codec](operation.md#cas-receipt-identity) validates
a complete push intent with `local:null` and an unsigned 64-bit timestamp.
Every per-kind/root pointer participates in preflight and full-closure GC
retention. Previous layouts (including metadata version 2), unknown fields,
omitted kinds and mixed identities reject before staging without migration,
upgrade or mutation. Malformed retained receipt fields or foreign-target identity
are `integrity_error`; invalid caller intents remain `invalid_argument`. Every
operation requires the sole [DMLM v1 grammar](manifest.md). Older clients cannot
interpret or overwrite this layout through a conforming shared engine.

Before any staging PUT the native service checks **all** published heads, tags
and every retained historical receipt, using verified manifests, bounded private
LMDB deduplication and complete typed scratch import. Transport callbacks run
without an open repository or scratch transaction. The distinct typed root plan
is bounded to 256; larger complete plans reject, never truncate.
Distinct piece HEADs are issued in groups of at most 256.
The explicit manifest cache is rehashed locally and independently checked remotely.
Every immutable PUT receives an independent full GET readback.

Before metadata CAS the driver reconstructs complete old/candidate DMLL streams,
then rechecks remote availability, exact size and full-object SHA-256 for every
candidate and old-manifest piece, even for locally reused records. These final
piece rechecks use mandatory `head_batch` in groups of at most 256;
manifest probes remain scalar.
Missing or invalid published pieces MUST NOT be repaired by staging or publication.
Scratch native LMDB validates complete all-parent closure and byte agreement;
heads additionally require all-parent fast-forward unless the exact intent has
`force: true`; force still requires an exact expected head and validated old closure. Tag publication uses the
native create-only tag/receipt import in a disposable repository and requires
remote absence even for a fresh same-tip operation. The metadata CAS publishes
only the selected typed pointer plus its complete kind-bound receipt atomically,
preserving every unrelated head/tag and every unexpired receipt from the observed
snapshot. Opt-in TTL pruning is atomic with this CAS and excludes the new receipt.
The successfully preflighted metadata body/ETag is retained for this publication;
a writer between preflight, staging and publication MUST NOT be silently adopted.
The final CAS uses that original ETag once. A direct publication without a prior
preflight first establishes the same native validated plan. No native write
transaction spans network I/O. A lost publication CAS is terminal conflict,
without a metadata reread, newer-ETag adoption or hidden retry. Administrative
ref/receipt mutations retain their separate contracts below. Lookup is
metadata-only and requires the **entire** saved
intent including kind, even after ref removal/advancement or payload removal.
Neither a same-ID head nor a different-kind operation-ID collision authorizes tag
recovery. Typed fetch selects an exact remote tag pointer and imports only guarded
local tracking tags; it never adopts or mutates a local tag/head. These rules are shared by
all CAS adapters, not reimplemented in cloud SDK packages.

CAS receipt inspection/listing reads bounded metadata only. A prune token is the
complete canonical stored receipt bytes (hex encoded), including target, ID,
force mode and timestamp. Retry matching excludes only `created_at`.
Pruning reads one body/ETag, validates exact selected intent bytes, removes only
that row, and attempts one original-ETag CAS. Success reclaims metadata capacity
and that receipt's historical preflight pin; it never changes live heads/tags or
immutable files. A definite lost CAS permits one reread: absence is `not_found`,
a different value `invalid_state`, an unchanged matching row `conflict`.
There is no stale-snapshot overwrite or hidden CAS retry. Ambiguous CAS/close
remains `outcome_unknown`. Removing a receipt does not authorize live-head/tag repair
or itself collect remote objects. Inspection success is historical acknowledgement
only; pruning relinquishes it, not proof of original failure or permission to reuse IDs.

Explicit collection is a separate shared-engine operation under the
[CAS GC retention/quiescence contract](incremental-sync.md#explicit-cas-garbage-collection).
It MUST refuse absent or invalid `metadata.json`, never treat absence as an empty
initialized store. The [native GC service](cas.md#guarded-gc-planning-and-execution) owns a disposable,
bounded LMDB inventory for the complete ordered namespace and continuation-token
deduplication, reusing native manifest/piece indexing and scratch-import validation.
It uses the fixed native index-map ceiling with no growth or SQLite fallback.
**Every** head, tag and retained receipt is a full all-parent closure root,
including receipt-only history after live ref
removal. Pruning a receipt cannot release a surviving head/tag pin. Inspection
reports separate `heads`, `tags` and `receipts` counts. Every live manifest is downloaded and
hashed, matched to its pointer, and parsed completely; conflicting typed identities
reject. Every distinct live piece is downloaded in bounded blocks, SHA-256/size
checked, disk-spooled and matched to its typed frame header. No durable manifest
or payload cache can substitute for remote verification. Each distinct manifest's
ordered DMLL stream is reconstructed, its stream digest checked, and its complete
all-parent closure/root independently imported into a fresh scratch native
repository before **any** deletion. Scratch capacity follows CLI `--map-size`;
capacity/storage failure rejects without deletion.

The inspected token binds target, metadata ETag/content and the complete ordered
key/size inventory. Execution repeats the full scan/validation, requires that exact
token, and rereads metadata after validation, before each one-key deletion and at
completion. Observed ETag drift/disappearance rejects without adopting a new guard.
This is not a cross-key transaction or a lock. Foreign names block all deletion;
only unreachable exact immutable keys are candidates, never `metadata.json`.
Counters on successful completion describe acknowledged calls and listed logical
bytes, not physical space recovered. Any failure can leave a partial sweep; no
success counts are emitted until clean adapter close. Native plan inspection
retains the exact acknowledged partial count/bytes and a disk-backed per-key
accessor without counting an uncertain final deletion. Python attaches numeric
partial evidence to the primary exception as `gc_report`; it does not replace
that failure with a success report. Reinspect explicitly.

## Standalone AWS S3 adapter

`adapters/dml-remote-s3` is separately packaged with console script
`dml-remote-s3` and dependency `boto3>=1.35.69,<2`; it imports neither daggerml nor
libdml. Install it in a separate environment and put its executable on trusted
PATH. Target is exactly `{bucket,prefix,region}` with the incremental 877-byte
prefix bound. Runtime option `head_workers` is an integer 1–32 (default 8).
Credentials use Boto3's ordinary provider chain, external to target/state.

The adapter uses bounded ordered `ThreadPoolExecutor` HEAD batches, seekable disk
spools for exact streaming PUT/GET, full-object or ranged-slice SHA-256, conditional IfNoneMatch /
IfMatch, a single SDK attempt, 10-second connect and 120-second read timeouts.
Configured endpoint URL overrides are ignored; region/HTTP redirects are rejected.
S3 advertises exactly `[head_batch,get_range,list_page,delete_object]`. Its
`S3Store.get(key,output,metadata=False,byte_range=None)` sends SDK
`Range="bytes=start-end"` for a ranged immutable read. Full GET requires HTTP
200 without ContentRange. Ranged GET requires HTTP 206 and exact
`ContentRange="bytes start-end/total"`, with `end < total <= 2147483648`, exact
slice ContentLength and no truncated or extra body bytes. The adapter hashes
and disk-spools the complete response in at most 64-KiB blocks, closes the SDK
body, then flushes and rewinds the spool before emitting a success header.
SDK read/close, response validation and spool setup/write/flush/rewind failures
therefore emit no success header. Later spool/output transfer or cleanup errors
invalidate the provisional frame through failed session closure. Range never
applies to metadata.
Only definite `NoSuchKey` denotes GET absence; checksum HEAD additionally accepts
S3's ordinary HTTP 404 / `404` code. On conditional `IfMatch` metadata CAS
writes, unretried HTTP 404 `NoSuchKey` also denotes a definite conditional
mismatch (`published: false`), matching AWS S3's missing-target `If-Match`
behavior; `NoSuchBucket`, other 4xx errors, and 404s on `IfNoneMatch` remain
rejections, and retried errors remain `outcome_unknown`. `NoSuchBucket`,
permission and transport errors do not mean an absent object. Metadata CAS is
not a transaction across S3 keys. Hermetic tests do not establish real AWS, IAM,
TLS, maximum-size or arbitrary-administrator safety.

### S3 deployment and limits

Use a dedicated initially empty prefix in an existing AWS S3 general-purpose
bucket. Target fields are exactly `bucket`, `prefix`, and `region`: bucket names
use ordinary lowercase DNS syntax (not IP addresses, reserved prefixes/suffixes,
access points, directory buckets or aliases); prefix components use DML ASCII
names and the complete prefix is at most 877 bytes. Use the correct AWS region
and normal TLS trust. Credentials belong in the adapter environment's ordinary
AWS provider chain (profile or workload role), never in repositories or saved
intents. Installing the adapter in a separate environment does not add any SDK
runtime dependency to daggerml.

Routine operations use `HeadObject`, `GetObject` and conditional `PutObject`,
never listing or deletion. Grant `s3:GetObject` on `metadata.json`, `pieces/*`
and `manifests/*`, and trusted publishers `s3:PutObject` there. Routine publishers
need **no `s3:DeleteObject`**. To recognize absence, AWS must return `NoSuchKey`
rather than `403`; AWS ties that disclosure to `s3:ListBucket` on the bucket.
Use a dedicated bucket if disclosing other keys is unacceptable. SSE-KMS also
requires the corresponding KMS permissions. See the AWS
[GetObject permissions](https://docs.aws.amazon.com/AmazonS3/latest/API/API_GetObject.html)
and [conditional writes](https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-writes.html).

Use a **separate GC administrator** for explicit inspection/collection. It needs
read access to all repository keys, `s3:ListBucket` restricted to the selected
`PREFIX/`, and `s3:DeleteObject` restricted to **only** these two resource patterns:

```json
{"Effect":"Allow","Action":"s3:DeleteObject","Resource":["arn:aws:s3:::BUCKET/PREFIX/pieces/*","arn:aws:s3:::BUCKET/PREFIX/manifests/*"]}
```

Never grant GC deletion of `metadata.json`, `PREFIX/*` as a whole, unrelated
prefixes or object versions. Listing uses one `ListObjectsV2` call per bounded
page with exact `Prefix: PREFIX/` and `MaxKeys` at most 128; continuation,
`IsTruncated`, `KeyCount`, ordering, sizes and prefix containment are checked.
Deletion uses one `DeleteObject` per exact eligible key; no SDK retry, bulk delete,
copy, multipart or version-specific call is used. Inspection does not attempt a
delete and cannot establish deletion permission. Denied deletion leaves routine
publishing/fetching usable. Versioned buckets may retain old versions/delete
markers: logical counters do not promise billed-byte reclamation.

Trust every writer, bucket administrator, credential configuration and path to
the bucket. Do not delete, overwrite out of protocol, expire, archive out of
immediate access, or restore live data/metadata to older state. Protect the
bucket/prefix accordingly; do not configure lifecycle expiry on repository keys.
Receipt loss or metadata rollback invalidates recovery and may be indistinguishable
from an uninitialized prefix. Versioning is not a recovery protocol.

Metadata is bounded to 1 MiB before parsing and replacement. Immutable objects
follow the [incremental manifest bounds](incremental-sync.md#manifest-and-bounded-inventory).
These are encoded-size limits, not peak-memory or scratch-storage bounds.
Publishers contend on and rewrite the entire metadata object. Receipt expiry is
disabled by default; explicit opt-in TTL follows the
[expiry contract](incremental-sync.md#guarded-force-push-and-receipt-expiry).
Publication fails closed at capacity. Explicit
[receipt pruning](#shared-repository-authority), [guarded head deletion](#guarded-head-deletion)
and [guarded tag deletion](#guarded-tag-deletion) remove only selected metadata, not immutable objects. Separate explicit
[guarded CAS GC](incremental-sync.md#explicit-cas-garbage-collection) can reclaim
unreachable immutable keys under operator quiescence. There is no automatic GC,
untrusted-writer policy or execution service. Native repositories separately
support [privilege-gated maintenance](incremental-sync.md#remote-native-maintenance);
CAS sidecar administration is not supported.
Atomic multi-ref publication is owned by the shared
[batch engine](incremental-sync.md#atomic-typed-batches), using the existing
conditional metadata IO; the S3 adapter needs no new low-level verb.

## Black-box validation (informative)

[`tests/check_remote_adapter.py`](../../tests/check_remote_adapter.py) checks this
wire contract independently, then exercises the real incremental client and
native core. It requires disposable empty targets and leaves test data behind.
Its stronger conditional-store acceptance requires `published:false` for an
absent key with a nonnull expectation; a wire-allowed `write_rejected` fails that
check, without establishing a violation of the general wire contract.
The [validation instructions](../../tests/README.md#standalone-black-box-adapter-conformance)
cover third-party executables, portable fixtures, negative controls and installed
S3 loopbacks; passing bounded cases does not establish arbitrary-adapter safety.

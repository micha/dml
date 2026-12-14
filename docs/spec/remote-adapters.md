# Executable remote adapters

## Authority boundary

This document owns executable discovery, `dml-remote-adapter-v1`, process/stream
lifecycle and the standalone S3 I/O adapter. [Native endpoints](endpoint.md) own
validation/repository dispatch; [native sync](sync.md) owns action ordering and
outcomes; [native CAS](cas.md) owns packed metadata, indexes, graph/plans, receipts
and GC policy. [Saved operations](operation.md) own identity; [structured data](structured.md)
own canonical JSON/target schemas. Python supplies transport/conversion, not a
second graph, codec, planner, publication or administration policy.

## Discovery, targets and trust

Filesystem is in-process and SSH uses stdlib/OpenSSH. Every other backend,
including S3, resolves `shutil.which('dml-remote-' + backend)` and executes exactly
`[executable]`, without shell/arguments/derived path. Backend names follow native
`[A-Za-z0-9][A-Za-z0-9._-]{0,127}`. PATH/adapters are trusted code, not a sandbox.
Daggerml remains runtime dependency-free; the separately installed S3 package
alone owns Boto3.

[Target validation](structured.md#remote-target-rules) is offline. Runtime options,
credentials and SSH configuration are never persisted into definitions, intents,
seals, bindings or receipts. They can vary across explicit attempts without
changing endpoint identity. Adapter authors/callers own plugin-specific secret
boundaries. The complete handshake, not only the target, must fit 4096 bytes.

Executable head/tag prepare negotiates this handshake to select repository or
CAS-store mode; packed prepare requires `get_range`. The prepare child handles
only capabilities and clean close: zero metadata/payload HTTP requests, no pack
cache writes and no guard reservation. S3 capabilities use local validation and
SDK model inspection, never S3 HTTP. Execution uses a separate independently
negotiated child; filesystem/SSH head prepare remains fully offline.

## Framing and lifecycle (normative)

One long-lived binary child owns stdin/stdout pipes; stderr is diagnostic. One
deadline covers handshake, operations and close. Every exit, failure, interruption
and timeout closes pipes and reaps the child; timeout kills it. Never retry
publication automatically.

Requests are canonical ASCII JSON objects plus LF. Replies are exactly one
`{"ok":VALUE}` or `{"error":STATUS}` line. Duplicate/unknown fields, unknown
statuses, noncanonical bytes, noise, truncation and unexpected exit reject.
Raw payloads follow their header immediately with exactly the declared length,
without another delimiter; copy blocks are at most 64 KiB.

Header bounds excluding LF:

- Ordinary requests/small replies: 4096 bytes.
- `has_batch`/`head_batch`: 64 KiB.
- `select_batch`/`publish_batch`/`lookup_batch`/`recover_select`: 256 KiB;
  scalar publish/lookup requests also allow 256 KiB, replies remain 4096 bytes.
- Prune-receipt requests and inspect-receipt/staging-inspect/list-page replies:
  1 MiB; listing requests remain 4096 bytes.
- List-heads/list-refs/list-receipts replies: complete 10-MiB envelope.

An overlong reply is transport failure, not a framed rejection. The first
request is exactly:

```text
{op:"capabilities",protocol:"dml-remote-adapter-v1",backend,target,runtime_options}
```

Identity is stable lowercase hex64, or tagged `posix:`/`windows:` plus hex64.
Features are distinct known strings; no implicit grants or downgrade. Batch max
is exactly 256. A clean end requires `{op:"close"}`, `{ok:null}`, stdin close,
stdout EOF, exit zero and reaping. Replies remain provisional until that end.
Validated requests/replies/close events feed the [native outcome reducer](sync.md).
Any failed protocol/transport/close after attempted mutation is unknown, even
after plausible success/rejection. Receipt absence does not prove nonpublication.

## Repository mode

Capabilities are exactly:

```text
{protocol,mode:"repository",identity,
 limits:{piece_max:16777240,manifest_max:2147483648,count_max:16777216,
         total_max:1099511627776,batch_max:256},
 features:[has_batch,list_heads,push_receipts,atomic_batch,
           head_delete?,tag_delete?,force_push?,receipt_expiry?,
           reachable_recovery?,native_gc?,staging_admin?],ref_kinds:[head,tag]}
```

The four nonoptional features and exact `ref_kinds:["head","tag"]` are mandatory.
Head/tag identity never aliases. Repository publication/lookup requires the
[repository payload mode](operation.md#intent), not packed null digests.
The native server owns all-parent validation, atomic guards/receipts,
fast-forward heads and create-only tags.

Fields below omit `op`:

| Operation | Request fields | Success |
| --- | --- | --- |
| tip / tip_tag | ref | hex32 ID |
| list_heads / list_refs | none | names-to-IDs / `{heads,tags}` |
| delete_head / delete_tag | ref,expected | null |
| select / select_tag | ref,root | `{root,manifest_sha256,stream_sha256}` |
| inventory | manifest_sha256 | null after read snapshot closes |
| has | kind,digest,size | bool |
| has_batch | kind,items:[{digest,size}] | ordered exact bool list |
| put | kind,digest,size; raw bytes | null |
| get | kind,digest,size | `{size}`; raw bytes |
| publish / lookup | intent | exact scalar root |
| select_batch | updates | `{roots,pointers,manifest_sha256,stream_sha256}` |
| publish_batch / lookup_batch | intent | `{heads:{name:ID},tags:{name:ID}}` for non-delete puts |
| recover_select | ref_kind,ref,root,stream_sha256,manifest_sha256,updates | exact saved selection |
| gc_inspect / gc_collect | none | `{report,stats,clean}` / `{removed}` |
| staging_inspect | none | external staging report |
| staging_cleanup | expected,quiescent | `{path,removed_files,removed_directories,removed_bytes}` |
| list_receipts | none | ordered inspection array |
| inspect_receipt | operation_id | receipt projection |
| prune_receipt | operation_id,token | null |
| prune_receipts_older_than | cutoff | nonnegative removed count |

Kind is `pieces` or `manifests`; read/probe size may be null. Batches are 1..256
with exact count/order/type. Missing batch support is not emulated by scalar
calls. Enumeration is complete/sorted/unique within its envelope or replies
`invalid_bounds`, never truncated success. `atomic_batch` is one native writer
and complete receipt, not sequential single-ref calls. Force is heads-only with
an exact lease; typed deletion requires the corresponding independent grant.
Receipt cutoff is inclusive; native receipt records retain no objects.

### Reachable recovery and native maintenance

Single reachable recovery supplies kind/name/root and null updates; batch
supplies null scalar selectors and all saved updates. Every root must be
reachable from live native head/tag ancestry in one READ snapshot; returned
selection/digests must exactly match the saved request. It does not grant
arbitrary detached-object access. See [incremental recovery](incremental-sync.md#reachable-only-wire-fetch-recovery).

`native_gc` and `staging_admin` are independent explicit administrator grants.
Restricted serve requires `--allow-gc`/`--allow-staging-cleanup`, default off;
filesystem needs no wire grant. Native collection is one integrity-checked
transaction. Staging cleanup retains exact-token, quiescence, containment,
partial-deletion and reinspection rules from [offline administration](admin.md).
CAS does not advertise these repository maintenance verbs.

### Guarded head deletion

Repository `head_delete` authorizes `delete_head(ref,expected)`, with a valid name
and nonnull hex32 lease. One native expected-delete writer preserves objects,
tracking, receipts and other refs. Absence is not_found; mismatch invalid_state.
CAS uses one metadata-only original-ETag admin CAS comparing `heads[ref]` directly
to the raw ID. It preserves empty maps, tags/receipts/policy and all immutable
objects. A false-CAS read-only recheck may classify absence/change/conflict but
never retry. It needs no list/delete-object permission.

### Guarded tag deletion

`tag_delete` is separate from head deletion/publication permission. Its native
writer targets only the tag; CAS compares raw `tags[ref]` and makes one metadata
CAS. Equal-named heads, other tags, receipts and objects remain untouched. Payload
availability is irrelevant to exact metadata-only deletion.

## CAS-store mode

Capabilities are exactly:

```text
{protocol,mode:"cas-store",identity,checksum:"sha256",
 limits:{object_max,metadata_max,batch_max:256},
 features:[head_batch,get_range,list_page?,delete_object?]}
```

Generic transports can advertise larger object/metadata capacities, but packed
requests stay bounded to 2 GiB/1 MiB. `head_batch` is mandatory. `get_range` is a
known transport feature and **mandatory for the packed driver**. Listing/deletion
are an independently paired optional grant. Only `metadata.json` and
`packs/<whole-sha256>` are emitted by the engine. Metadata verbs always select
metadata.json; generic non-delete keys are opaque nonempty strings up to 1024
UTF-8 bytes.

| Operation | Request fields | Success |
| --- | --- | --- |
| head | key | `{exists:false}` or `{exists:true,size,sha256}` |
| head_batch | keys, 1..256 | ordered exact HEAD list |
| get | key; optional range:[start,end] | `{size,sha256}`; exactly size bytes |
| put_immutable | key,size,sha256; raw bytes | `{created:bool}` |
| get_metadata | none | `{exists:false}` or `{exists:true,etag,size}`; bytes |
| cas_metadata | expected_etag,size; raw bytes | `{published:bool}` |
| list_page | continuation,limit | `{objects:[{key,size}],continuation}` |
| delete_object | key | null |
| close | none | null, then EOF and exit zero |

HEAD/full GET/PUT checksums are full-object SHA-256, never opaque ETag or composite
checksum. Full object sizes are 1..2 GiB; metadata 1..1 MiB. Metadata GET returns
a consistent body/quoted printable ASCII ETag, 2..256 bytes. Null expectation
requires absence. Metadata CAS is one original conditional write, never retry.
`published:false` is definite conditional conflict; retried/ambiguous writes are
unknown.

Immutable PUT is create-only. A successful `created:true` is the transport's
checksum assertion and performs **zero post-PUT GET/HEAD**. Unretried conditional
409/412 means created=false, followed by exactly one native-requested HEAD
checking size and whole SHA. No mandatory GET readback remains.

### Optional ranged reads

GET is exactly `{op:"get",key}` or `{op:"get",key,range:[start,end]}` with the
feature advertised. Bounds are two exact uint64 integers, not bool, with
`0<=start<=end` and checked `end-start+1<=2 GiB`; null, suffix/open-ended,
reversed/partial/extra forms reject. Range never applies to metadata.

The same success envelope describes **slice** size/SHA. Hosts verify exact slice
length and checksum; native code additionally checks descriptor index SHA.
`SubprocessBlobStore.get(key,stream,limit,*,range=None)` accepts full or exact
inclusive range, rejecting missing feature before I/O.

### Optional collection IO

`list_page` and `delete_object` must appear together. Routine sync, lookup,
receipt/ref admin and enumeration never invoke them. Listing covers the entire
selected namespace, metadata and foreign keys included. Page limit is 1..128;
keys are NUL-free UTF-8 up to 1024 bytes, strictly globally ascending; listed sizes
are 0..INT64_MAX. Continuations are null or 1..2048 printable nonspace ASCII bytes,
with nonempty advancing pages and globally unseen tokens. Native bounded scratch
checks cross-page order/cycles. Foreign names block collection, not authorize
path traversal.

Deletion accepts **only** `^packs/[0-9a-f]{64}$` in native validator, host and
adapter. Metadata, prefixes, old pieces/manifests and foreign keys reject before
I/O. One request acknowledges one deletion, not an atomic sweep. Partial or
ambiguous mutation/close requires explicit reinspection.

### Shared repository authority

`ObjectStoreEndpoint` supplies only byte GET/range, exact checksum/size HEAD,
conditional PUT/CAS, listing and deletion callbacks to native services.
The sole layout is [dml-cas-packed-v1](cas.md#metadata-and-copied-snapshots): raw
head/tag commit IDs, DMLK catalog descriptors and complete unified push receipts.
No old reader, Python record codec, SQLite index, retained-closure preflight or
manifest bridge exists. Native code owns selection, guards, ancestry, verified
index/cache/delta planning and one-shot publication. No transaction spans I/O.

[Receipts](cas.md#receipts-and-metadata-only-administration) retain zero packs;
lookup remains metadata-only after payload/source loss. Metadata-only pruning,
TTL/ref admin does not traverse/repair/delete objects. [GC](cas.md#guarded-pack-gc)
retains every catalogued pack; default inspection checks verified tails, roots,
HEAD and complete stable listing, while deep independently checks bodies and
full head/tag closure. Depth belongs to the token. Both collection modes require
all users stopped and only delete unreferenced-catalog packs, never metadata.

[Online repack](cas.md#online-repack) instead uses GET/range, conditional pack
PUT, one HEAD only on an immutable create conflict, and at most one original-ETag
metadata CAS. It makes zero list/DeleteObject calls, needs no GC privilege and
never deletes the old physical packs. Readers with old metadata may finish;
a competing writer causes conflict rather than a refreshed/retried CAS. Clean
adapter close is required before reporting native repack success.

## Standalone AWS S3 adapter

`dml-remote-s3` is separately packaged with `boto3>=1.35.69,<2`, importing neither
daggerml nor libdml. Target is exactly `{bucket,prefix,region}`; runtime options
are only optional `head_workers` in 1..32, default 8. Credentials use Boto3's
ordinary provider chain. S3 advertises exactly
`["head_batch","get_range","list_page","delete_object"]`, independently of IAM.

It uses bounded ordered HEAD workers, disk spools, 64-KiB buffers, single SDK
attempts, 10-second connect and 120-second read deadlines. Configured endpoint
URL overrides are ignored; region/HTTP redirects reject. Immutable upload uses
one PutObject with `IfNoneMatch="*"` and `ChecksumSHA256`; metadata uses one
IfMatch or IfNoneMatch conditional PUT.

`S3Store.get(key,output,metadata=False,byte_range=None)` sends
`Range="bytes=start-end"` for ranges. Full GET requires HTTP 200 without
ContentRange; range requires HTTP 206 and exact `bytes start-end/total`, with
`end<total<=2 GiB`, exact ContentLength and no truncated/extra body. Hash/spool
and close the SDK body **before** emitting success. Read/close/spool errors emit
no success header; later output/cleanup failure invalidates provisional success.
Only definite NoSuchKey is GET absence; checksum HEAD also accepts ordinary
404/404. Unretried metadata IfMatch 404 NoSuchKey is conditional false, not bucket
absence. NoSuchBucket, permission errors and transport failures never mean empty.

### S3 deployment and limits

Use a dedicated initially empty prefix in an existing general-purpose bucket,
correct AWS region and normal TLS trust. Bucket names use ordinary lowercase DNS
syntax, not IP/access-point/directory-bucket aliases. Prefix components are DML
ASCII names, total at most 877 bytes. Credentials/SDK runtime configuration stay
outside repositories and saved intents.

Routine roles need GetObject on `metadata.json` and `packs/*`, plus trusted
conditional PutObject publishing; no DeleteObject is required. AWS absence
visibility may require scoped ListBucket permission to receive NoSuchKey rather
than 403, but routine code makes no listing call. SSE-KMS requires corresponding
KMS permissions. See AWS [GetObject permissions](https://docs.aws.amazon.com/AmazonS3/latest/API/API_GetObject.html)
and [conditional writes](https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-writes.html).

A separate GC role needs read, prefix-scoped ListBucket and deletion **only**:

```json
{"Effect":"Allow","Action":"s3:DeleteObject","Resource":"arn:aws:s3:::BUCKET/PREFIX/packs/*"}
```

Never grant metadata deletion or unrestricted PREFIX/*. Listing uses one
ListObjectsV2 per page with MaxKeys<=128 and exact prefix; deletion is one
DeleteObject, no retry/bulk/copy/multipart/version purge. Inspection cannot prove
delete permission. Versioned buckets can retain old versions/delete markers;
logical counts do not promise billed-byte recovery.

Trust writers, administrators, credential configuration and namespace paths.
No out-of-protocol overwrite, rollback, expiry, archival or restore is supported.
Receipt loss/metadata rollback invalidates recovery and can resemble an empty
namespace. Versioning is not a recovery protocol. Metadata is bounded to 1 MiB;
capacity failure is closed, not migration or automatic pruning. Routine operations
never collect or acquire deletion permission. Hermetic SDK loopback does not
establish real AWS/IAM/TLS/hostile-administrator safety.

## Black-box validation (informative)

[`tests/check_remote_adapter.py`](../../tests/check_remote_adapter.py) tests the
wire independently and drives real native/public synchronization against
disposable empty targets. SDK loopback verifies actual conditional/range/checksum
request shape and request counts, not cloud authorization or TLS. Installed
core-only/adapter-only packaging remains separate.

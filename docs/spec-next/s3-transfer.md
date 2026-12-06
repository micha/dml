# Direct S3 push and fetch

## Authority boundary

This document owns the installed `daggerml.s3_transfer` application, its AWS
S3 repository layout, and its publication and recovery contract.
[Commit transfer](transfer.md) owns DMLB, validation, and local guarded
tracking receive and apply. [Repository and transactions](repository.md)
owns local LMDB state. S3 metadata and bundles are not LMDB records or native
push receipts. This is a frozen transitional compatibility command; see the
[entry-point lifecycle policy](README.md#transfer-entry-points-and-compatibility)
for retained modules and removal/migration decisions. New incremental S3
workflows use the [standalone adapter](remote-adapters.md#standalone-aws-s3-adapter),
not this command's DMLB layout.

## Remote and layout

A remote is a dedicated, initially empty prefix in an existing **AWS S3
general-purpose bucket**, addressed by bucket name, prefix, and bucket region.
A prefix has one or more slash-separated [DML names](objects.md#names-and-canonical-ordering),
with no leading/trailing slash and at most 896 ASCII bytes. Head names,
tracking labels, and operation IDs use the same case-sensitive name profile.
The application does not initialize a bucket or share a prefix with other
applications. Clients use the bucket directly, not a DML service or LMDB on S3.

| Key relative to prefix | Version 1 contents |
| --- | --- |
| `metadata.json` | One UTF-8 JSON object with `version: 1`, `heads`, and `receipts`. |
| `bundles/<sha256>.dmlb` | Exact, unmodified [DMLB-v1](transfer.md#binary-format-version-1) bytes. The key uses their lowercase hexadecimal SHA-256. |

`heads` is an object mapping head names to `{ "root": "…", "sha256": "…" }`.
`receipts` maps repository-global operation IDs to objects with exactly
`profile`, `ref`, `expected`, `root`, and `sha256`. The profile is
`dml-s3-guarded-dmlb-v1`. `expected` is JSON `null` for required absence or the
original expected commit ID. `root` is the selected commit ID, which is also
the historical acknowledgment. IDs are 32 lowercase hex digits; digests are
64 lowercase hex digits of SHA-256 over **all** DMLB bytes. Digest identity is
not graph identity: different valid orders of independent frames can differ.
Readers reject duplicate members, unknown fields/versions, and malformed
records, including unrelated rows in the metadata. This is not a proof that
state written by external or unauthorized writers followed the protocol.

## Publication and reads

The application obtains one strongly consistent `GetObject` of
`metadata.json`. Its body and opaque ETag are from the same response. Only a
`404 NoSuchKey` denotes uninitialized metadata; permission/transport errors,
a missing bucket, or malformed data do not. A change publishes the entire
metadata object with a single `PutObject`, using `If-None-Match: *` for initial
creation or `If-Match` with the exact snapshot ETag otherwise. Unrelated heads
and all existing receipts MUST be preserved. There is no transaction across
keys and no reliance on S3 Versioning or historical object versions.

- **Push** takes an explicitly selected DML commit and an expected remote tip
  or expected absence. The expectation MUST match the selected head in the
  snapshot. The application reads and verifies any previous head's full
  committed bundle. In temporary local storage, it imports that old bundle
  first and then applies [native guarded publication](transfer.md#guarded-publication)
  to the candidate. This checks full closure, byte agreement with existing
  history, and fast-forward through **any** commit parent, not just the first.
  A new push cannot repair missing or corrupt old history. Same tip with a
  matching guard is a validated no-op without a receipt.
- **Staging before publication:** A new bundle is conditionally uploaded
  with `If-None-Match: *`, never replaced. Every PUT carries a full-object
  SHA-256 checksum. The application verifies the candidate object by reading
  it back and matching both SHA-256 and header root before submitting any
  metadata that names it. A conditional upload conflict can reuse only exact
  verified bytes; an already-validated identical old pointer needs no upload.
  An interruption, lost bundle response, or losing metadata CAS can leave an
  unreferenced staged object. An uploaded blob is not proof of publication.
- **CAS conflict:** On `409` or `412` the application rereads metadata once.
  A matching receipt acknowledges historical success; an ID collision or
  now-stale original guard rejects. Otherwise it reports `conflict`, even if
  only an unrelated head changed. It does not issue another metadata write.
  The caller can explicitly retry, keeping the exact original expectation.
- **Tip** reads one snapshot, verifies the named head's bundle by digest and
  root and validates its full closure with the native core. It prints the
  observed ID, not a reservation or proof of a prior push. **Fetch** additionally
  requires the explicitly selected source ID to match the head in that
  snapshot. It performs [guarded local tracking receive](transfer.md#guarded-tracking-receive),
  with its own expected **local tracking tip** or absence. Fetch never moves a
  local head. Inspection and application are [separate local steps](transfer.md#guarded-local-apply).
  The absent source head fails, not deleting any local ref. Readers do not scan
  blobs for unrelated heads. These reads remain valid after head movement
  because committed blobs are immutable and retained.

## Receipts and recovery

The caller opts into a receipt before the first attempt with a fresh operation
ID (for example, a UUID). An unused ID is published in the **same** metadata
CAS as the guarded head change. Same-tip success records only the receipt,
keeps the head pointer intact, and still verifies the intended bytes. An exact
retained intent acknowledges the original selected ID, even after the head
advances. This path does not update either head or receipt, or read or upload
old remote bundles. Reusing the ID with any different field rejects even for
a different ref or when today's guard would pass. Ordinary push does not
create or consult receipts. Neither a same-tip observation nor a new operation
ID establishes whether some earlier push succeeded.

`lookup-receipt` is a **read-only** lookup using the explicitly saved intent. It
uses no local repository or bundle file and makes no bundle request. Success
means the complete intent matches a receipt in that metadata snapshot;
`receipt as of metadata read: not_found` means only that the operation ID was
not present in that snapshot. An earlier in-flight write may still finish.
It is not a test of the current head or of bundle availability.

### Recovery procedure (informative)

1. Before pushing, run `prepare` for the exact source commit, destination,
   expectation, and fresh operation ID. Keep **both** the saved intent and the
   exact DMLB file, not just the moving local head or a way to re-export it.
   `prepare` works offline and creates the bundle and then the intent file,
   without overwriting either. These are separate writes, not an atomic pair;
   failure saving the intent can leave the bundle file.
2. Run `push-receipt` with those files. If the guard is stale (`invalid_state`),
   do not silently change the expectation. If validation, an upload, or another
   prepublication step fails, that attempt did not submit a metadata write;
   staging may nevertheless remain. A definite metadata rejection is not an
   acknowledgment either. An explicit `conflict` can be retried with the same
   files and destination after inspecting the failure.
3. If the metadata response is ambiguous (`metadata publication: outcome_unknown`),
   or the client died without reporting a result, run `lookup-receipt` with the
   saved intent. If it matches, use the historical acknowledgment. On `not_found`,
   wait and recheck, or explicitly retry `push-receipt` with the exact saved
   files and the original target and guard. Do not replace the ID, regenerate
   the bundle, or infer failure from this absence. A lookup failure, including
   a permission error, does not resolve the publication. Without a saved
   receipted operation, a later read cannot settle an ambiguous outcome.

Network failures, timeouts, unrecognized write status or unexpected SDK retry
reports, and `5xx` responses at metadata publication are treated as outcome
unknown. They are not retried or reclassified on a later read. A recognized
conditional conflict rejects that submission, not prior attempts.

## Deployment and limits

- For this legacy command, install `boto3>=1.35.69,<2` explicitly alongside
  daggerml; daggerml no longer declares an SDK extra or runtime dependency.
  Incremental sync instead uses the separately installed
  [dml-remote-s3 adapter](remote-adapters.md#standalone-aws-s3-adapter).
  The legacy command uses Boto3's ordinary AWS credential provider chain
  (an AWS profile or workload role, for example). Missing or incompatible SDKs
  report `S3 SDK (install boto3>=1.35.69,<2)` with status `sdk_unavailable` or
  `sdk_incompatible`, respectively. Install Boto3 in that legacy command's
  environment; an adapter's separate environment does not supply it. Do not put
  credentials in the repository or intent. Use the correct AWS region and normal TLS trust;
  S3 endpoint URL overrides and region redirect retries are not supported.
  The client uses a single SDK attempt per request, 10-second connect and
  120-second socket read timeouts, not an overall workflow deadline.
- The S3 data calls are [GetObject](https://docs.aws.amazon.com/AmazonS3/latest/API/API_GetObject.html)
  and [conditional PutObject](https://docs.aws.amazon.com/AmazonS3/latest/userguide/conditional-writes.html),
  not listing, multipart, copying, deletion, or version-specific calls. Grant
  `s3:GetObject` on the two key families; grant trusted publishers
  `s3:PutObject` there as well. To recognize a missing key, the principal needs
  S3 to return `NoSuchKey` rather than `403`, which AWS ties to
  `s3:ListBucket` permission on the bucket. If disclosing other keys is not
  acceptable, use a dedicated bucket. If using SSE-KMS, grant the needed KMS
  permissions too. See the GetObject and PutObject API permissions for AWS
  configuration details.
- Trust every writer, bucket administrator, credential configuration, and
  path to this bucket. Do not delete, overwrite out of protocol, expire, archive
  out of immediate access, or restore live data or metadata to older state.
  Use a bucket/prefix protected accordingly. Receipt loss or metadata rollback
  would invalidate recovery and can make lost state indistinguishable from an
  uninitialized prefix. Versioning is not a recovery protocol here.
- Downloads are bounded: each bundle is at most 64 MiB under the native
  [DMLB limits](transfer.md#binary-format-version-1); metadata is at most 1 MiB
  before parsing and on every replacement. These are encoded-size limits,
  not peak memory or scratch storage limits. Tip and push need scratch LMDB
  capacity; a full bundle plus native validation can use more memory and
  local disk than its encoded size. S3 writers contend on and rewrite the
  entire metadata object. No receipt expiration/pruning is provided, so
  accepted IDs grow metadata and publication fails closed at capacity.
- This slice has no remote garbage collection (including for orphans),
  incremental/object-negotiated transfers, atomic multi-ref operation,
  force-push, ref deletion, untrusted-writer policy, or execution service.
  Do not configure lifecycle expiry on the repository keys.

## Command reference

Invoke `python -m daggerml.s3_transfer --bucket BUCKET --prefix PREFIX --region REGION`
with one of the commands below. `--source-id ID` names an immutable commit; see
[the shared selection workflow](transfer.md#selecting-and-tracking-a-remote-snapshot).
`EXPECTED` is `absent` or the exact hex ID. Local repositories must already exist.
Success prints the selected ID as lowercase hex. Failures exit nonzero.

| Command | Effect |
| --- | --- |
| `tip REF` | Validate and read a remote head. |
| `fetch REF REPOSITORY REMOTE_LABEL EXPECTED --source-id ID` | Track that selected head under `(REMOTE_LABEL, REF)`. |
| `push REPOSITORY REF EXPECTED --source-id ID` | Guarded push without a receipt. |
| `prepare REPOSITORY REF EXPECTED OPERATION_ID INTENT_FILE BUNDLE_FILE --source-id ID` | Save the exact target and intent as JSON and the DMLB bytes as a separate file, without contacting S3. |
| `push-receipt INTENT_FILE BUNDLE_FILE` | Submit or acknowledge the exact saved operation. |
| `lookup-receipt INTENT_FILE` | Read the saved operation's acknowledgment (nonzero on not found or collision). |

The original `receipt` command is an alias for `lookup-receipt`. Instead of
`--source-id ID`, `fetch` still accepts the ID immediately after `REF`, and
`push` and `prepare` immediately after `REPOSITORY`. They require exactly one
of the two forms.

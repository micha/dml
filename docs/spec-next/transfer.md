# Commit transfer

## Authority boundary

This document owns the binary commit bundle, its C import/export contract, the
shared selection workflow and local application of a fetched tracking tip, and
the generic filesystem sync example.
[Records and datums](records.md) owns packed records and content IDs;
[repository and transactions](repository.md) owns local persistence and refs.
[SSH push and fetch](ssh-transfer.md) owns the authenticated exchange and
restricted endpoint; [direct S3 push and fetch](s3-transfer.md) owns AWS bucket
exchange and its separate receipts. [Tracked scale handoff](recorded-scale-transfer.md)
owns the exact request and result workflow.

## Repository behavior

A **commit bundle** is a self-contained encoding of one DML commit and its
transitive object dependencies. Starting at that commit, follow every typed,
direct [object reference](repository.md#writes-and-reference-validation), including
all parent commits. The bundle MUST contain exactly the resulting typed objects,
one frame per (type, ID) pair. Dependencies MUST appear before any frame that
refers to them. The final frame MUST be the commit named in the bundle header.

- `dml_repo_export_commit()` reads one repository snapshot. It MUST preserve the
  stored packed bytes and object IDs. Export of unchanged objects under the same
  root is deterministic; a particular order among independent frames is not a
  wire requirement. Missing or invalid dependencies cause export to fail.
- `dml_repo_export_ref()` resolves a local head and exports the exact same
  bundle from that read transaction. Later changes to the source ref or
  collection of its old objects do not change the exported bytes. The bundle
  header identifies the selected commit. An absent ref is distinct from a
  present ref with missing objects.
- `dml_repo_import_commit()` validates the framing, packed records, IDs, order,
  and exact root closure before writing. It MUST reject omitted objects even if
  the destination has them. It MUST use one write transaction and leave the
  destination unchanged on failure. Existing byte-identical objects are reused;
  conflicting stored values are not replaced. Importing the same bundle again
  succeeds when the stored data still agrees with it.
- Export and unpinned import do not change refs. A bundle includes no refs and
  is external data, not a stored LMDB record. It does not capture resources
  addressed by URIs.
- The repository handle MUST have no active transactions for import or export.
  Export takes an empty `dml_buffer`; on success the caller owns it and frees it
  with `dml_buffer_free()`. Import borrows its input bytes for the duration of
  the call and writes the root ID only on success.

### Atomic staging

`dml_repo_import_commit_staged()` MUST apply the same bundle validation and
object insertion rules as unpinned import and create a local [ref](repository.md#refs)
to the bundle root in the same write transaction. The caller supplies a short
ref name such as `incoming`. An existing ref MUST be rejected even if it already
points to the bundle root. Failure leaves the repository and root ID output
unchanged. No other ref is created or moved, and the bundle format is unchanged.

A staging ref is an ordinary [retention root](repository.md#retention-roots), not
an approval of the commit. With atomic staging, [garbage collection](repository.md#explicit-garbage-collection)
cannot run between the insertion and creation of the ref. The ref retains the
bundle closure while it targets the root. Unpinned import followed by a separate
ref creation has no such guarantee.

### Guarded publication

`dml_repo_import_commit_expected()` is the receiving operation for fast-forward
push. It validates the self-contained bundle like unpinned import. In one
receiver write transaction it MUST compare the named local ref against the
caller-supplied expectation, import the needed objects, and publish the ref.
Passing `NULL` for `expected` requires no stored ref row; otherwise the stored
16-byte ID MUST match. The comparison is by value, not by ref generation.

If the ref exists and the expectation matches, the old tip MUST equal the bundle
root or be reachable from it by following one or more commit parent edges. All
parents count, not just first parents. Before any insertion the receiver MUST
check that the old tip and its entire closure already exist byte-for-byte as
encoded in the bundle. It does not scan unrelated repository contents. A dangling
ref is not an absent ref, and guarded publication does not repair the old
history. Matching same-tip publication validates the expectation, bundle and
stored closure, then returns the root ID without writing anything.

A successful publication leaves the new ref retaining the complete bundle
closure. A rejection leaves the destination and the returned root ID slot
unchanged by this call. Only the named head can be created or updated.

### Receipted guarded publication

`dml_repo_import_commit_expected_receipt()` opts in to receiver-side historical
acknowledgment of a guarded push. The caller chooses a fresh `operation_id`
using the [name profile](objects.md#names-and-canonical-ordering). IDs are
case-sensitive and repository-global, not per transport, user or head. Choose
an ID unique to the intended push (for example a freshly generated UUID in
text form). This namespace is separate from heads, tracking refs and
application-local recorded-scale receipts.

- The receiver MUST validate the complete bundle and derive the exact intent
  before starting its write transaction. The intent consists of the guarded
  publication/DMLB-v1 receipt profile, destination head name, exact expected
  tip or absence, selected root ID, and SHA-256 of **all DMLB bytes**. The
  digest binds encoding and frame order, not just the decoded graph.
- In the write transaction, if the ID is unused, all ordinary [guarded
  publication](#guarded-publication) checks MUST pass. Any objects, the head
  update and the receipt MUST commit atomically. A valid explicit same-tip
  request with the current tip as its expectation records only a receipt.
  Abort, including storage failure, MUST leave no receipt or other change.
- If the ID already exists and all intent fields match, the receiver MUST
  return the original root ID without writing or inspecting the current head
  or consulting previously imported objects. The acknowledgment is historical,
  not a claim about the current tip or whether it still exists. A conflicting
  intent MUST reject with `invalid_state`, even if it would pass today's guard.
  A structurally malformed receipt is `integrity_error`.
- An ordinary push does not create or consult receipts. Observing its candidate
  at the head does not backfill a receipt: the original stale expectation still
  rejects. An explicit same-tip push with a new ID and current expectation is
  a new acknowledged operation, not proof about a legacy call.

For an exact push retry, keep the original receiver identity and intent
operands, and the original bundle bytes. Alternatively, retain the selected
source commit and closure (for example with a separate source ref, not a
moving `main`) and re-export that ID with the same deterministic exporter.
An implementation change could choose a different valid encoding order; the
original bytes are definitive. The native and Python receive APIs accept those
bytes directly. The SSH and filesystem push commands export by explicit commit
ID; if that commit is gone at the source, they fail rather than select a new
tip. Do not update the expectation or change the ID to recover an ambiguous
outcome. No command retries automatically.

Receipts are small, trusted [receiver metadata](repository.md#push-receipt-metadata),
not graph links or authentication. Collection neither removes a receipt nor
uses it to retain history. Receipts have no automatic expiry or deletion API;
their storage grows with accepted IDs, subject to the repository map limit.
Receipts do not travel inside a commit bundle; repository replacement, restoring
an earlier backup, or losing the receipt store can lose acknowledgments.

### Read-only push receipt lookup

`dml_repo_lookup_push_receipt()` uses the guarded publication/DMLB-v1 profile.
The caller supplies the original operation ID, destination head, expected tip
(`NULL` for original absence), selected root ID, and exactly 32 raw bytes of
SHA-256 over the complete original DMLB bundle. Save these operands and the
receiver identity before attempting the push; lookup needs neither the bundle
nor access to the original source. The original destination matters: operation
IDs are scoped to a repository, and the operands do not identify it.

The repository handle MUST have no active transactions. Lookup MUST read
only the receipt selected by the operation ID in one read transaction. It MUST NOT read any head or graph object or write any
repository state. Exact match returns the original selected ID, including
when the head has moved and the selected objects have been collected. A
missing receipt is `not_found` as of this read, not proof that a push failed or
that an in-flight push will not commit. A well-formed but different receipt is
`invalid_state`; a structurally malformed
receipt at that key is `integrity_error`. All failures leave the output ID
unchanged. The operation is neither publication nor a claim about the current
head. It uses normal LMDB locking, not a filesystem read-only open.

### Guarded tracking receive

`dml_repo_import_commit_tracking()` is the receiving operation for fetch. It
uses the same bundle validation, expectation check and atomicity as guarded
publication, but it MUST create or update only the [tracking ref](repository.md#tracking-refs)
for the supplied `(remote, name)` pair. A matching expectation allows the new
tip to be an ancestor of the old tip or to have divergent history. A tracking
ref does not affect the head of the same name.

When the old tip is in the bundle, its complete local closure MUST already
match the bundle, as for guarded publication. Otherwise the old tip and its
direct references MUST pass ordinary ref target validation before insertion;
the receiver does not walk the old tip's full closure in that case. A valid
same-tip receive with a matching expectation MUST return the ID without writing.
There is no deletion on a missing source ref: export fails before receive.

### Guarded local apply

After fetch and inspection, `dml_repo_apply_tracking()` can advance a named
local head to the inspected tip of a named `(remote, tracking_name)` pair. The
repository handle MUST have no active transactions. All three name components
use the ordinary [name profile](objects.md#names-and-canonical-ordering). An
expected tracking commit ID is required. The expected head commit ID is also
explicit; passing `NULL` requires that the head row does not exist.

In one local write transaction, apply MUST check both stored ref IDs against
the expectations before validating the selected tracking tip's entire typed
closure. An existing head MUST equal that exact commit or be reachable from it
through one or more commit parent edges, counting all parents. The comparisons
are by value, not by ref generation: moving away and back to an expected tip
is not detected. A valid same-tip apply MUST check both expectations and the
selected closure and succeed without writing.

Apply MUST publish only the named head. It does not write objects or change the
tracking ref or any other head; failure leaves committed objects and refs
unchanged by the call. A missing tracking row is `not_found`; stale IDs, a head
presence mismatch, and non-fast-forward history are `invalid_state`. A malformed
ref row or missing object in the selected closure is `integrity_error`; other
validation and storage failures preserve their underlying status. A dangling
head is not an absent head. Apply does not scan unrelated objects or use the
bundle size limits. It does not merge, force, select or retry automatically,
contact a remote, or execute the selected snapshot. See the [local workflow
example](../../README.md#inspect-and-apply-a-fetched-tip).

## Selecting and tracking a remote snapshot

With any transport, use `tip` on a named source head to observe its ID, or use
an ID already recorded by the caller. For a push from a local repository, the
filesystem `tip` can select that source ID. `push ... --source-id ID` exports
that immutable commit regardless of later head movement. It still requires the
caller to set the expected **destination head** or its absence. If the commit
cannot be exported, the command fails rather than selecting a different tip.

`fetch ... --source-id ID` requires the named remote head in the captured source
snapshot to match the selected ID. This is not a request to fetch a historical
commit by ID. A missing head or mismatched selection fails before opening the
local destination. The command also requires an expected **local tracking tip**
or absence, independently of the source ID. A successful fetch updates only
the tracking ref; the remote label is a local tracking namespace, not an address.
The source may move again after its snapshot. A subsequent local `inspect` and
[guarded `apply`](#guarded-local-apply) use only the receiving repository and can
run offline regardless of the transport.

For historical acknowledgment rather than source selection, `lookup-receipt`
reads a saved exact push intent at the original receiver without the source
repository or bundle. Receipt storage and exact retry inputs are specific to the
receiver: [filesystem](#filesystem-sync-example), [SSH](ssh-transfer.md#commands),
and [S3](s3-transfer.md#receipts-and-recovery).

## Filesystem sync example

`examples/filesystem_sync.py` addresses existing repositories by filesystem
path. Generic `push` and `fetch` pass the exported bundle in memory to guarded
publication or guarded tracking receive, respectively. They do not select an
application plan or result.

| Command | Selection |
| --- | --- |
| `push SOURCE SOURCE_REF DESTINATION DESTINATION_REF EXPECTED` | Export the named source head in one read snapshot. |
| `push SOURCE DESTINATION DESTINATION_REF EXPECTED --source-id ID` | Export the exact commit ID instead of a source ref. |
| `fetch SOURCE SOURCE_REF DESTINATION REMOTE_LABEL EXPECTED [--source-id ID]` | Export the named source head in one snapshot; if an ID is given, require the exported root to match it. |

An exact fetch mismatch reports `source: invalid_state`. Without `--source-id`,
fetch tracks the named head as observed by export without a source ID check.

`tip REPOSITORY REF` prints the named head's current commit ID as lowercase
hex. It opens without initialization and resolves the head with the core's
ordinary head lookup in one read transaction. This does not write objects or
refs, export a bundle, or inspect tracking refs. The repository still uses
normal LMDB locking; `tip` is not a filesystem read-only open or a closure
integrity scan. Repository failures exit nonzero with a `source:` diagnostic
and native status. `not_found` can mean the repository or head is absent, or
that missing objects prevent resolving the head. A successful read observes
that snapshot; it is not a reservation or proof that a previous push committed.

`push-receipt SOURCE SOURCE_ID DESTINATION DESTINATION_REF EXPECTED OPERATION_ID`
accepts `--save-lookup FILE`. When given, the command exports by ID and creates
and closes a new operand file before opening the destination. It hashes the
same bytes that it passes to the receiver. The file is never overwritten;
failing to save it stops the push, and successful saving does not imply the
push succeeded. Keep the file with the original receiver address. Its name's
survival across a system crash is not guaranteed. The same file format is used
by [SSH](ssh-transfer.md#commands).

The operand file is one JSON object (at most 1024 bytes) with six string
fields: `profile` (`guarded-head-dmlb-v1`), `operation_id`, `destination_ref`,
`expected` (`absent` or a 32-digit hex ID), `selected` (a 32-digit hex ID) and
`bundle_sha256` (64 hex digits). Names use the ordinary ASCII name profile.
Unknown, missing or duplicate fields are rejected.

`lookup-receipt DESTINATION FILE` loads those operands and opens only the
existing destination. It prints the original selected ID in lowercase hex
on exact match; otherwise it exits nonzero with `operands:` for file errors or
`destination:` with the native status. A `not_found` status can also mean the
repository itself could not be found. Receipt absence does not prove failure.

See the [filesystem walkthrough](../../README.md#push-and-fetch-between-filesystem-repositories)
for sync commands and the separate local inspect and apply step.

## Disk-backed full-closure transfer

The additive `*_file` APIs use **DMLL v1**, not DMLB. The legacy bundle APIs,
64-MiB limit, bytes, digests, and receipt profile are unchanged. The installed
[full-sync application](full-sync.md) owns pieces, manifests, saved intents,
resume and transport negotiation; these are not native repository records.

`dml_repo_export_commit_file()` and `dml_repo_export_ref_file()` MUST capture
the selected commit's complete typed closure, including every parent, in one
source read transaction. They return its ID and create a dependency-first file
exclusively; an existing output MUST NOT be replaced. Export is deterministic
for unchanged input with this exporter. Failure removes an output created by
that call, leaves the ID output unchanged, and does not change repository state.
An absent source ref is `not_found`; missing objects under a selected ref are
`integrity_error`.

The caller supplies a trusted local output/input path and a **fresh, nonexisting
scratch file path**. The native scratch LMDB uses a private no-lock environment
with an 8-GiB virtual map on 64-bit POSIX platforms, or 256 MiB on Windows
and 32-bit platforms. Windows can reserve the map capacity on disk; the smaller
scratch capacity can reject inputs with `map_full` before the encoded limits.
Its fixed-size typed index and iterative traversal stack reside on disk, not in
closure-sized heap arrays. The scratch file is removed on return; process death
may leave it behind. The caller owns external temporary-state cleanup. The core
does not hold a write transaction during network I/O or export.

`dml_repo_import_file_expected()` and `dml_repo_import_file_tracking()` MUST
validate the entire file and exact selected closure before receiving. Validation
rejects duplicate, unrelated, missing, mistyped or misordered frames even when
the destination already contains their objects. Validated record bytes are
copied to a private temporary spool, so later input-file mutation cannot change
what is inserted. One receiver write transaction then applies the corresponding
[head](#guarded-publication) or [tracking](#guarded-tracking-receive) guard,
checks the required old closure against the stream **before any insertion**,
and inserts objects and updates only the selected ref atomically. Same-tip and
failure behavior match the corresponding bundle operation. Old history MUST
NOT be repaired implicitly. All APIs require no active repository transaction;
ID output slots change only on success.

`dml_repo_import_file_expected_receipt()` additionally records a **DMLP profile
2** receipt in that same transaction. Its intent binds the exact whole DMLL
stream's SHA-256, destination head, original expectation and selected root.
`dml_repo_lookup_file_push_receipt()` reads only that keyed receipt with the same
historical, collision and failure rules as [legacy lookup](#read-only-push-receipt-lookup),
but uses profile 2. The repository-global operation-ID namespace is shared:
receipts cannot acknowledge another profile. No profile retains graph objects.
Lookup needs neither source nor stream.

### Native incremental inventory and receipt isolation

`dml_txn_export_record_file()` exports exactly one typed frame in the DMLL
frame layout, not a DMLL stream. It requires a caller-owned **read transaction**,
a datum/node/DAG/tree/commit type, an object ID and a fresh trusted local output
path. It MUST validate the requested record's envelope, encoding, type and
key/content ID, and enforce the 16-MiB packed-record bound **before copying**.
It MUST NOT read that record's dependencies or certify closure integrity.
Thus a small record referencing a missing or oversized child can be exported;
only complete [native import](#disk-backed-full-closure-transfer) certifies the
selected closure.

The call MUST create its output exclusively, preserve the exact packed bytes,
and write the canonical 24-byte frame header. It neither ends the transaction
nor changes repository state. A later GC writer cannot change the caller's
read snapshot. Failure removes only a file created by that call and does not
poison the read transaction. Null required arguments or an empty path are
`invalid_argument`; a write transaction is `invalid_state`, an unsupported type
is `invalid_kind`, a missing typed row is `not_found`, and an oversized row is
`invalid_bounds`. Ordinary codec, integrity and filesystem errors are preserved.
An existing output is `storage_error` and MUST NOT be replaced.

Closing a successful file does not claim fsync durability or transfer completion.
The [incremental application](incremental-sync.md) owns strong SHA-256/size
agreement, durable external materialization, inventory negotiation and reuse.
Those external files are not native records or retention roots. No repository
write transaction is held over network I/O.

`dml_repo_import_incremental_file_expected_receipt()` and
`dml_repo_lookup_incremental_file_push_receipt()` use **DMLP profile 3**. They
MUST retain exactly the full DMLL validation, guard, old-history no-repair,
transactional spill, historical lookup and output rules of the profile-2 file
operations. Profile 3 binds the same complete DMLL SHA-256 and head/expectation/
selected ID operands, but it MUST NOT match a profile-1 or profile-2 receipt,
even when all other operands agree. The operation-ID namespace remains shared.
There is no native thin importer, inventory table, progress record or new graph
entity. Tracking receive continues to use the complete DMLL tracking operation
without receipts.

### DMLL v1 format and limits

Integers are unsigned little-endian. The 32-byte header contains ASCII `DMLL`
at offset 0, version `1` as four bytes at offset 4, the raw 16-byte root commit
ID at offset 8, and an eight-byte nonzero frame count at offset 24. Exactly that
many frames follow, using the [DMLB frame layout](#binary-format-version-1).
There is no trailing data; dependencies precede their users and the selected
root commit is last.

Both directions enforce at most **16,777,216 frames**, **16 MiB per packed
record**, and **1 TiB total encoded bytes**, including headers. Scratch or
repository capacity can reject smaller inputs with `map_full`; disk/file failures
are `storage_error`. Reopening the receiver with a larger explicit map and
retrying does not relax the saved expectation. Existing path errors are
`storage_error`; null required arguments are `invalid_argument`. Framing, packed
record, ID, closure and guard failures use the corresponding DMLB statuses below.

Transfer-owned heap buffers and disk-index operations are bounded independently
of total payload bytes; import uses one 16-MiB record buffer plus bounded
per-record decoding/hash work. This is **not a constant-RSS or constant-disk
promise**: mapped page cache, source/destination maps, protected LMDB pages,
engine spill-ID bookkeeping and concurrent calls have separate costs. After each
file-receiver object insertion, an internal adapter to the pinned LMDB engine
forces its existing spill algorithm to write eligible **unpublished** dirty
pages. This bounds buffered dirty payload to one record rather than accumulating
the whole transfer; it does not use `MDB_WRITEMAP`, insert dummy objects, commit
an intermediate batch, or weaken rollback. LMDB spill-ID metadata can grow with
the transaction's object count. Legacy bundle receivers do not invoke this
adapter. The adapter is coupled to the exact LMDB version pinned by
`subprojects/lmdb.wrap`; an LMDB upgrade requires independent review of its
private spill interfaces/estimator, dirty-payload bound and rollback/snapshot
regressions, even if the adapter still compiles. Import spools the whole
validated payload on disk and commits the complete insertion as one transaction. No
benchmark establishes the maximum count or 1-TiB limit as practical capacity.
[Local apply](#guarded-local-apply) and integrity/collection retain their existing
closure-sized metadata indexes; they do not materialize a transfer payload.

## Binary format version 1

All integer fields are unsigned little-endian. IDs are the 16 raw bytes of the
content ID, not hex text. Sizes include exactly the bytes described below; no
padding or trailing data is permitted.

| Header offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 4 | ASCII `DMLB` |
| 4 | 4 | Version `1` |
| 8 | 16 | Root commit ID |
| 24 | 4 | Frame count |

The 28-byte header is followed by exactly that many frames:

| Frame offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 2 | Record type tag: `2` datum, `3` node, `4` DAG, `5` tree, `6` commit |
| 2 | 2 | Reserved, MUST be zero |
| 4 | 4 | Byte length of the packed record |
| 8 | 16 | Object ID |
| 24 | As declared | Complete packed record, including its record envelope |

Both directions enforce a maximum of 64 MiB for the whole bundle, 16 MiB per
packed record, and 262,144 frames. The frame count MUST be nonzero. Import checks
the whole-buffer size and declared frame count before parsing frames. No earlier
JSON/base64 transfer format is accepted. The limits bound encoded data, not
peak memory or processing time. Content IDs are not cryptographic proofs of
origin or authenticity.

## Failures

| Condition | Status |
| --- | --- |
| Null required argument, nonempty export output, or invalid ref name or remote label | `invalid_argument` |
| Active repository transaction, existing staging ref, mismatched publication expectation, or non-fast-forward publication | `invalid_state` |
| Wrong bundle magic/version or nonzero frame reserved field | `invalid_header` |
| Truncation, invalid framing length/count, size limit, or trailing bytes | `invalid_bounds` |
| Unsupported frame type or mismatch with its packed type | `invalid_kind` |
| Incorrect frame ID or final commit ID differing from the header | `integrity_error` |
| Duplicate, absent, misordered, or unrelated frame; final frame is not a commit | `invalid_payload` |
| Absent source ref, or missing stored object during export by commit ID | `not_found` |
| Malformed ref value, missing object in the selected source ref's closure, missing or differing bytes in a required old tip's closure, or missing matched tracking tip or direct dependency outside the bundle | `integrity_error` |

Packed-record and repository failures otherwise preserve their underlying status
(for example `map_full` on import). Apart from the order of checks specified
above, applications MUST NOT rely on precedence when multiple checks would fail.
A failed export with a valid empty output leaves it empty.

## Informative example

With two open repository handles and no active transactions:

```c
dml_buffer bundle = {0};
dml_object_id imported;
const dml_bytes incoming = {(const uint8_t *)"incoming", sizeof("incoming") - 1};
dml_status status = dml_repo_export_commit(source, &root, &bundle, &error);
if (status == DML_OK) {
  status = dml_repo_import_commit_staged(dest, (dml_bytes){bundle.data, bundle.len},
                                         incoming, &imported, &error);
}
dml_buffer_free(&bundle);
/* On success, imported equals root and incoming retains it. */
```

Stage an import under `incoming` to inspect it without changing `main`. After
reopening, resolve `incoming` in a read transaction, then read the commit and
follow its ordered parent IDs. If the candidate is accepted, publish the commit
ID that was actually inspected in a separate write transaction. The
[standalone C example](../../examples/transfer_history.c) demonstrates this flow.

### Record a result without publishing to `main`

The standalone example's `--lineage` mode passes the staged input value to a
caller-supplied C function. The caller keeps the commit ID it inspected rather
than resolving `incoming` again. It writes a result commit with that input as its
sole parent and creates `result-pin` in the same write transaction. A duplicate
pin rejects the transaction, including any new result objects. `main` and
`incoming` are untouched.

The result tree has one entry, `lineage-v1`. Its DAG has an `output` I64 literal
(which is also the root) and an `implementation` STRING literal holding the
caller's versioned implementation identifier. The caller knows the input datum
path within the parent snapshot. After reopening, it reads the recorded result,
identity and parent through `result-pin`; no computation is rerun. This is an
application convention using ordinary commits, datums and refs. DML does not
execute the function, attest that it ran, or store its code.

### Return and publish the recorded result

The example's `--round-trip` mode exports the result commit selected by the
worker's `result-pin` and atomically stages it under `returned` in the source
repository. The bundle includes the lineage objects and the complete input
history, even where the source already has those objects. The pin stays local to
the worker. The source inspects the staged commit by ID, checking its sole
parent, input, output, and implementation identifier without executing the
computation.

The source then reads `main` in a write transaction and moves it to the inspected
result ID only if `main` still points to the expected tip. A stale expectation
aborts publication and leaves `returned` in place for further inspection or
explicit release. This is a caller-side conditional update, not a merge. After
successful publication, the example releases `returned` only if it still points
to the inspected result. It reopens the source and checks the same lineage
through `main`. Returning and publishing the result do not change the worker's
refs.

The example then releases the worker's `incoming` in a separate write transaction,
only if it still points to the input it inspected. After reopening, `incoming`
is absent and `result-pin` still yields the result and its original input via the
result's parent link. See [retention roots](repository.md#retention-roots).

### Resume a handoff across processes

The [provenance handoff example](../../examples/provenance_handoff.c) separates the
requester, worker and publisher into invocations. Each bundle is an ordinary
commit bundle; refs stay local. The lineage is **result → request → input snapshot**,
where each arrow is a sole parent link.

- **Request.** The requester selects the source's current `main` as the input
  snapshot. The request's tree has one entry, `request-v1`. Its DAG has three
  STRING literal bindings: `input-entry` and `input-binding` select an I64
  literal in the input snapshot, and `operation` (also the DAG root) names a
  versioned operation. The requester stores the request commit and creates
  `request-pin` in one write transaction before exporting it. Selecting a
  different operation or input path changes the request ID even when the input
  snapshot is unchanged. This is an example convention, not a new core record
  type or execution API.
- **Work.** The worker stages the request bundle under `incoming`. It reads the
  operation and selector from that exact request and dispatches only
  `example.add-one@1` or `example.subtract-one@1`. It commits the `lineage-v1`
  result and `result-pin` together, then exports the result. The result's claimed
  implementation ID is the selected operation ID.
- **Publish.** The publisher stages the result under `returned` and compares
  its parent with the source's independently pinned request. It checks the
  input selector, result shape, datum kinds and claimed implementation ID; it
  does not recompute the output or verify its correctness or origin. In one
  write transaction it checks that `main` still points to the request's input
  snapshot, publishes the inspected result, and deletes `returned` and
  `request-pin` only at their inspected targets. A mismatched request, stale
  tip, or failed guarded deletion leaves publication unapplied and the staged
  result available for inspection unless another caller has moved or removed it.

The worker can release `incoming` in a separate command. In one write
transaction it inspects `result-pin` and releases `incoming` only if it points
at the result's exact request parent. `result-pin` still retains the result,
request and input snapshot through collection. See
[running and resuming the example](../../README.md#three-process-provenance-handoff)
for supported checkpoints and file-handling limits.

#### Inspect a committed checkpoint

`inspect source SOURCE` and `inspect worker WORKER` report the selected role's
refs and checkpoint in a single read transaction. When the request can be
read, the report includes its ID, input snapshot ID, operation, and selector.
Inspection does not run a computation, use bundle files, or write repository
objects or refs.

- **Source:** `request-pin` marks a pinned request; `returned` marks a staged
  result. For a staged result, inspection checks the same request, result, and
  input-tip conditions as publication. A blocker is reported on stderr and
  causes a nonzero exit. A ready report applies only to the read snapshot;
  `publish` still checks `main` and the staging refs in its write transaction.
  `inactive` means neither handoff ref resolved. It does not say whether an
  earlier handoff was published.
- **Worker:** `incoming` marks a staged request; `result-pin` marks a recorded
  result. The report follows the pinned result's parent even after `incoming`
  is released. If a resolved `incoming` points elsewhere, inspection reports
  why it cannot be released and exits nonzero. It does not predict whether
  execution, export, or publication can succeed.

A ref reported as `not found` could be absent or have an unresolvable target.
This example opens the repository normally; inspection is not a filesystem
read-only mode, an integrity scan, or evidence of execution correctness.

See [transfer.h](../../include/dml/transfer.h) and [transfer.c](../../src/transfer.c).

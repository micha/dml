# Local repository and transactions

Status: implemented immutable-object storage, transactional refs, read-only
integrity checks, statistics, explicit garbage collection and copy-compaction;
repository schema 1.

## Authority boundary

This document owns local repository initialization, persisted object, ref and metadata keys,
direct reference checks, integrity and reachability, statistics, garbage collection,
explicit copy-compaction, transaction behavior and repository/transaction handle ownership.
For bounded read-only commit traversal, see [Native history](history.md).
For guarded merge plans, ancestry and Tree policy, see [Native merge](merge.md).
For encoding, IDs, value
buffers and errors, see [records.md](records.md). For snapshot/history fields and the shared
name profile, see [objects.md](objects.md). For binary bundles and their transitive
validation, see [Commit transfer](transfer.md). For documented scope, see [README.md](README.md).
Terms follow the shared [glossary](glossary.md).

Normative sections describe current code. Committing a **storage transaction** is
not creating a DML history **commit**.

## Repository contents and initialization

A repository is an LMDB environment using its main database, with:

- `meta/schema`: metadata record containing schema version 1.
- `meta/push-receipts/<operation-id>`: [guarded push receipt metadata](#push-receipt-metadata).
- `meta/remotes/<name>`: repository-local [named remote definitions](#named-remotes).
- `objects/datums/<id>`: immutable datum records.
- `objects/nodes/<id>`, `objects/dags/<id>`, `objects/trees/<id>` and
  `objects/commits/<id>`: the corresponding immutable records.
- `refs/heads/<name>`: mutable raw 16-byte commit target IDs for local heads.
- `refs/tags/<name>`: create-only raw 16-byte commit target IDs for [local tags](#local-tags).
- `refs/index/<name>`: mutable raw 16-byte commit target IDs for [local staging](#index-refs).
- `refs/remotes/<remote>/heads/<name>` and
  `refs/remotes/<remote>/tags/<name>`: guarded mutable raw 16-byte commit target
  IDs for the two kinds of [tracking refs](#tracking-refs).

`<id>` is 32 lowercase hex bytes. Keys contain the stated bytes without a trailing
NUL. Ref values are not record envelopes and do not have content identities.

`dml_repo_open()` accepts a path and optional creation/map-size options.

- Without creation, opening MUST require an initialized supported repository.
- With creation, a missing or empty directory may be initialized. The caller must
  supply an existing parent directory; initialization is not recursive.
- The implementation MUST reject an unrelated nonempty directory, malformed schema,
  unsupported schema, or nonempty database with no schema. It MUST NOT replace them.
- Schema initialization uses one write transaction. An empty LMDB database left by
  interrupted initialization remains eligible for creation.
- Errors may leave newly created filesystem artifacts; initialization is not an
  atomic filesystem-directory operation.

Schema 1 uses exactly the current key layout above, including typed head/tag
tracking, named remotes and push receipts. Any other schema value, including 2,
MUST return `unsupported_schema`. Opening does not scan or rewrite stored rows,
load historical layouts, migrate, downgrade, wipe namespaces or detect a schema's
origin. Untyped `refs/remotes/<remote>/<name>` rows are invalid entries, never
aliases for tracking heads. Do not edit schema markers or mix binary versions;
use freshly initialized development repositories. Immutable record encoding and
DMLL framing are unchanged.

The default map size is 64 MiB. A nonzero configured size below 1 MiB is rejected.
The API exposes no automatic map-growth operation. On Windows, opening a normal
writable environment can size its file to the configured map capacity. Changing
that capacity while another opener has a mapped view can fail with
`storage_error`; coordinate explicit capacity across concurrent openers and close
other views before resizing. A read transaction does not make the environment
open filesystem-read-only.

`dml_repo_open_readonly(path, out, error)` opens only an existing, supported
repository with LMDB `MDB_RDONLY`, using its persisted map capacity. It MUST NOT
create repository data, initialize schema, resize `data.mdb` or permit a write
transaction (`invalid_state`). LMDB's separate reader lock table may still be
created or updated; this is not a promise to work on a filesystem mounted
read-only. The output-slot and handle-ownership rules are the same as ordinary
open. The unified CLI uses this opener for `stats` and `compact`.

## Repository statistics

`dml_txn_stats(txn, out, error)` returns one owned `dml_repo_stats` value in a
read or write transaction, including earlier uncommitted changes. It MUST NOT
write repository data, end the transaction or poison a writer, including on
failure. The required output MUST remain unchanged on error. Unsupported LMDB
database flags return `integrity_error` rather than interpreting another schema.

The fields have two deliberately separate observation scopes:

| Fields | Scope and meaning |
| --- | --- |
| `page_size`, `depth`, `branch_pages`, `leaf_pages`, `overflow_pages`, `entries` | Main-database page/tree statistics in the caller's transaction snapshot. Page counts exclude LMDB's free-list database and metadata pages. |
| `snapshot_txn_id` | Caller transaction's LMDB ID. A writer's proposed ID is not evidence of a committed transaction and may be reused after abort. |
| `schema`, `datums`, `nodes`, `dags`, `trees`, `commits`, `heads`, `tags`, `index`, `tracking`, `named_remotes`, `push_receipts`, `unknown_malformed` | Counts of the key shapes below, in that same transaction. They sum to `entries`. |
| `map_size` | Live environment's configured mapping capacity in bytes, not file length or allocated filesystem blocks. |
| `last_page_number`, `last_txn_id` | Live environment's latest committed page high-water and transaction ID, observed separately from the caller's snapshot. |
| `max_readers`, `num_readers` | Environment reader-slot limit and LMDB reader-slot high-water count; `num_readers` is **not** the current number of active transactions. |

An old read snapshot can report unchanged entry/family/page counts and
`snapshot_txn_id` while a concurrent writer advances `last_txn_id` and
`last_page_number`. The environment fields do not form an atomic snapshot with
the transaction fields. They MUST NOT be used to infer a transaction's exact
physical file size, free pages, available write capacity or reclaimable bytes.
No OS-specific allocation or sparse-file estimate is reported.

Family classification checks **keys only**: the exact `meta/schema` key;
canonical object prefixes plus exactly 32 lowercase hexadecimal ID bytes;
valid head, tag, index, tracking, named-remote and push-receipt names in their respective
namespaces. Every other key belongs to `unknown_malformed`. A correctly shaped
key with a corrupt value still counts in its family. Missing schema gives a zero
schema-key count if the handle was opened before the damage. These observations
are accounting, not record validation, reachability or an integrity certificate;
use [integrity checking](#snapshot-integrity-and-reachability) for those questions.

## Explicit compaction

`dml_repo_compact(repo, destination, error)` explicitly creates a separate local
LMDB copy with `MDB_CP_COMPACT`. It MUST NOT replace the source, collect garbage,
resize the source map, repair records, prune metadata or retry a failed copy.
It requires **no active transaction on the source handle**, read or write;
otherwise it returns `invalid_state` before touching the destination. Other
processes may keep using the source. LMDB captures one consistent committed
snapshot during copy; later commits are not part of that copy.

The destination MUST be a new or empty directory with an existing parent.
Source/self aliases return `invalid_argument`; an occupied directory or a
non-directory returns `invalid_state`. Paths containing the exact component
`.dml-incremental-sync-v1` or `.dml-pack-cache`, including resolved aliases and
paths below either component, MUST be rejected without modifying that external
state, even when the destination directory is empty. A source inside either
component is also rejected. Existing unrelated contents are never
removed. Alias resolution includes Windows junctions; source identity is resolved
at open, independent of later changes to the current working directory.

Copying uses a private child of the destination. Before publication, the copied
environment is opened **read-only** and its schema-1 metadata, database flags and
full [integrity report](#snapshot-integrity-and-reachability) are checked. Any
invalid entry/object, broken ref or broken reachable/detached closure blocks
publication. Intact unreachable records are allowed and MUST be preserved,
along with all refs, named remotes and exact push receipts. This validates the
actual copied snapshot, not a separate pre-copy source snapshot that another
writer could invalidate. Codec/schema errors retain their native status;
integrity findings and unsupported flags return `integrity_error`, and storage
or allocation failures retain their ordinary errors.

Only after successful validation is `destination/data.mdb` published without
replacing an existing file. On error, the call MUST NOT publish a new repository
at the destination root or alter source data. New empty directories may remain;
cleanup removes only artifacts owned by this attempt, and operating-system
cleanup failures may leave private artifacts. The call never copies, deletes or
cleans incremental-sync sidecars or [verified pack caches](cas.md#verified-index-cache).
Separate [native offline administration](admin.md)
uses its own exact-token plans; adding that API does not relax compact-copy
exclusion or couple compaction to cleanup. Reader-lock-table activity and independent
concurrent commits are not source-data changes by this operation.

Paths are trusted, quiescent local filesystem inputs. Hostile path replacement,
process crashes and directory-entry crash durability are outside this API's
contract; it is not an atomic live-repository replacement protocol. The portable
engine path is `mdb_env_copy2`, not treating a Windows UCRT descriptor as an LMDB
native file handle. Read-only validation avoids re-expanding the compact file to
map capacity on Windows; a later ordinary writable open can expand it again.

Garbage collection frees logical records/pages for LMDB reuse but does not
promise file shrinkage. To reclaim a file, callers can explicitly drop unwanted
refs, commit GC, then compact to a new path and verify the result. Close **all**
process handles before any caller-managed replacement. Replacement changes the
repository file's inode/device identity; existing incremental-sync resume identity
and staging may no longer match. Recover or retire that state explicitly through
its owning workflow; compaction never migrates or resets it. See
[incremental filesystem synchronization](incremental-sync.md).

## Push receipt metadata

A [receipted guarded push](transfer.md#receipted-guarded-publication) uses a
caller-supplied, repository-wide operation ID in the same [ASCII name
profile](objects.md#names-and-canonical-ordering) as heads, in a separate
namespace. The sole stored format is **DMLP v1**, shared by single-ref and
atomic-batch publication. It has no record envelope or padding:

| Byte offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | ASCII `DMLP` |
| 4 | 1 | Version `1` |
| 5 | 1 | Operation `1`: typed ref publication |
| 6 | 2 | Descriptor count, u16 little-endian, 1–256 |
| 8 | 8 | Caller-supplied `created_at`, u64 little-endian UTC epoch seconds |
| 16 | 32 | SHA-256 of concatenated canonical descriptors, without a count prefix |
| 48 | 32 | SHA-256 of all received DMLL bytes |
| 80 | Variable | Complete canonical descriptors; no trailing bytes |

Canonical descriptors sort by kind (`0` head, `1` tag), then unsigned name bytes.
Each descriptor contributes, without padding: kind u8; operation u8 (`0` PUT,
`1` FORCE_PUT, `2` DELETE); name length u16 little-endian; name bytes; expected
presence u8 and 16 raw expected bytes; target presence u8 and 16 raw target
bytes. Absent IDs contribute zero presence and sixteen zero bytes. The count is
stored separately; descriptor order in API input is irrelevant. The digest binds
kind, name, operation/force, exact expected/absence and exact target/absence.
Timestamp is excluded from matching but included in exact deletion guards.

Descriptors are unique by `(kind,name)`. Kinds are head/tag; operations are
put/force_put/delete. Put requires a target. Force put requires a head and present
expected ID. Delete requires a present expected ID and absent target. Tag put is
absent-only; tag delete compares an exact expected ID. Names use the ASCII profile
above. Presence flags MUST be 0/1; absent ID slots MUST be all zero. The stored
digest MUST match the descriptor bytes. Roots are sorted unique non-null targets.

Descriptor IDs are literals, not object references. Receipt metadata
MUST NOT retain objects or be included in a DMLL stream. Valid receipts
are not counted as refs or objects by integrity checks; a malformed key or
value is an invalid entry. Lookup of a malformed receipt at the selected
operation ID rejects rather than treating it as absent. Integrity checks validate
structure, not what a caller sent or whether the listed IDs still exist.

Matching binds the publication operation, every complete descriptor, the validated
descriptor digest and stream digest. `created_at` is excluded from intent matching
but included in exact-byte deletion guards. An operation-ID collision rejects with
`invalid_state` before consulting current targets. Every other version, including
v5/v6, MUST reject. Unsupported or malformed values are not migrated:
lookup/import reject with `integrity_error`, integrity checks report an invalid
entry, and collection rejects. The repository schema and other key families are
unchanged.
External incremental pieces/manifests, DMLK packs, verified index-tail caches,
saved intents/plans, native scratch indexes and validated temporary spools are
not LMDB repository entities or retention roots. Packed CAS changes no repository
schema or key family; its metadata and pack catalog live at the remote endpoint.
Incremental inventory materializes bounded native frames in a
read snapshot; it does not add stored inventory/progress metadata or native GC
roots. See [native inventory](transfer.md#native-incremental-inventory-and-receipt-isolation).

The receiver creates at most one retained receipt per operation ID across both
single-ref kinds and batches. Receipts survive head/tag changes and ordinary garbage collection.
Expiry is disabled by default. Explicit age pruning and opt-in publication TTL
below remove only receipts, independently of object retention. Successful fresh
IDs consume LMDB map capacity until pruned; no overwrite API exists.

### Push receipt inspection and guarded pruning

`dml_push_receipt_encode()` validates publication descriptors and copies canonical
DMLP v1 bytes to an initially empty `dml_buffer`; failure leaves it empty.
`dml_ref_updates_digest()` supplies the same canonical digest authority (also
allowing empty/tracking descriptor sets, whose tag put expectations may be present).
Neither operation reads a repository.

`dml_push_receipt_view_open()` validates complete caller bytes with
`invalid_argument` for damage. Its opaque view borrows immutable input until
`dml_push_receipt_view_close()`. `dml_push_receipt_view_info()` copies timestamp,
count, digests and sorted unique roots; that result survives close.
`dml_push_receipt_view_next()` advances a descriptor index, borrowing names and
copying IDs. No transaction or target lookup is retained. Failed calls do not
publish output handles or partial results.

These transactional APIs inspect only receipt metadata, never refs, graph
objects, stream files or external staging. All four reject unsupported LMDB
database flags with `integrity_error`:

- `dml_txn_push_receipt_get()` accepts a read or write transaction and copies the
  exact validated DMLP v1 value into one required, initially empty
  `dml_buffer`. The caller owns the returned bytes. Failure leaves the output
  unchanged; absence is `not_found`, malformed selected metadata `integrity_error`.
- `dml_txn_push_receipt_list()` visits operation IDs and exact validated values in
  lexicographic storage-key order, including earlier uncommitted writes. Invalid
  suffixes, malformed values or unsupported database flags reject with
  `integrity_error`. The required visitor receives borrowed bytes for its callback
  only and MUST NOT mutate the transaction. Visitor failure propagates unchanged;
  earlier callbacks may already have external effects. Get/list errors do not
  poison a write transaction or end it.
- `dml_txn_push_receipt_delete_expected()` requires a writable, nonpoisoned
  transaction, a valid operation ID and the exact previously inspected value.
  Invalid expected DMLP bytes are `invalid_argument`; an absent row is `not_found`,
  malformed stored value `integrity_error`, and different valid bytes
  `invalid_state`. It compares and deletes the selected row in that same write
  transaction. All write failures poison the transaction, so a failed batch or
  commit rolls back earlier deletions. Successful deletion becomes durable only
  on commit and changes no other receipts, refs, objects or external files.
- `dml_txn_push_receipt_prune_older_than(txn, cutoff_epoch_s, removed, error)`
  requires a writable, nonpoisoned transaction and a required count output. It
  removes every receipt with `created_at <= cutoff_epoch_s`, including earlier
  uncommitted receipts. Malformed receipt keys/values reject with
  `integrity_error`; any failure poisons the writer and leaves the count output
  unchanged, rolling back prior deletions on commit. Success returns the removed
  count without committing or touching refs, objects or external files.

Receipted native import optionally accepts `receipt_ttl_s > 0` with caller-supplied
`now_epoch_s`. In its publication transaction it prunes receipts with
`created_at < now_epoch_s - receipt_ttl_s` **before** receipt matching. Subtraction
is guarded: when `now_epoch_s <= receipt_ttl_s`, none expire. A successful retry
may commit expiry of neighboring receipts; a failed publication rolls expiry
back. Newly written receipts never expire in that transaction. TTL zero disables
this behavior. Read-only lookup, ordinary GC and compact do not apply a clock or
expire receipts. Callers can explicitly combine age pruning and GC in one writer.

Pruning permanently relinquishes the historical acknowledgment; it is not
cancellation, proof of failure, a tombstone, or permission to reuse the operation
ID. Callers MUST keep operation IDs permanently unique and quiesce/recover any
ambiguous in-flight push before pruning. A missing receipt describes only the
read snapshot: an in-flight push can still create one, and a post-prune retry
again faces the original publication guards. Same-tip head publication can create
a new receipt; a fresh tag publication still requires absence. Guards compare byte
values, not receipt generations; identical
value deletion/recreation with the same timestamp is indistinguishable. Receipt
expiry does not introduce a new repository schema or change object retention.

## Named remotes

A named remote associates one repository-local ASCII name with a backend name and
an opaque endpoint target. Both names MUST satisfy the shared
[name profile](objects.md#names-and-canonical-ordering). The value at
`meta/remotes/<name>` is packed without padding or a record envelope:

| Byte offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | ASCII `DMLR` |
| 4 | 1 | Version `1` |
| 5 | 1 | Backend name length `b`, 1–128 |
| 6 | 2 | Target length `t`, 1–4096, unsigned little endian |
| 8 | `b` | Backend name bytes, no terminator |
| `8 + b` | `t` | Target bytes, no terminator |

The total length MUST be exactly `8 + b + t`. The target MUST be nonempty,
NUL-free valid UTF-8 of at most `DML_REMOTE_TARGET_MAX_SIZE` (4096) bytes. The core
preserves those bytes without Unicode normalization or JSON/schema interpretation.
Invalid names/backends and empty, NUL-containing or oversized input targets return
`invalid_argument`; malformed input UTF-8 returns `invalid_utf8`. Stored malformed
values always return `integrity_error` instead.
The [Python helpers](python.md#named-remote-helpers) seal canonical target JSON;
credentials and runtime options are external, not persisted target data.
The [typed Python descriptor/handle layer](python.md#typed-remote-definitions-and-lazy-selectors)
uses this same metadata and transaction contract, not a new stored entity.

The four transactional operations are:

- `dml_txn_remote_create()` requires a writable, nonpoisoned transaction. An
  existing valid definition returns `invalid_state`; a corrupt definition returns
  `integrity_error`. Creation also MUST reject **any** row under the exact prefix
  `refs/remotes/<name>/`, including dangling refs and malformed suffixes or values.
  This orphan-namespace guard returns `invalid_state`. `origin2` does not block
  `origin`.
- `dml_txn_remote_get()` reads in a read or write transaction. It requires two
  distinct, non-null, initially empty `dml_buffer` outputs and returns owned copies
  of backend and target. Outputs remain unchanged on failure. An absent row returns
  `not_found`; a corrupt row returns `integrity_error`.
- `dml_txn_remote_list()` visits definitions in lexicographic storage-key order,
  using a prefix range scan, including earlier uncommitted changes. Every selected
  suffix and value MUST be valid; a malformed row or unsupported database flags
  returns `integrity_error`. A non-null visitor receives borrowed slices valid
  only during its callback and MUST NOT mutate the transaction. A non-`ok` visitor
  status stops the scan and propagates unchanged; earlier callbacks may have had
  external effects. It neither writes nor ends the transaction.
- `dml_txn_remote_delete_expected()` requires a writable, nonpoisoned transaction
  and valid expected backend/target bytes. Absence returns `not_found`, stored
  corruption `integrity_error`, and a bytewise expectation mismatch `invalid_state`.
  **Any** row under the same exact tracking prefix blocks deletion with
  `invalid_state`, even a dangling or malformed row.

Every remote-create/delete failure poisons its write transaction. Remote get/list
failures MUST NOT poison a write transaction. There is no overwrite/update API:
retargeting explicitly prunes tracking refs, deletes the expected old definition,
and creates its replacement in **one write transaction**. A stale expected tracking
tip, an unlisted tracking row, or any later failure rolls back the entire batch.
LMDB serializes writers; a fetch committed before that write transaction is visible
to its guards, and another writer cannot interleave within it.

Definitions are metadata, not refs, objects, or retention roots. Valid definitions
survive collection, do not retain history, and MUST NOT appear in DMLL streams
or native sync streams. A malformed key or value increments integrity
`invalid_entries` and blocks collection. The namespace guards cover both tracking
kinds and every malformed or old-layout row beneath the exact remote prefix.
Local `refs/index/<name>` rows never participate in these orphan-tracking guards,
even when an index name equals the remote name.

The existing low-level tracking import/apply operations still accept explicit
remote labels without a definition. Defining a remote does not authenticate an
endpoint, contact a network, or enforce an endpoint identity on these low-level
calls. Named-remote workflow callers must resolve and use the saved endpoint.
The additive [definition-guarded tracking receive](transfer.md#definition-guarded-tracking-receive)
variants instead compare the explicit named definition and original typed tracking
expectation in the same receiving writer, before insertion. Python confirmed-push
publication similarly compares its pinned definition and tracking in one short
already-local writer; neither mechanism reserves the definition across network IO.

## Transactions

`dml_txn_begin()` creates a read or write transaction. Object, ref and named-remote
operations occur inside a transaction; no public operation stores them outside one.

- Write commit makes the transaction's changes visible together through LMDB.
- Abort discards its changes.
- A failed object write, ref write, remote-definition write or garbage collection poisons its write
  transaction. A subsequent commit MUST abort the entire batch, including earlier
  successful puts and ref changes.
- Committing a read transaction is rejected and consumes/aborts the handle.
- `dml_txn_commit()` consumes and nulls its handle on success or failure.
- `dml_txn_abort()` consumes/nulls its handle and is safe for a null handle.

A `map_full` result requires the caller to close and reopen with a larger map and
retry the complete transaction. It does not mean a partial batch should be adopted.

## Writes and reference validation

`dml_txn_put_datum()` requires a valid packed datum. `dml_txn_put_object()` requires
an explicit expected type (node/DAG/tree/commit) matching the packed record. Both
derive the object's ID and check its direct references against records visible
in the storage transaction. Referenced objects must already exist or be inserted
earlier in the same batch.

References MUST resolve to valid records of the expected type with matching
key/content IDs. Direct relationships are:

| Object | Direct referenced types |
| --- | --- |
| Composite datum | Datum elements, keys and values |
| Literal node | Datum |
| Error node | ERROR datum |
| Sub-DAG-reference node | DAG |
| DAG | Root node and each binding node |
| Tree | Entry DAGs |
| Commit | Tree and each parent commit |

Missing new-object references return `not_found`; the existing composite-datum
API reports `invalid_kind` for missing children. An ID belonging to another type
normally does not exist in the expected typed keyspace and returns the same
missing-reference error. A record of the wrong type found under an expected key
returns `invalid_kind`. A `DML_NODE_ERROR` target that is a valid datum of any
kind other than `DML_DATUM_ERROR` also returns `invalid_kind` on both put and get.

These are **direct**, not transitive checks: referenced records' encoding and ID
are checked, but their own references are not recursively resolved. Construction
order provides a simple discipline, not a general graph-cycle proof or validation
of an externally corrupted store.

Insertion uses no-overwrite semantics:

- Re-inserting identical bytes under the same ID succeeds without replacing them.
- An existing value MUST never be replaced. A different valid encoding under the
  claimed ID produces an integrity error; malformed encoding or a wrong stored
  type produces the corresponding validation error.
- The public API exposes no overwrite or per-object deletion. Unreachable object
  removal is only available through [garbage collection](#explicit-garbage-collection).

## Reads and integrity

`dml_txn_get_datum()` and `dml_txn_get_object()` check the stored envelope, expected
record type, content ID and requested object's direct references using the same
rules as writes. They return copied, owned buffers rather than memory borrowed from
LMDB. See [records.md](records.md#c-api-ownership).

A missing object returns `not_found`. An object with a mismatched content-addressed
key returns `integrity_error`. Invalid encoding returns the relevant codec error.

After envelope validation, unsupported record types, including 7–10, return
`invalid_kind` without interpreting their bodies. At an immutable-object key they are invalid objects for integrity
checking and block [garbage collection](#explicit-garbage-collection). No tombstone
record, excision operation or physical-erasure API is implemented.

## Scoped node lookup

`dml_txn_lookup_node(txn, dag_id, name, out, error)` obtains a copied node ID from
one explicitly supplied DAG. It uses the validated DAG read, including all direct
root/binding checks. Names follow the [name profile](objects.md#names-and-canonical-ordering).
An invalid name returns `invalid_argument`; an absent local name returns `not_found`.
The operation does not descend into nested DAGs, resolve a ref, execute a node or
load its value. Errors are read failures and MUST NOT poison a write transaction.
Explicit descent reads a sub-DAG node and supplies its DAG ID to another lookup.
The current lookup scans the packed bindings sequentially.

## Refs

The `dml_txn_ref_*()` functions address local heads, including staging refs and
pins. The caller supplies a short name such as `main`; storage adds `refs/heads/`.
Names MUST satisfy the [ASCII name profile](objects.md#names-and-canonical-ordering).
Names are case-sensitive repository data, not filesystem paths.

- `dml_txn_ref_create()` MUST reject an existing ref with `invalid_state`, even if
  the supplied target is identical. It never overwrites.
- `dml_txn_ref_update()` MUST require an existing ref. Missing refs return
  `not_found`; an existing value whose width is not 16 bytes returns
  `integrity_error`. An update replaces the target, not an immutable object.
- Create/update MUST check that the supplied target is a valid commit with matching
  ID and valid direct tree/parent references. Targets inserted earlier in the same
  storage transaction are permitted. Target validation precedes the existence check.
- `dml_txn_ref_get()` copies the target ID, validates its commit and direct references,
  and returns `not_found` for an absent ref or absent target. Wrong-width ref values
  return `integrity_error`.
- Updating validates the new target, not the previous target's existence/integrity;
  a correctly sized dangling ref can therefore be explicitly repaired.

- `dml_txn_ref_delete_expected()` MUST compare the stored target ID against a
  non-null expected ID and delete the ref only on a match in the same write
  transaction. A missing ref returns `not_found`, a wrong-width value returns
  `integrity_error`, and a mismatch returns `invalid_state`. Like other ref write
  failures, these errors poison a writable transaction. The comparison uses the
  stored ID, not the commit bytes, so a correctly sized dangling ref can be
  removed explicitly. The guard compares IDs, not ref generations.

A storage transaction can publish an entire snapshot and its ref target atomically.
Moving or deleting a ref does not change historical object bytes or IDs. Update does
not impose ancestry/fast-forward policy or compare-and-swap semantics.

### Selected raw reads and guarded updates

`dml_txn_ref_read_raw()` selects one `dml_ref_kind` (`DML_REF_HEAD`,
`DML_REF_TAG` or `DML_REF_INDEX`) and name. A null remote selects a local ref;
a non-null remote selects typed tracking heads/tags (never index). It validates
the selected stored row's shape, copies its ID, and reports absence explicitly
through `present=false` with a zero ID. It does **not** read the target object or
materialize a ref list. Tracking reads also validate the selected remote's typed
namespace. Both output slots are cleared before validation and stay empty on
failure. Read failures do not poison a writer.

`dml_ref_expected` contains an explicit presence flag and a copied ID; the ID is
ignored for an absent expectation. `dml_txn_ref_check_expected()` compares this
original expectation against the same raw selection without dereferencing its
target. It accepts read or write transactions and does not poison a writer.
Malformed stored bytes return `integrity_error`; a well-formed presence/ID
mismatch returns `invalid_state`, including a missing expected row.

`dml_txn_ref_update_expected()` creates, replaces or deletes only a local head or
index ref in the caller's writer. A null target requests deletion, including an
absent/absent no-op. Its order is: validate arguments and transaction mode;
validate stored guard shape; compare the original expectation; validate a
non-null proposed commit and its direct references; then write. An identical
target is still validated before succeeding without a write. It does not enforce
ancestry or refresh guards, retry, open another writer or commit. Every native
mutation failure poisons the writer, so commit rolls back all prior work.

These additive services are guards-first. Existing unguarded create/update and
[tracking advance](#tracking-refs) retain their target-first contracts. Guards
compare values, not generations, and do not detect ABA.

### Atomic definition and tracking plans

`dml_txn_remote_apply_expected()` compares a `dml_remote_expected` (presence plus
exact backend/opaque target bytes) and a bounded array of `dml_tracking_update`
rows in one caller-owned write transaction. Each row identifies a tracking head
or tag name, its original `dml_ref_expected`, and one action:
`DML_TRACKING_KEEP` checks only the guard; `DML_TRACKING_PUT` validates and stores
the proposed commit; `DML_TRACKING_DELETE` removes a matching present row (or
leaves matching absence unchanged). Equal head/tag names are distinct; duplicate
typed destinations are invalid. `DML_TRACKING_UPDATE_MAX` is 256, including
explicit prune plans. Empty plans are allowed.

The definition action `DML_REMOTE_KEEP` requires no replacement and leaves its
bytes unchanged; it permits a selected subset of tracking rows. This is the
native post-ACK publication primitive: the caller establishes remote
acknowledgment **before** opening this writer. It performs no network operation
and cannot make remote publication and local tracking one transaction.
`DML_REMOTE_REPLACE` supplies a present replacement, including absent-only
creation; `DML_REMOTE_DELETE` supplies none. Replacement/deletion require only
tracking-delete rows and complete coverage of the existing exact remote
namespace. An unlisted row rejects the operation, rather than silently pruning
it. Replacement target bytes remain opaque, following [named remotes](#named-remotes).

All operand shapes and mode are checked first, followed by all stored definition
and tracking shapes, all original expectations, all proposed tracking targets,
and finally writes. Malformed stored data is `integrity_error`; a stale or
missing expected definition/ref or unlisted well-formed row is `invalid_state`.
No proposed target is dereferenced before every guard matches. Any native
failure poisons the writer: a stale final row, allocation failure, put/delete
failure or failed commit publishes **no** tracking row or definition operation,
including prior writes in that transaction. Inputs are borrowed only for the
call; the implementation copies guard IDs and streams namespace validation
without allocating a full enumeration. Callers retain ownership of commit/abort.

### Local tags

`dml_txn_tag_create/get/list/delete_expected()` address only `refs/tags/<name>`;
head and tracking operations never select tags. The shared ASCII name profile
applies, and equal names in different namespaces are independent.

- Create requires a writable, nonpoisoned transaction, validates the target commit
  and its direct tree/parent references, and rejects any existing tag with
  `invalid_state`, even at the same ID. Targets inserted earlier in the transaction
  are permitted. Target validation precedes the existence check, as for heads.
- Get accepts a read or write transaction, copies the ID only on success, and
  validates the target commit and direct references. Absence of the tag or target
  is `not_found`; wrong-width values are `integrity_error`. Read failures do not
  poison writes. Output is unchanged on failure.
- List uses the [ref enumeration](#ref-enumeration) contract and `dml_ref_visitor`;
  it visits only local tags and does not validate target objects.
- Expected-delete compares a non-null expected raw ID and removes only that row
  atomically in the write transaction. Absence is `not_found`, malformed width is
  `integrity_error`, and mismatch is `invalid_state`. It can release a correctly
  sized dangling tag without reading its target. Every create/delete failure
  poisons a writable transaction, rolling back the complete batch on commit.

There is no tag update or implicit tag authoring operation. Explicit deletion
followed by creation can reuse a name, including in one atomic transaction; guards
compare IDs, not generations, and do not detect ABA. Tags retain the same full
history/object closure as heads. They are not additional immutable object records
or transfer payloads. [Commit transfer](transfer.md#repository-behavior) can select
the observed commit ID without transporting or publishing its tag name.

### Index refs

`dml_txn_index_create/update/get/list/delete_expected()` select only
`refs/index/<name>`. Each takes one name using the shared ASCII name profile;
equal head, tag, tracking and index names are independent. Create, update, get,
expected-delete, output preservation and write poisoning follow the
[head-ref contract](#refs); list follows [ref enumeration](#ref-enumeration).
Expected-delete compares the raw ID, so a correctly sized dangling index ref can
be released without loading its target.

Index refs retain complete commit/parent/object closures, participate in integrity
checks, GC, statistics (`index`) and validated compact copies. They are local
staging/observation pointers, not remote refs: sync inventories, push and fetch
MUST NOT enumerate or publish them. Transfer may select an explicit commit ID,
but does not carry its index name. These native APIs do not define a builder
lifecycle or expose Python porcelain `repo.refs.index`.

### Tracking refs

A tracking ref records a local observation for `(remote, kind, name)`, where kind
is head or tag. Remote and name independently MUST satisfy the ASCII name profile.
The remote is a caller-supplied local label, not a path or URL; a
[named definition](#named-remotes) is optional at this low-level boundary.
Equal names across kinds are independent. Tracking never changes local heads or
local tags, does not convey local tag origin, and performs no network access.

The existing `dml_txn_tracking_ref_get/list/delete_expected()` APIs remain
**head-only**, selecting `refs/remotes/<remote>/heads/<name>`. Explicit
`dml_txn_tracking_tag_get/list/delete_expected()` equivalents select only
`refs/remotes/<remote>/tags/<name>`. Get uses the same validated commit/direct
reference and unchanged-output contract as `dml_txn_ref_get()`. Expected-delete
uses the same raw-ID comparison, statuses and transaction poisoning as local
head deletion; a correctly sized dangling target can be released explicitly.

`dml_txn_tracking_ref_advance_expected()` and
`dml_txn_tracking_tag_advance_expected()` advance only their respective tracking
kind in a caller-owned short write transaction. Operands are separate remote,
name, non-null already-local target commit ID, and nullable expected ID:

- `NULL expected` requires an absent row; otherwise a present raw ID MUST match.
  Presence mismatch (including a missing expected row) or a different ID returns
  `invalid_state`; a wrong-width stored value returns `integrity_error`.
- Target commit encoding, content ID and direct tree/parent references are
  validated before the expectation check, including for a same-tip no-op.
  Targets inserted earlier in the same transaction are allowed. Old target
  objects are not read, so a correctly sized dangling old row can be repaired.
- Success writes only the selected row, or nothing for a valid same-tip advance.
  No ancestry, network, acknowledgment, publication or remote identity is inferred.
  In particular, callers must separately establish confirmed push success before
  using this primitive to record it.
- Every write failure poisons the transaction; commit rolls back the entire
  batch, including earlier successful advances/deletes or definition changes.
  Read failures do not poison it. Guards compare values, not generations: an
  ID that moved away and back is indistinguishable (ABA).

Malformed or untyped old-layout rows are damage, not another tracking kind. Typed
operations fail closed on malformed selected tracking namespaces. Both kinds
retain complete history/object closures and participate in integrity, GC,
statistics and validated compaction. `tracking` remains the aggregate statistics
count for both kinds; local index refs have their own `index` count among the
25 Python statistics keys.
The existing [guarded tracking receive](transfer.md#guarded-tracking-receive)
and [local apply](transfer.md#guarded-local-apply) remain head-only; the latter can
advance a local head without changing tracking. Explicit tracking-tag receive
atomically imports a complete closure into only the tag tracking kind. There is
no tag apply operation.

### Ref enumeration

`dml_txn_ref_list()` visits local heads; `dml_txn_tag_list()` visits local tags;
`dml_txn_index_list()` visits local index refs.
`dml_txn_tracking_ref_list()` visits only tracking heads and
`dml_txn_tracking_tag_list()` only tracking tags, across all remotes or one
non-null, valid remote-name filter. The filter selects the exact namespace:
`origin` does not include `origin2`. Tracking scans validate both kinds beneath
the selected remote prefix(es), rejecting malformed or old-layout rows rather
than skipping them; valid rows of the other kind are not visited.
All enumeration operations accept read or write transactions, see earlier uncommitted changes
in that transaction, and MUST NOT write or end it. They scan their selected key
prefix in lexicographic storage-key order; unsupported database flags are rejected
with `integrity_error`.

Each selected row MUST have valid name components and a raw 16-byte target value.
Malformed selected keys or widths return `integrity_error`. Enumeration does not
load or validate target objects, so dangling refs remain visible. It is inspection,
not an integrity scan or proof that a target can be read. Unselected namespaces are
not checked.

A non-null visitor is required. Names and target IDs are borrowed only for the
callback; the visitor MUST NOT mutate the transaction. A non-`ok` visitor status
stops the scan and propagates with its error unchanged. Failures may occur after
earlier callbacks and do not undo their external effects. Enumeration failures,
including visitor or filter failures, MUST NOT poison a write transaction.

### Retention roots

Every ref is a retention root, including local heads, local tags, index refs, staging refs,
provenance pins, and tracking refs. Each retains its target commit and the full transitive
closure of its stored object references, including all parents. An object still
reachable through another ref remains retained after release. An imported commit
ID in the caller's memory is not a ref and does not itself retain any objects.
Releasing a ref does not collect objects.

## Snapshot integrity and reachability

`dml_txn_check_integrity()` scans the repository in one caller-owned read
transaction. It MUST NOT write or end the transaction. `ok` means the scan
completed, not that the repository is intact. If the scan fails (for example,
because allocation fails), the report is unchanged and the visitor is not called.

The scan checks known keys, schema, push receipt and named-remote structure, ref names and widths,
and object encodings, types, and content IDs. It follows typed references from all valid ref targets,
then checks the remaining locally valid objects. The report distinguishes:

- `refs` and `broken_refs`: ref rows and the subset with malformed names or
  values or a missing or invalid target commit. A valid target with a broken
  dependency is diagnosed through edges instead.
- `invalid_entries` and `invalid_objects`: unknown or malformed non-ref keys or
  bad metadata (including a missing schema), and invalid records at canonical
  object keys, respectively.
- `reachable_objects`: locally valid objects reached from refs, counted once
  even when several refs share them.
- `broken_reachable_edges` and `broken_unreachable_edges`: references to absent
  or invalid targets, error-node targets that are not ERROR datums, and traversal
  back edges that detect cycles, grouped by
  whether the source object was reached from a ref. These do not count indirect
  ancestors of a broken edge.
- `intact_unreachable_objects` and `broken_unreachable_objects`: locally valid
  objects not reached from any ref, distinguished by whether their full
  dependency closure is intact.

On completion, the optional visitor receives each intact unreachable `(type, ID)`
once. Copy the ID to keep it after the call. The visitor MUST NOT use the
repository or its transactions. Findings describe only that snapshot and the
references the checker could validate; a damaged graph may hide intended
reachability. The report is not a deletion plan and no object is collected.

Informative example, with an open repository handle:

```c
dml_txn *txn = NULL;
dml_repo_integrity report;
dml_error error = {0};
dml_status status = dml_txn_begin(repo, DML_TXN_READ, &txn, &error);
if (status == DML_OK) {
  status = dml_txn_check_integrity(txn, &report, NULL, NULL, &error);
  dml_txn_abort(&txn);
}
/* Only if status == DML_OK, inspect the report for damage and detached objects. */
```

## Explicit garbage collection

`dml_txn_collect_garbage(txn, &removed, error)` requires a caller-owned write
transaction and a non-null count output. It MUST scan the repository and remove
unreachable object rows in **that same write transaction**. The scan sees earlier
changes in the transaction, including inserted objects, new or moved refs, and ref
releases. It recomputes reachability from every ref through all typed references,
including commit parents. It does not accept an earlier integrity report, a list
of object IDs, or an alternative root set. LMDB serializes writers, so another
writer cannot change the roots between this scan and the deletions.

- Collection MUST reject any damage found by the full integrity scan, even in an
  unreachable object, or unsupported main database flags. It returns
  `integrity_error` and does not start deleting. If scanning or deletion fails
  for another reason, the operation returns that error.
- On success, `removed` is the number of object rows deleted in this call, possibly
  zero. No refs, metadata or reachable objects are removed or rewritten. With no
  refs, a clean repository has no retained objects.
- On failure, `removed` is unchanged. Failure poisons a writable transaction; a
  poisoned transaction cannot commit partial deletions or earlier writes. A null
  count output on a writable transaction returns `invalid_argument`. A missing,
  read-only or already poisoned transaction returns `invalid_state`.
- Collection does not end the transaction. A successful write commit makes the
  deletions durable; abort discards them. The count is not proof that the
  transaction committed. Later operations in the same transaction see the
  deletions, so creating a ref to a collected commit requires restoring its
  objects first. Objects added after the scan are not part of that call.

Collection is opt-in and scans the full repository while holding the write
transaction. It changes the logical contents of the database, not its format.
It does not repair damage, compact `data.mdb`, guarantee physical erasure, or
clean up external resources.

## Handle ownership and concurrency

Public declarations are in [repo.h](../../include/dml/repo.h).

- Repository and transaction output slots MUST initially be null.
- A transaction MUST be used and ended by its creating thread.
- Calls sharing one repository handle and its transactions require external
  synchronization; callers MUST NOT assume thread-safe concurrent use.
- Callers should share one repository handle for a physical repository within a
  process. Separate processes can open the same repository using LMDB locking.
- `dml_repo_close()` MUST reject a repository with active transactions. A successful
  close consumes and nulls its handle.

The ref primitives above do not combine import, expectation checks and publication.
For the receiving side of a fast-forward push, see [guarded publication](transfer.md#guarded-publication).
Neither contract provides exactly-once external execution.

## Informative example: current capability

```text
open/create local repository
begin write transaction
encode/insert datum 42, literal node, rooted DAG, tree entry example
encode/insert initial commit C1 referencing that tree
create ref main -> C1
commit storage transaction
begin another write transaction
encode/insert analogous 43 snapshot and commit C2 with parent C1
update ref main -> C2
commit storage transaction
close repository

in a fresh process, reopen repository and begin a read transaction
resolve main; read C2's tree/DAG/node/datum to obtain 43
follow C2's parent C1; read its snapshot to obtain 42
abort/end read transaction
close repository
```

## Implementation evidence

- [repo.c](../../src/repo.c): initialization, transactions, object and ref persistence.
- [Public repository API](../../include/dml/repo.h).
- [Finite core maintenance design](../../spec/maintenance_design.qnt) and
  [separate workflow ordering design](../../spec/maintenance_workflow_design.qnt):
  stated finite assumptions, safety invariants and negative controls, checked
  with TLC before implementation (not an implementation proof).
- [Core maintenance replay](../../spec/maintenance_rules.qnt),
  [public maintenance workflow](../../spec/maintenance_workflow_rules.qnt) and
  [native maintenance boundaries/faults](../../tests/repo_maintenance.c).

The [feasibility checkpoint](README.md#what-exists-today) preserves earlier tests and results.

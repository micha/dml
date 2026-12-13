# Architecture

## Authority boundary

This document owns the implemented module boundaries. The
[as-built specification](spec/README.md) owns the technical contracts.

The C core implements datums, literal and sub-DAG-reference nodes, named rooted
DAGs, trees, and commits with full-record content IDs. LMDB-backed transactions
persist immutable objects and atomically create, update, or release refs to commits,
alongside repository-local metadata.

- [error.h](../include/dml/error.h): status and error representation.
- [record.h](../include/dml/record.h): datum codecs, buffers, and ID text conversion.
- [object.h](../include/dml/object.h): object codecs, borrowed views, and name validation.
- [repo.h](../include/dml/repo.h): repository and transaction handles, typed object
  storage, scoped node lookup, head/tracking ref inspection and guarded release,
  [named remote metadata](spec/repository.md#named-remotes), a read-only
  integrity checker, explicit transactional garbage collection,
  [transaction-scoped statistics](spec/repository.md#repository-statistics), and
  [validated copy compaction](spec/repository.md#explicit-compaction). The separate
  read-only open avoids source-file resizing; compaction stages a private LMDB
  copy and validates it before no-overwrite publication, never replacing a live
  repository or performing implicit collection. These add no storage keys.
  Native remote
  create/delete owns the atomic exact-tracking-namespace guard; targets are bounded
  opaque UTF-8, not endpoint schemas. Ref enumeration validates row shape without
  loading targets; checking and collection instead share the same typed graph scan
  from ref roots. Valid remote definitions and push receipts are not roots or
  bundle payloads; malformed metadata blocks collection. Receipt get/list copies
  or visits validated historical bytes; guarded delete compares exact bytes in
  the caller's writer without loading graph objects or retaining them.
- [transfer.h](../include/dml/transfer.h): bounded snapshot export through native
  checked typed DFS and private LMDB scratch (`transfer_export.c`), record-local
  incremental inventory, and disk-backed exact-closure import with
  [atomic staging](spec/transfer.md#atomic-staging) and guarded receive for
  [push](spec/transfer.md#guarded-publication) and
  [fetch](spec/transfer.md#guarded-tracking-receive). Python `_record_stream.py`
  owns only argument conversion and the caller's read-snapshot lifetime.

xxHash, LMDB, utf8proc, and uriparser are private dependencies of the [C library](../README.md#install-and-link-the-c-library).
The [LMDB entity diagram](lmdb-entity-diagram.html) shows the implemented storage model.

The optional [Python core binding](spec/python.md) exposes direct calls to
a subset of the C API. The installed `daggerml.remotes` helper seals canonical JSON
endpoint targets through existing built-in schema validators, keeps credentials
and runtime options external, and composes explicit tracking-tip pruning with
native compare/delete/create in one transaction. It adds no remote discovery,
network access, or implicit sync selection; existing explicit-target sync
interfaces remain explicit. The incremental engine validates the same canonical
targets and discovers non-filesystem/non-SSH backends through the
[executable adapter protocol](spec/remote-adapters.md). `remote_adapter.py`
owns binary framing, capability negotiation, deadline and child reaping, while
`_object_store.py` owns repository validation, preflight, immutable readback,
scratch native validation and exact metadata receipts for every CAS backend.
The transport-neutral [native sync driver](spec/sync.md) owns captured-intent
transfer order, bounded missing-piece planning, original-snapshot publication
transitions and clean-close readiness. `_sync_driver.py` executes typed host IO;
scalar/batch resume and the CAS loading bridge share the native planner. No
repository or scratch transaction spans a driver action. Endpoint publication
services retain atomic import and CAS metadata-editing authority.
`_push_receipts.py` projects opaque native/CAS receipt values for list/inspection;
CAS pruning performs one guarded metadata CAS and releases only the selected
historical preflight pin, never a live-head check or immutable object.
Explicit [remote head deletion](spec/incremental-sync.md#guarded-remote-head-deletion)
uses `LocalEndpoint`'s existing native expected-delete transaction, optional
`head_delete` SSH/repository RPCs, or one original-ETag metadata CAS in
`_object_store.py`. It removes only a remote head, preserving local tracking,
historical receipts and immutable objects/staging. It adds no C API/storage key,
S3 delete/list call, tombstone or automatic retry.
Separate [explicit CAS GC](spec/incremental-sync.md#explicit-cas-garbage-collection)
lives in `_object_store.py`: complete disk-indexed namespace/live-closure validation,
exact metadata/inventory token and operator quiescence precede one-key deletion.
Only optional CAS `list_page`/`delete_object` IO is added to `remote_adapter.py`
and the standalone S3 package. Routine sync and metadata administration never
use these privileges. GC retains every live head and retained receipt, blocks
foreign names and never deletes metadata; interrupted subsets require reinspection.
It adds no native keys, API or LMDB diagram entities/boundaries.
The standalone `adapters/dml-remote-s3` package owns Boto3 and IO only; daggerml
has zero third-party runtime dependencies. Built-in LocalEndpoint and OpenSSH
remain stdlib-only. No adapter adds LMDB keys or holds a native write transaction
over network IO. The [Quint ref and public binding suites](../tests/README.md)
use that public module; the other core replay suites use a private build with
additional test instrumentation. The [incremental SSH endpoint](spec/incremental-sync.md)
frames typed record pieces and control messages; OpenSSH authenticates and
restricts the fixed-repository server command. The receiving core owns complete
stream validation and atomic publication. CAS publication uses one conditional
metadata replacement, not an LMDB transaction across remote objects. The installed [`dml` CLI](spec/cli.md) is a stdlib-only
application boundary in `daggerml.cli`: it selects exact local repository paths,
composes guarded ref/remote transactions, decodes local history/objects, and
resolves named remotes for incremental sync. Resume and read-only lookup use only
sealed saved state, never current remote definitions; runtime options remain
external. `dml serve` delegates to the fixed-repository incremental SSH endpoint.
Private stdlib-only `_staging_admin.py` owns [local sidecar inspection and guarded cleanup](spec/incremental-sync.md#external-staging-administration),
without opening LMDB or reaching caller-owned saved state. It uses no-follow
filesystem handles, a closed temporary grammar and exact full-inventory tokens;
quiescence is an operator precondition, not a process lock. Local filesystem fetch
recovery lives in `LocalEndpoint`, before transfer/publication, and reconstructs
only the exact saved native selection. No SSH/adapter recovery or cleanup wire
operation is added. The CLI adds no native storage keys or general remote execution layer.
The [feasibility checkpoint](https://github.com/micha/dml/tree/feasibility-complete)
preserves the earlier implementations and evidence without defining current behavior.

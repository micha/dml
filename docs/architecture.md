# Architecture

## Authority boundary

This document owns the implemented module boundaries. The
[as-built specification](spec-next/README.md) owns the technical contracts.

The C core implements datums, literal and sub-DAG-reference nodes, named rooted
DAGs, trees, and commits with full-record content IDs. LMDB-backed transactions
persist immutable objects and atomically create, update, or release refs to commits,
alongside repository-local metadata.

- [error.h](../include/dml/error.h): status and error representation.
- [record.h](../include/dml/record.h): datum codecs, buffers, and ID text conversion.
- [object.h](../include/dml/object.h): object codecs, borrowed views, and name validation.
- [repo.h](../include/dml/repo.h): repository and transaction handles, typed object
  storage, scoped node lookup, head/tracking ref inspection and guarded release,
  [named remote metadata](spec-next/repository.md#named-remotes), a read-only
  integrity checker, and explicit transactional garbage collection. Native remote
  create/delete owns the atomic exact-tracking-namespace guard; targets are bounded
  opaque UTF-8, not endpoint schemas. Ref enumeration validates row shape without
  loading targets; checking and collection instead share the same typed graph scan
  from ref roots. Valid remote definitions and push receipts are not roots or
  bundle payloads; malformed metadata blocks collection.
- [transfer.h](../include/dml/transfer.h): buffered commit export/import with an
  exact dependency closure, [atomic staging](spec-next/transfer.md#atomic-staging),
  and guarded receive for [push](spec-next/transfer.md#guarded-publication) and
  [fetch](spec-next/transfer.md#guarded-tracking-receive).

xxHash, LMDB, utf8proc, and uriparser are private dependencies of the [C library](../README.md#install-and-link-the-c-library).
The [LMDB entity diagram](lmdb-entity-diagram.html) shows the implemented storage model.

The optional [Python core binding](spec-next/python.md) exposes direct calls to
a subset of the C API. The installed `daggerml.remotes` helper seals canonical JSON
endpoint targets through existing built-in schema validators, keeps credentials
and runtime options external, and composes explicit tracking-tip pruning with
native compare/delete/create in one transaction. It adds no remote discovery,
network access, or implicit sync selection; existing explicit-target sync
interfaces remain explicit. The incremental engine validates the same canonical
targets and discovers non-filesystem/non-SSH backends through the
[executable adapter protocol](spec-next/remote-adapters.md). `remote_adapter.py`
owns binary framing, capability negotiation, deadline and child reaping, while
`_object_store.py` owns repository validation, preflight, immutable readback,
scratch native validation and exact metadata receipts for every CAS backend.
The standalone `adapters/dml-remote-s3` package owns Boto3 and IO only; daggerml
has zero third-party runtime dependencies. Built-in LocalEndpoint and OpenSSH
remain stdlib-only. No adapter adds LMDB keys or holds a native write transaction
over network IO. The [Quint ref and public binding suites](../tests/README.md)
use that public module; the other core replay suites use a private build with
additional test instrumentation. The installed [SSH transfer command](spec-next/ssh-transfer.md)
frames requests and commit bundles around those calls. OpenSSH authenticates the
connection and restricts the server command, while the receiving core owns
validation and atomic publication. The [direct S3 transfer command](spec-next/s3-transfer.md)
uses the core to validate full bundles and local tracking updates. For remote
publication it uses conditional writes to one S3 metadata object, not LMDB
transactions on S3. The installed [`dml` CLI](spec-next/cli.md) is a stdlib-only
application boundary in `daggerml.cli`: it selects exact local repository paths,
composes guarded ref/remote transactions, decodes local history/objects, and
resolves named remotes for incremental sync. Resume and read-only lookup use only
sealed saved state, never current remote definitions; runtime options remain
external. `dml serve` delegates to the fixed-repository incremental SSH endpoint.
The CLI adds no native storage keys or general remote execution layer.
The [feasibility checkpoint](https://github.com/micha/dml/tree/feasibility-complete)
preserves the earlier implementations and evidence without defining current behavior.

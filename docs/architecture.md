# Architecture

## Authority boundary

This document owns the implemented module boundaries. The
[as-built specification](spec/README.md#concept-ownership) owns technical contracts;
[validation policy](validation-policy.md) owns evidence requirements.

## Native library

One installed `libdml` exposes the [public headers](../include/dml/) through
`dml/dml.h` and installed `dml.pc` discovery. It requires neither Python nor an SDK.
The [LMDB entity diagram](lmdb-entity-diagram.html) distinguishes persisted
repository entities from application DAG conventions and external state.

| Boundary | Native implementation and authority |
| --- | --- |
| Records and objects | `record.c`, `object.c`, `object_id.c`, encoding/text/URI helpers: [records](spec/records.md), [objects](spec/objects.md), checked typed dependencies and content identity. |
| Repository | `repo.c`, `receipt.c`, `repo_check.c`: [transactions, typed refs, named remotes, receipts, integrity, GC, statistics and compact copies](spec/repository.md). |
| Local semantic services | `history.c`, `merge.c`, `profile.c`, `author*.c`: bounded [history](spec/history.md), guarded [merge](spec/merge.md), exact [profiles](spec/profile.md) and [authoring lifecycle](spec/author.md), over private checked-DAG/commit-graph helpers. |
| Builtins and recording | `builtin.c`, `calls.c`: fixed [evaluation/inspection](spec/builtin.md), [recording and closures](spec/calls.md), using ordinary DAGs rather than executable native record kinds. |
| Transfer and manifests | `transfer*.c`, `manifest.c`: [DMLL export/import](spec/transfer.md), [DMLM and typed pieces](spec/manifest.md), capture, inventory and bounded private LMDB scratch. |
| Structured identity and files | `structured.c`, `operation.c`, `operation_state.c`, `fs_identity.c`: [canonical JSON/targets](spec/structured.md), [saved-operation codecs, durable lifecycle and portable filesystem identity](spec/operation.md). |
| Offline administration | `admin.c`, `fs_identity.c`: [classification, exact tokens, no-follow containment and guarded cleanup](spec/admin.md), without opening LMDB. |
| Endpoints and synchronization | `endpoint*.c`, `sync.c`, `sync_outcome.c`: strict [protocol validation/repository dispatch](spec/endpoint.md), [transport-neutral actions/events and final session outcomes](spec/sync.md). |
| Packed CAS | `cas_pack.c`, `cas_frames.c`, `cas_metadata.c`, `cas_publish.c`, `cas_admin.c`, `cas_gc.c`, `cas_repack.c` and `sync_packed.c`: [DMLK codec/indexes, selected-record delta planning, original-ETag publication, nonretaining receipts, online repack and guarded GC](spec/cas.md). Hosts provide bounded I/O callbacks, not codec, graph, publication or collection policy. |

xxHash, LMDB, utf8proc, uriparser and the vendored yyjson/Ryu and pinned miniz integrations are
private implementation dependencies. Vendor headers and symbols are not public
C or wheel interfaces; [notices and provenance](../vendor/README.md) accompany
the relevant installations.

Local transaction services use caller-owned transactions; atomic repository
imports own their short writer. Native drivers and callback services hold no
repository or scratch transaction across host transport I/O. Original guards,
remote acknowledgement and guarded local tracking publication remain distinct;
see the owning contracts for exact ordering, ownership, bounds and uncertainty.

Packed remote `metadata.json` and immutable `packs/` live outside the repository.
The native verified `.dml-pack-cache/*.idx` cache stores descriptor-bound index
tails, not records or retention roots. Private ephemeral LMDB scratch indexes
also remain outside the repository and add no schema rows. Online repack changes
the catalog without deleting old physical packs; explicit GC requires all users
stopped and distinguishes default index/HEAD auditing from deep body/closure
auditing. See [packed CAS](spec/cas.md) for the authoritative boundaries.

## Host adapters

The optional CPython binding converts arguments/results, owns capsules and
integrates Python errors and lifetimes. [Installed host modules](spec/python.md#installed-host-surface)
retain value conversion, immutable wrappers, callbacks, thread/context/exception
integration, process/framing I/O, SDK/cache callbacks and presentation—not
independent domain codecs, persistence rules or synchronization/CAS policy.

The installed [`dml` CLI](spec/cli.md), also `python -m daggerml`, is the sole
public client grammar. Private sync modules are not executable clients.
`dml serve` is a restricted Python framing/process shell over native endpoint
dispatch under explicit grants; OpenSSH provides authentication and deployment
restrictions. The native library does not spawn SSH or implement a network SDK.

The separately installed [`dml-remote-s3`](spec/remote-adapters.md) package owns
Boto3, credential/runtime setup, bounded S3 I/O and its independent protocol/JSON
codec. It depends on neither `libdml` nor `daggerml`; the core Python package has
no third-party runtime dependencies. Independent test codecs and application
workflow oracles remain separate from production authorities.

[Installed-C consumers](../tests/README.md#installed-c-consumers), Python/CLI,
restricted-transport fixtures and wheel checks exercise these boundaries.
Configured CI platforms and unavailable runtime/external coverage must be
reported separately; source portability is not platform execution evidence.
The [feasibility checkpoint](https://github.com/micha/dml/tree/feasibility-complete)
preserves earlier implementations and evidence without defining current behavior.

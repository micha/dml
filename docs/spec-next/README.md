# DML: as-built specification

## Authority boundary

This document owns navigation, the implemented scope, and transfer entry-point
compatibility policy. The technical contracts belong to the documents below.
[Agreed design direction](../design-decisions.md) and the
[historical draft](../spec/overview.md) do not define implemented behavior.

## Concept ownership

| Topic | Authority |
| --- | --- |
| Datum kinds, canonical records, content identity, buffers, and errors | [Records and datums](records.md) |
| Nodes, DAGs, trees, commits, names, and borrowed views | [Snapshot and history objects](objects.md) |
| Repository initialization, storage keys, transactions, refs, named remotes, retention, integrity, and garbage collection | [Local repository and transactions](repository.md) |
| Binary commit bundle, disk-backed transfer file, export, atomic import, guarded push receipts, shared snapshot selection, local apply, and generic filesystem sync | [Commit transfer](transfer.md) |
| Resumable full sync, stable pieces, manifests, external staging and versioned filesystem/SSH/S3 workflows | [Resumable full sync](full-sync.md) |
| Incremental typed inventory, cross-snapshot/native record reuse, missing-record transport and S3 publication preflight/cache | [Incremental sync](incremental-sync.md) |
| Executable two-mode remote adapters, subprocess lifecycle, shared CAS-store validator and standalone S3 IO adapter | [Remote adapters](remote-adapters.md) |
| Unified installed `dml` commands, explicit local/named-remote selection, output schemas and exit status | [Unified CLI](cli.md) |
| Current and retained transfer entry points, private S3 helpers and removal/migration policy | [Transfer entry points and compatibility](#transfer-entry-points-and-compatibility) |
| Authenticated one-ref SSH exchange and restricted endpoint deployment | [SSH push and fetch](ssh-transfer.md) |
| Direct AWS S3 repository layout, guarded exchange, and receipt recovery | [Direct S3 push and fetch](s3-transfer.md) |
| Exact scale request and result handoff, offline tracked publication, and receipts | [Tracked scale handoff](recorded-scale-transfer.md) |
| Public CPython binding arguments, results, errors, handle lifetime, and named-remote helpers | [Python core binding](python.md) |
| Installed fixed built-ins, value nodes, and recorded call profiles | [Internal built-ins](../internal-builtins.md) |
| Installed implementation closures and synchronous node-call scopes | [Implementation-bound calls](../implementation-bound-calls.md) |
| Working vocabulary | [Glossary](glossary.md) |
| Documentation conventions | [Writing guidelines](../documentation-guidelines.md) and [agent guide](AGENTS.md) |

## What exists today

The [C core](../../src/) implements ten datum kinds, deterministic record encoding
and content IDs, literal and sub-DAG-reference nodes, rooted DAGs with named
bindings, named trees, and ordered-parent commits. An LMDB-backed repository
stores these objects and mutable refs under local storage transactions. It can
[check integrity and reachability](repository.md#snapshot-integrity-and-reachability)
without writing or [collect unreachable objects explicitly](repository.md#explicit-garbage-collection).
It can also export self-contained binary commit bundles by ID or local ref and
import them unpinned, under a new [staging ref](transfer.md#atomic-staging), or
with [guarded fast-forward publication](transfer.md#guarded-publication) or
[guarded tracking receive](transfer.md#guarded-tracking-receive). The
[filesystem example](../../README.md#push-and-fetch-between-filesystem-repositories)
and the installed [SSH command](ssh-transfer.md) use these operations to
exchange one ref between repositories. Both can opt in to a [durable push
receipt](transfer.md#receipted-guarded-publication) to acknowledge a successful
operation without republishing. The [direct S3 command](s3-transfer.md) uses
full bundles and conditional metadata publication in an AWS bucket prefix,
with its own historical receipts and read-only recovery. All three share an
[explicit source selection workflow](transfer.md#selecting-and-tracking-a-remote-snapshot).
A separate [guarded local apply](transfer.md#guarded-local-apply) can fast-forward
a head to an explicitly inspected tracking tip. The [tracked scale example](recorded-scale-transfer.md)
adds exact application selection over filesystem or SSH and can publish offline
once the result is tracked. The additive installed [full-sync-v1 workflow](full-sync.md)
transfers complete closures larger than the legacy bundle cap using bounded
record pieces, disk-backed native validation, new-process resume and guarded
publication across filesystem, restricted SSH and direct AWS S3. The separate
[incremental profile](incremental-sync.md) negotiates missing records across
snapshots, safely materializes matching native receiver records before network
I/O, and preserves complete-closure validation and guarded publication on all
three backends. Incremental non-filesystem/non-SSH transports now use the
[two-mode executable adapter seam](remote-adapters.md); the separately packaged
S3 adapter owns its SDK dependency, leaving daggerml runtime dependency-free.
The installed [unified `dml` CLI](cli.md) combines local administration,
read-only history/object inspection, guarded refs, named remote lifecycle and
explicit incremental sync without replacing the existing module entry points.
The [public headers](../../include/dml/) define the API, and the
[entity diagram](../lmdb-entity-diagram.html) shows the implemented storage layout.
The [Python core binding](python.md) exposes a subset of the local C operations
through an optional CPython package. The package records [fixed versioned
built-ins](../internal-builtins.md) and [implementation closures](../implementation-bound-calls.md)
using ordinary DAGs; this does not add native node types or a general evaluator.

The [feasibility checkpoint](https://github.com/micha/dml/tree/feasibility-complete)
contains the earlier application layers and validation evidence. It does not extend
this branch's implemented scope or establish current test coverage.

## Transfer entry points and compatibility

New repository workflows use the [unified `dml` CLI](cli.md) or
[`daggerml.incremental_sync`](incremental-sync.md). Incremental S3 resolves the
separately installed [`dml-remote-s3` adapter](remote-adapters.md#standalone-aws-s3-adapter);
`daggerml` itself declares no third-party runtime dependencies.

| Entry point or module | Status and boundary |
| --- | --- |
| `dml`, `daggerml.incremental_sync`, executable remote adapters | Current interface for new incremental-sync workflows. |
| `daggerml.ssh_transfer`, `daggerml.s3_transfer` | Installed, frozen transitional compatibility commands for the separate DMLB protocols. |
| `daggerml.full_sync` | Installed, frozen transitional compatibility command for the separate M1 exact-stream protocol. |
| `daggerml._sync_s3` | Retained private implementation of full-sync S3, not a public entry point. |
| Former `daggerml._incremental_s3` | Not installed or supported as an API; its embedded-client bridge exists only under `tests/` for replay. |

Frozen paths receive correctness and security fixes, not new transport features.
Any removal or migration of the retained compatibility paths must be a deliberate,
documented pre-`v1.0.0` decision with migration guidance. This cleanup sets no
removal date and does not silently migrate saved state, wire profiles, receipt
identities or remote layouts. Installing `dml-remote-s3` does not make its SDK
available in a separate legacy command's environment: legacy S3 commands need
Boto3 installed alongside `daggerml`, as specified by the
[direct S3 deployment contract](s3-transfer.md#deployment-and-limits).

## Development policy

Until `v1.0.0`, repositories and development state are ephemeral. Format and schema
numbers describe the current implementation, not a promise to migrate older state.
This does not authorize deleting unrelated data or unmanaged resources.

Document behavior as implemented. Use MUST, SHOULD, and MAY for normative contracts
and identify examples as informative. For current validation, see the
[development validation policy](../validation-policy.md).

# Native protocol endpoints

## Authority boundary

This document owns the installed `dml/endpoint.h` validators, transport-neutral
repository endpoint dispatch, ownership and action lifecycle. [Incremental
sync](incremental-sync.md#ssh-framing) owns SSH framing and workflows;
[remote adapters](remote-adapters.md#framing-and-lifecycle-normative) owns executable
framing, declarations and process closure. [Saved operations](operation.md),
[native manifests](manifest.md), [transfer](transfer.md), [repositories](repository.md)
and [administration](admin.md) own their underlying semantic decisions.

## Current protocol validation

`dml_endpoint_validate_capabilities` accepts SSH, executable repository or CAS-store
JSON. It requires the exact current declaration, mandatory typed refs/receipts/
batches for repository endpoints, and all current limits. Unknown, omitted,
mixed, scalar-only and predecessor declarations reject before staging.
Independent optional privileges are not routine-sync requirements. CAS GC is
only the paired `list_page`/`delete_object` permission; there is no `cas_gc` feature.
The transport contracts above define the exact fields and numeric bounds.
`get_range` is a known CAS transport feature and mandatory at packed-driver
negotiation. Ranged GETs validate exact inclusive two-uint64 bounds and slice
length. CAS deletion accepts only `packs/<64 lowercase hex>`; metadata, old
families and other keys reject before transport I/O.

`dml_endpoint_validate_request` checks the allowlisted verb's exact field schema
and envelope bound. `dml_endpoint_validate_reply` checks the corresponding exact
success/error envelope, bounded result and request-relative batch/selection
shape. Repository publication/lookup verbs reject packed null-digest intents
before staging. Receipt inspection validates complete native DMLP tokens for
repository projections; packed projections require `stream_sha256:null`, exact
canonical stored receipt tokens and native descriptor digests. Neither permits
mixed identity or fabricated stream hashes. `dml_endpoint_validate_result` separately validates the four native
maintenance result shapes, including consistent integrity/cleanup booleans and
sorted unique report paths/issues. These pure functions perform no IO.

JSON inputs MUST be canonical, duplicate-free and within the applicable
transport bounds. Invalid argument/storage overlap is rejected without touching
aliased storage. Service diagnostics use `dml_service_error`; `dml_status` has
no transport additions. Wire error allowlists remain protocol-specific: native
service categories do not become new wire statuses, and SSH does not accept the
executable/CAS-only error family. The SSH shell maps native guard conflicts to
`invalid_state` and filesystem permission failures to `storage_error`.

## Repository dispatch

`dml_endpoint_create` takes an existing UTF-8 repository path, map size,
protocol (SSH or executable repository), independent privilege bits and optional
receipt TTL. It copies options/path and the native repository identity, and
creates no staging. Each request checks that the copied identity still matches.
A handle is externally serialized; it cannot be reentered or shared concurrently.

A session requires one successful capability request before other operations.
`dml_endpoint_request` delegates ref/receipt operations, atomic publication,
manifest capture/inventory/assembly, reachable recovery, integrity/GC and staging
administration to the existing native services. It holds no transaction across
an IO action. Native administration remains the sole classification, token,
cleanup and no-follow authority; the endpoint does not duplicate its policy.
A denied privilege rejects before the affected staging or mutation and does not
make ordinary capability negotiation fail. Receipt inspection/pruning is base
functionality; expiry requires its separate grant. Positive TTL also requires
that grant.

The service emits these actions:

| Action | Host responsibility |
| --- | --- |
| `REPLY` | Write borrowed canonical JSON bytes followed by one newline. |
| `READ` | Supply 1–`size` raw bytes using `dml_endpoint_advance`; `size` is at most 64 KiB. |
| `WRITE` | Write the borrowed raw payload bytes, then acknowledge with an empty event. |
| `DONE` | Accept the next request. |
| `CLOSE` | Complete the transport's clean-close lifecycle. |

An empty `READ` is truncation. Payload length and SHA-256 are checked natively;
immutable digest names are not overwritten. Failure/destroy closes owned files
and removes unfinished owned payloads. Successful or already committed work is
not rolled back by a later transport/host failure. No automatic retry is implied.

Handles and action outputs MUST initially be NULL/zero and disjoint from inputs
and error storage. Failed calls leave empty output storage unchanged. Action
bytes borrow the endpoint only until its next request/advance or destruction;
asynchronous hosts MUST copy them. `dml_endpoint_destroy` releases the handle.

## Host boundary

The restricted Python `serve()` is only a fixed-command/framing/process/grants
shell over this API. No C server executable is installed. Local filesystem
workflow composition continues to use existing native services, including an
explicit borrowed repository handle; it does not reopen that handle through a
wire endpoint. [Shared sticky session outcomes](sync.md) are a separate native
boundary, not implemented by this endpoint API. Client action driving remains
workflow composition, not an endpoint service.

One installed `libdml` and public-only `dml.pc` expose the same API to C callers
without Python or an S3 SDK. The standalone S3 adapter retains its independent
stdlib protocol codec and SDK IO and does not link/import libdml or Python core.

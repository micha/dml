# Packed CAS remote design

Status: **proposed post-M30 replacement**, not implemented by M00.

## Authority boundary

This page is the entry point for the packed-CAS proposal; it does not duplicate
its contracts. The reconciled [packed-CAS v1 epic](plans/packed-cas-v1.md) owns
M00–M06 scope and gates, [frozen architecture](plans/packed-cas-v1/architecture.md)
owns exact proposed APIs/formats/ownership, and
[successor packets](plans/packed-cas-v1/handoffs.md) own bounded implementation
assignments. The [as-built map](spec/README.md) remains authoritative for shipped
behavior.

## Reconciliation with the native-core baseline

The [native-core-v1 epic](plans/native-core-v1.md#e-cas-services) deliberately
retained per-record CAS. Packed CAS follows that completed native architecture;
it is not a Python-owned `_object_store.py` rewrite or a revision of its old
M18/M25–M28 assignments. At planning baseline `afa0e03`, native metadata,
publication, administration, GC, operation state and synchronization services
already exist. The standalone S3 adapter supplies SDK I/O only.

The replacement is green-field `dml-cas-typed-refs-v1` →
`dml-cas-packed-v1`, with no coexistence, migration or fallback. It adds native
DMLF delta import, DMLK packs, private static MIT miniz and verified pack-index
caching on bounded ephemeral LMDB scratch. Python remains a thin host; no
production SQLite, Python pack codec or graph planner is introduced. The unified
`dml-sync-operation-v1` intent remains; packed mode has null stream/manifest
digests and empty pointers. Packed receipts acknowledge history without retaining
packs. Online repack never deletes old physical packs; explicit GC requires
quiescence and offers a deep closure audit.

The original draft's repo.h import placement, Python/SQLite engine, separate
packed intent profiles, receipt shapes, `tests/s3_fixture.py` path and four-stage
milestones are superseded by the reconciled plan. M00 changes **only** planning
documents and the [finite design model](../spec/s3_packed_remote_design.qnt), not
runtime code or `docs/spec/` contracts. Implementation milestones update owning
as-built contracts as behavior lands.

## Design verification

The finite model covers two concurrent writers, uncertain-outcome exact recovery,
operation-ID collisions, FF/guarded force/create-only tags, online repack, an old
snapshot reader, metadata-only administration and guarded quiescent GC. Exhaustive
TLC safety and six genuine negative mutations are M00 acceptance gates. Its
[comments and actions](../spec/s3_packed_remote_design.qnt) define exact bounds and
assumptions; passing it does not verify codecs, LMDB, SDKs, IAM, TLS or eventual
runtime implementation. See the [validation policy](validation-policy.md).

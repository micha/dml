# Packed CAS remote design

Status: **Completed post-M30 replacement**. This page preserves design history;
[packed CAS](spec/cas.md) owns implemented behavior.

## Authority boundary

This page is the historical entry point, not a competing contract. The completed
[packed-CAS v1 epic](plans/packed-cas-v1.md) records M00–M06 scope, prerequisite
SHAs and gates; [architecture](plans/packed-cas-v1/architecture.md) and
[packets](plans/packed-cas-v1/handoffs.md) preserve the agreed design and delivery
assignments. The [as-built map](spec/README.md) owns shipped behavior, including
[CAS](spec/cas.md), [DMLF transfer](spec/transfer.md),
[synchronization](spec/sync.md) and [adapter/IAM boundaries](spec/remote-adapters.md).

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
milestones were superseded by the reconciled plan. M00 changed **only** planning
documents and the [finite design model](../spec/s3_packed_remote_design.qnt).
M01–M05 implemented the native services and updated owning as-built contracts;
M06 reconciles navigation, walkthroughs and independent final acceptance.

## Design verification

The finite model covers two concurrent writers, uncertain-outcome exact recovery,
operation-ID collisions, FF/guarded force/create-only tags, online repack, an old
snapshot reader, metadata-only administration and guarded quiescent GC. Exhaustive
TLC safety and six genuine negative mutations are M00 acceptance gates. Its
[comments and actions](../spec/s3_packed_remote_design.qnt) define exact bounds and
assumptions; passing it does not verify codecs, LMDB, SDKs, IAM, TLS or the
runtime implementation. See the [validation policy](validation-policy.md).

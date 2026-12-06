# Incremental repository sync design

## Authority boundary

This is an informative preimplementation design and finite-model review record,
not an as-built contract. The design was implemented and independently reviewed;
[incremental sync](spec-next/incremental-sync.md) now owns application behavior,
[transfer](spec-next/transfer.md#disk-backed-full-closure-transfer) owns native
validation, and [validation evidence](incremental-sync-validation.md) records
actual final checks and the reviewed S3 preflight/source-verification refinements.

This records the original additive milestone. The later legacy-removal change
removed DMLB/M1 APIs and profiles rather than migrating them; see the current
[entry-point policy](spec-next/README.md#transfer-entry-points-and-compatibility).

## Selected design

An additive `dml-incremental-sync-v1` application/profile and restricted SSH token
use a new manifest version with each complete DMLL frame's typed object ID,
SHA-256 and exact size. Existing DMLB commands, full-sync-v1 state/layout and
receipt profiles are not reinterpreted or migrated.

Receivers inspect the selected manifest, not an unbounded global inventory.
Filesystem/SSH receivers materialize matching native records into verified
external immutable frame files under a native read snapshot. A small native
bounded frame export checks the requested record's encoding/type/content ID and
16-MiB limit before copying; it does not recursively read arbitrary large native
children or certify their closure. The complete native import remains the
validation authority. Inventory acknowledgment follows durable materialization
and closing that snapshot. No network operation holds a native transaction.
Native GC can delete its now-unpinned original objects without invalidating the
copied frame files. Verified external frames can also be reused across different
snapshots. Fetch performs the same native materialization in its local receiver,
even with a fresh state directory and no prior incremental cache.

Missing or lying availability cannot authorize publication. Assembly rechecks
frame length/hash and complete stream digest. Existing DMLL validation checks the
exact typed/all-parent closure, ordering and byte agreement; before insertion it
checks existing published history, so incoming or cached data cannot repair
old damage. Final native publication retains one atomic transaction, dirty-page
spill, explicit stale destination guard, and head-plus-profile-isolated receipt.
Fetch changes only the guarded tracking ref. Publication is never retried
implicitly after an ambiguous reply.

The new S3 prefix profile stores global immutable frame files and immutable
versioned manifests, with conditional checksum PUT/readback and service-validated
full-object SHA-256 checksum HEAD. A manifest's claimed hash alone is not native
validation. Before any staging PUT, all published heads and retained receipt
manifests/pieces are independently checksum checked, with disk-backed dedup and
optional explicit verified control-manifest caching. This prevents candidate
staging from repairing any published history. Before metadata CAS, the client validates full old and candidate
closures in scratch LMDB and independently checks every referenced remote
object's exact checksum/size. A fast-forward candidate's captured complete
all-parent closure supplies old payload bytes locally; checksum HEAD establishes
remote byte agreement without GETting that old payload. If no local verified
copy exists, validation must download it. Concurrent metadata changes lose the
single original conditional publication, including changes to unrelated heads.
Fetch independently checks selected source availability/checksums even when local
native reuse supplies every frame, before its local tracking transaction.
No remote deletion/GC/lifecycle expiry is supported. Trusted service checksums,
immutable writes and trusted authorized storage administrators remain assumptions.

## Design checks before behavior implementation

The finite Quint/TLC model covers shared records across two different snapshots,
native snapshot materialization versus stale inventory, native GC, durable stage
restart, corruption between advertisement and publication, old-history damage,
competing publication, guarded push/tracking fetch and lost acknowledgments.
It treats validated native bytes, strong verified frame identity, LMDB atomicity
and S3 checksum/CAS semantics as explicit abstraction boundaries, not proven
cryptographic or storage properties. Relevant negative controls must violate an
invariant, and important accepted/rejected scenarios must be reachable.

## Evidence plan

Keep raw evidence outside `build/`. Independently count first sync above 64 MiB
and a changed overwhelmingly shared snapshot for push and fetch on filesystem,
real restricted OpenSSH and installed Boto3/SigV4 local conditional/checksum S3.
Count actual body bytes both directions, including validation readbacks, and
separately count HEAD, metadata and manifest requests. Include a cold native
receiver with no incremental staging, no-new/same-tip, all-parent ancestry,
stale guards, corrupt/missing native/remote/staged data, GC/concurrent writers,
new-process resume, captured source movement/removal, lost piece/final replies,
historical receipts without source/payload, offline inspect/apply and no early
refs. Preserve native rollback/reader/spill resource checks and report disk,
map/index/manifest/cache growth without claiming constant total RSS. Run the
final `scripts/check.sh --quint`, installed C/wheel consumers, risk-appropriate
Valgrind, independent cross-review and required hosted CI on the final head.

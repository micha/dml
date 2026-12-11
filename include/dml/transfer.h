#ifndef DML_TRANSFER_H
#define DML_TRANSFER_H

#include "dml/repo.h"

#define DML_REF_BATCH_MAX 256u
typedef enum { DML_REF_HEAD = 0, DML_REF_TAG = 1 } dml_ref_kind;
typedef enum { DML_REF_PUT = 0, DML_REF_FORCE_PUT = 1, DML_REF_DELETE = 2 } dml_ref_update_op;
typedef struct {
  dml_ref_kind kind;
  dml_bytes name;
  dml_ref_update_op op;
  const dml_object_id *expected; /* NULL requires absence. */
  const dml_object_id *target;   /* Required for put; NULL for delete. */
} dml_ref_update;

/* Atomic 1..256 unique (kind,name) updates and one historical DMLP v6 receipt.
 * PUT heads require absence or exact expected + target-specific parent ancestry;
 * FORCE_PUT is heads-only and requires exact expected; tags are create-only.
 * DELETE requires exact expected and NULL target; it compares raw IDs and may
 * release dangling refs. ALL guards and PUT/FORCE old-target damage checks
 * precede insertion. One dependency-first DMLL v2 stream contains exactly
 * the unique put targets' closures (0 roots/frames for delete-only). v1 remains
 * accepted when its one root equals the complete target set. Shared objects are
 * inserted once. Every failure rolls back refs, objects, receipt and TTL pruning.
 * Names/paths/readiness/limits are as below. Retry identity is SHA256 of canonical
 * sorted descriptors plus whole-stream SHA256, excluding creation time; matching
 * historical receipt bypasses current refs/objects. TTL rules match v5. */
dml_status dml_repo_apply_batch_file_receipt(dml_repo *repo, const char *path,
    const char *scratch_path, const dml_ref_update *updates, size_t count,
    dml_bytes operation_id, uint64_t now_epoch_s, uint64_t receipt_ttl_s, dml_error *error);
/* Read-only exact-intent lookup. No current refs/objects or silent expiry.
 * NOT_FOUND is not proof of nonpublication. Never auto-resubmit an unknown
 * outcome. Shares operation-ID namespace with single-ref v5 receipts. */
dml_status dml_repo_lookup_batch_push_receipt(dml_repo *repo, dml_bytes operation_id,
    const dml_ref_update *updates, size_t count, dml_bytes stream_sha256, dml_error *error);
/* Atomic tracking receive: PUT descriptors only; head/tag rewinds allowed and
 * tag expected may be present. Validate pinned backend/target and ALL expected
 * tracking tips in one writer before insertion, then advance all refs together.
 * No local heads/tags, receipts or remote IO. Stream roots exactly equal targets.
 * count=0 is permitted only for empty-stream definition-guarded ACK validation. */
dml_status dml_repo_import_file_tracking_batch_remote_expected(dml_repo *repo,
    const char *path, const char *scratch_path, dml_bytes remote,
    const dml_ref_update *updates, size_t count, dml_bytes expected_backend,
    dml_bytes expected_target, dml_error *error);

/* Apply an explicitly inspected tracking tip to a head atomically. Both ref
 * expectations must match; expected_tracking is required and NULL expected_head
 * requires absence. The tracking closure must be intact, and an existing head
 * must equal the tracking tip or one of its commit ancestors. Same-tip success
 * writes nothing. The repository must have no active transactions. */
dml_status dml_repo_apply_tracking(dml_repo *repo, dml_bytes remote, dml_bytes tracking_name,
                                   const dml_object_id *expected_tracking, dml_bytes head_name,
                                   const dml_object_id *expected_head, dml_error *error);

/* Export one canonical DMLL frame (24-byte header plus packed record) from a
 * caller-owned READ transaction to an exclusive fresh trusted local path.
 * Supports datum through commit. Checks this record's encoding/type/key ID and
 * 16-MiB packed-record bound before copying; does NOT validate its references
 * or certify a closure. Does not end the transaction or write repository state.
 * Failure removes only its own output. Caller owns fsync, strong-hash verification,
 * dependency traversal, complete-stream assembly and immutable staging. */
dml_status dml_txn_export_record_file(dml_txn *txn, dml_record_type type,
                                       const dml_object_id *id, const char *path,
                                       dml_error *error);

/* Disk-backed single-root DMLL v1/v2 import. Paths are trusted local C strings. The repository
 * must have no active transactions. Scratch must not exist: it is an ephemeral
 * private LMDB index (8 GiB map on 64-bit POSIX; 256 MiB on Windows or 32-bit),
 * removed on return. Windows can reserve map capacity on disk. Validated bytes
 * are copied into a private spool before opening the receiving transaction.
 * Transfer heap data and dirty payload pages are record-bounded; native spill-ID
 * metadata/page cache are separate, not constant-RSS promises. Limits: 16,777,216
 * frames, 16 MiB packed record, 1 TiB encoded bytes. Input must be the complete
 * exact dependency-first closure of its selected commit (last for v1). Failures leave objects,
 * refs and out unchanged. The root output is required and set only on success. */
dml_status dml_repo_import_file(dml_repo *repo, const char *path, const char *scratch_path,
                                 dml_object_id *out, dml_error *error);
/* Create a new head atomically with import; never replace an existing head,
 * even if it already targets the root. Names use dml_name_validate(). */
dml_status dml_repo_import_file_staged(dml_repo *repo, const char *path, const char *scratch_path,
                                        dml_bytes name, dml_object_id *out, dml_error *error);
/* NULL expected requires absence. Otherwise the head must equal expected, and
 * its complete local closure must match the incoming stream. Publication must
 * fast-forward through any commit-parent edge. Valid same-tip receive writes
 * nothing. */
dml_status dml_repo_import_file_expected(dml_repo *repo, const char *path, const char *scratch_path,
                                         dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *error);
/* Lease-checked head receive allowing non-fast-forward replacement. expected
 * is required. Only ancestry is relaxed: an old tip inside the stream requires
 * its complete byte-matching local closure; otherwise its direct links must
 * validate. Same-tip success writes nothing. */
dml_status dml_repo_import_file_expected_force(dml_repo *repo, const char *path,
    const char *scratch_path, dml_bytes name, const dml_object_id *expected,
    dml_object_id *out, dml_error *error);
/* Receive to (remote,name) tracking namespace, not a head. Exact expectation
 * required, but rewind/divergence is allowed. An old tip inside the stream must
 * have a byte-matching complete local closure; outside it, its direct links
 * must be valid. Valid same-tip receive writes nothing. */
dml_status dml_repo_import_file_tracking(dml_repo *repo, const char *path, const char *scratch_path,
                                         dml_bytes remote, dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *error);
/* DMLP v5 guarded head publication. operation_id is a repository-wide valid
 * name. force requires exact expected and relaxes only ancestry as above.
 * Creation time is caller-supplied UTC epoch seconds and excluded from retry
 * identity. ttl=0 disables expiry; otherwise receipts strictly older than
 * now_epoch_s-receipt_ttl_s are pruned atomically before matching/publication.
 * Failed publication rolls pruning back; a new receipt is never auto-pruned.
 * First success stores a durable receipt atomically with publication (or alone
 * for same-tip). A matching retry returns the historical root without resolving
 * current refs/objects; only configured TTL pruning may write on a retry.
 * Different intent returns INVALID_STATE.
 * Identity includes kind, force, name, expected tip/absence, root and SHA-256 of ALL DMLL
 * bytes. Receipts retain no objects and survive GC. */
dml_status dml_repo_import_incremental_file_expected_receipt(dml_repo *repo,
                                                             const char *path,
                                                             const char *scratch_path,
                                                             dml_bytes name,
                                                             const dml_object_id *expected,
                                                             dml_bytes operation_id,
                                                             bool force, uint64_t now_epoch_s,
                                                             uint64_t receipt_ttl_s,
                                                             dml_object_id *out,
                                                             dml_error *error);
/* Read-only historical lookup, no stream/current refs/objects needed. Digest
 * is exactly 32 raw whole-stream SHA-256 bytes. Match returns root; no row is
 * NOT_FOUND (not proof of failure), a different intent INVALID_STATE, malformed
 * metadata INTEGRITY_ERROR. Same handle/name/output rules as import. */
dml_status dml_repo_lookup_incremental_file_push_receipt(dml_repo *repo,
                                                        dml_bytes operation_id,
                                                        dml_bytes name,
                                                        const dml_object_id *expected,
                                                        const dml_object_id *root,
                                                        dml_bytes stream_sha256,
                                                        bool force,
                                                        dml_object_id *out,
                                                        dml_error *error);

/* Explicit tracking-tag receive, otherwise the same closure validation, atomic
 * expected-ID/absence CAS, damage checks and rewind/divergence rules as the
 * head-only dml_repo_import_file_tracking(). Never changes a head or local tag. */
dml_status dml_repo_import_file_tracking_tag(dml_repo *repo, const char *path,
                                             const char *scratch_path, dml_bytes remote,
                                             dml_bytes name, const dml_object_id *expected,
                                             dml_object_id *out, dml_error *error);
/* Definition-guarded tracking receive. The explicit remote name selects both
 * tracking label and saved definition. Compare expected backend/opaque UTF-8
 * target byte-exact in the receiving writer BEFORE insertion or tracking CAS,
 * including same-tip. Missing/changed definition is INVALID_STATE; malformed
 * stored definition retains INTEGRITY_ERROR. All legacy import rules apply;
 * failure leaves committed state and output unchanged. No IO reservation/ABA. */
dml_status dml_repo_import_file_tracking_remote_expected(dml_repo *repo, const char *path,
    const char *scratch_path, dml_bytes remote, dml_bytes name, const dml_object_id *expected,
    dml_bytes expected_backend, dml_bytes expected_target, dml_object_id *out, dml_error *error);
dml_status dml_repo_import_file_tracking_tag_remote_expected(dml_repo *repo, const char *path,
    const char *scratch_path, dml_bytes remote, dml_bytes name, const dml_object_id *expected,
    dml_bytes expected_backend, dml_bytes expected_target, dml_object_id *out, dml_error *error);

/* Absent-only local-tag publication with a DMLP v5 receipt. A fresh operation
 * rejects ANY existing tag, including the same root. Exact historical receipt
 * retry returns the original root without resolving current refs/objects;
 * only configured TTL pruning may write. Input is fully parsed/validated first.
 * now_epoch_s and receipt_ttl_s have the same rules as the head receipt API.
 * Operation IDs share the head receipt namespace; kind is part of identity.
 * Objects, tag and receipt commit atomically; failures leave out unchanged. */
dml_status dml_repo_import_incremental_file_tag_receipt(dml_repo *repo,
                                                        const char *path,
                                                        const char *scratch_path,
                                                        dml_bytes name,
                                                        dml_bytes operation_id,
                                                        uint64_t now_epoch_s, uint64_t receipt_ttl_s,
                                                        dml_object_id *out,
                                                        dml_error *error);
/* Read-only exact historical tag receipt lookup: no stream/current refs/objects
 * required. Same status/output rules as the head-only lookup above. */
dml_status dml_repo_lookup_incremental_file_tag_push_receipt(dml_repo *repo,
                                                            dml_bytes operation_id,
                                                            dml_bytes name,
                                                            const dml_object_id *root,
                                                            dml_bytes stream_sha256,
                                                            dml_object_id *out,
                                                            dml_error *error);

#endif

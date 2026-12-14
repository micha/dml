#ifndef DML_TRANSFER_H
#define DML_TRANSFER_H

#include "dml/repo.h"
#include "dml/service.h"

/* A NULL expected selects the live ref and adds its root. Otherwise require
 * exact equality before reading any selected objects; supplied roots remain
 * authoritative. Only local heads/tags are selectable, never tracking refs. */
typedef struct {
  dml_ref_kind kind;
  dml_bytes name;
  const dml_object_id *expected;
} dml_export_selection;
typedef struct {
  const dml_object_id *roots;
  size_t root_count;
  const dml_export_selection *selections;
  size_t selection_count;
  bool reachable_only;
} dml_export_options;
typedef struct {
  dml_object_id roots[DML_REF_BATCH_MAX];
  size_t root_count;
  uint64_t record_count, total_bytes;
  uint8_t sha256[32];
} dml_export_result;

/* Export canonical DMLL v1 from exactly one caller-owned READ snapshot. Roots
 * are copied, sorted and deduplicated (0..256); all typed dependencies and every
 * ordered parent are validated and emitted once, dependency-first. Empty roots
 * produce the canonical delete-only empty stream. No writer or network IO.
 * reachable_only authorizes roots ONLY from live local head/tag commit ancestry
 * in this same snapshot, not index, tracking, receipt or GC retention.
 * path must be fresh; scratch_parent is a trusted directory (NULL: system temp).
 * Scratch is a new private .dml-export-* directory with one 'index' LMDB file,
 * never the repo environment: fixed 8 GiB map on 64-bit POSIX, 256 MiB on
 * Windows/32-bit, no growth/fallback. Bounds: 16,777,216 records and dependency
 * entries, 16 MiB/record, 1 TiB/stream, 64 KiB copy blocks, 256 selections.
 * File content and POSIX parent directory (where supported) are fsynced before
 * success. Failure removes only owned output and
 * scratch; cleanup diagnostics are separate. Windows directory durability is
 * not guaranteed. out must be zero-initialized and separate from all inputs,
 * txn/repo state and error; it remains unchanged on failure. Success owns copied
 * inline roots/counts/digest, with no borrowed pages or destroy operation. */
dml_service_code dml_txn_export_file(dml_txn *txn, const char *path,
    const char *scratch_parent, const dml_export_options *options,
    dml_export_result *out, dml_service_error *error);

/* Atomic 1..256 unique (kind,name) updates and one historical DMLP v1 receipt.
 * PUT heads require absence or exact expected + target-specific parent ancestry;
 * FORCE_PUT is heads-only and requires exact expected; tags are create-only.
 * DELETE requires exact expected and NULL target; it compares raw IDs and may
 * release dangling refs. ALL guards and PUT/FORCE old-target damage checks
 * precede insertion. One dependency-first DMLL v1 stream contains exactly
 * the unique put targets' closures (0 roots/frames for delete-only). Roots are
 * sorted unique commit IDs; no alternate single-root header is accepted. Shared objects are
 * inserted once. Every failure rolls back refs, objects, receipt and TTL pruning.
 * Names/paths/readiness/limits are as below. Retry identity is SHA256 of canonical
 * sorted descriptors plus whole-stream SHA256, excluding creation time; matching
 * historical receipt bypasses current refs/objects. TTL rules match scalar receive. */
dml_status dml_repo_apply_batch_file_receipt(dml_repo *repo, const char *path,
    const char *scratch_path, const dml_ref_update *updates, size_t count,
    dml_bytes operation_id, uint64_t now_epoch_s, uint64_t receipt_ttl_s, dml_error *error);
/* Read-only exact-intent lookup. No current refs/objects or silent expiry.
 * NOT_FOUND is not proof of nonpublication. Never auto-resubmit an unknown
 * outcome. Shares operation-ID namespace with single-ref receipts. */
dml_status dml_repo_lookup_batch_push_receipt(dml_repo *repo, dml_bytes operation_id,
    const dml_ref_update *updates, size_t count, dml_bytes stream_sha256, dml_error *error);
/* Atomic tracking receive: PUT descriptors only; head/tag rewinds allowed and
 * tag expected may be present. Validate pinned backend/target and ALL expected
 * tracking tips in one writer before insertion, then advance all refs together.
 * No local heads/tags, receipts or remote IO. Stream roots exactly equal targets.
 * Requires 1..256 updates; empty streams are reserved for delete-only publication.
 * Use dml_txn_remote_apply_expected() for definition-only validation without a stream. */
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

/* Import DMLF v1 into a live caller-owned WRITE transaction; never begins,
 * commits or ends it and never changes refs or receipts. NULL, READ or poisoned
 * txn returns INVALID_STATE before inspecting path. Once a usable writer is
 * established, EVERY failure (including NULL/empty path or IO/close failure)
 * poisons it: abort is required and commit rejects/rolls back all caller writes.
 * DMLF: "DMLF", LE u32 version 1, LE u64 count, then count canonical 24-byte
 * record headers + packed bytes as emitted by dml_txn_export_record_file().
 * Count 0 with exact EOF is valid. No roots, padding or trailing bytes. Limits:
 * 16,777,216 frames, 20..16 MiB packed bytes/record, 1 TiB complete file.
 * Every typed dependency (including all parents and ERROR targets) must resolve
 * in the current txn or earlier frames; no forward edges or repository export.
 * Exact existing bytes/repeated frames are reused; conflicting bytes reject.
 * One reusable <=16-MiB buffer; each stored/reused record spills unpublished
 * pages without committing. Abort also rolls back spills. Paths are trusted
 * local C strings. Inputs, txn/repo state and optional error must be disjoint. */
dml_status dml_txn_import_frames_file(dml_txn *txn, const char *path,
                                       dml_error *error);

/* Disk-backed single-root DMLL v1 import. Paths are trusted local C strings. The repository
 * must have no active transactions. Scratch must not exist: it is an ephemeral
 * private LMDB index (8 GiB map on 64-bit POSIX; 256 MiB on Windows or 32-bit),
 * removed on return. Windows can reserve map capacity on disk. Validated bytes
 * are copied into a private spool before opening the receiving transaction.
 * Transfer heap data and dirty payload pages are record-bounded; native spill-ID
 * metadata/page cache are separate, not constant-RSS promises. Limits: 16,777,216
 * frames, 16 MiB packed record, 1 TiB encoded bytes. Input must be the complete
 * exact dependency-first closure of its sole selected commit. Failures leave objects,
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
/* DMLP v1 guarded head publication. operation_id is a repository-wide valid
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

/* Absent-only local-tag publication with a DMLP v1 receipt. A fresh operation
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

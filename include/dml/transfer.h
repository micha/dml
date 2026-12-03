#ifndef DML_TRANSFER_H
#define DML_TRANSFER_H

#include "dml/repo.h"

/* Export the exact transitive dependencies of a commit, including the commit.
 * The repository must have no active transactions. Output must be empty;
 * failures leave it empty. The caller frees the result with dml_buffer_free(). */
dml_status dml_repo_export_commit(dml_repo *repo, const dml_object_id *root,
                                  dml_buffer *out, dml_error *error);

/* Resolve a head and export its commit from the same read snapshot.
 * Uses the same handle and output rules as export by ID. A missing ref returns
 * DML_NOT_FOUND; a present ref with missing objects returns DML_INTEGRITY_ERROR. */
dml_status dml_repo_export_ref(dml_repo *repo, dml_bytes ref_name,
                               dml_buffer *out, dml_error *error);

/* Import a self-contained commit bundle atomically, without changing refs.
 * The repository must have no active transactions. The input is borrowed for
 * the call. The root ID is written only after successful commit. */
dml_status dml_repo_import_commit(dml_repo *repo, dml_bytes bundle,
                                  dml_object_id *out, dml_error *error);

/* Import and create a local ref to the bundle root in one write transaction.
 * Uses the same bundle, handle and output rules as unpinned import. The name
 * must satisfy dml_name_validate(); an existing ref is never replaced, even if
 * it already targets the root. Failure leaves objects, refs and out unchanged. */
dml_status dml_repo_import_commit_staged(dml_repo *repo, dml_bytes bundle, dml_bytes ref_name,
                                         dml_object_id *out, dml_error *error);

/* Import and publish to a local ref in one write transaction. NULL expected
 * requires an absent ref; otherwise the old tip must equal expected and be the
 * new tip or one of its commit ancestors. Its complete local closure must
 * already match the bundle. A valid same-tip receive writes nothing. Uses the
 * same bundle, name, handle and output rules as staged import. */
dml_status dml_repo_import_commit_expected(dml_repo *repo, dml_bytes bundle, dml_bytes ref_name,
                                           const dml_object_id *expected, dml_object_id *out,
                                           dml_error *error);

/* Opt in to a durable guarded-push receipt. operation_id is a repository-wide
 * caller-selected name satisfying dml_name_validate(). The first success stores
 * the receipt atomically with publication (or alone for a valid same-tip push).
 * A later request with that ID and the same head, expectation and exact bundle
 * fingerprint returns the original root without consulting the current head or
 * its objects or writing anything. A different intent returns DML_INVALID_STATE.
 * Uses the guarded import's bundle, handle and output rules. Receipts do not
 * retain objects and are never pruned by garbage collection. */
dml_status dml_repo_import_commit_expected_receipt(dml_repo *repo, dml_bytes bundle, dml_bytes ref_name,
                                                   const dml_object_id *expected, dml_bytes operation_id,
                                                   dml_object_id *out, dml_error *error);

/* Look up the exact guarded-head DMLB v1 / SHA-256 receipt in a read snapshot.
 * operation_id and ref_name must satisfy dml_name_validate(). expected is the
 * original expected tip (NULL means absence); root is the selected commit ID.
 * bundle_sha256 is the 32 raw SHA-256 bytes of the entire original DMLB input.
 * The repository must have no active transactions. Lookup needs no bundle
 * bytes and does not inspect current refs or objects.
 * Match writes the historical root to out. No row returns DML_NOT_FOUND, not
 * proof of failure. A different valid intent returns DML_INVALID_STATE; a
 * malformed retained row returns DML_INTEGRITY_ERROR. Errors leave out unchanged. */
dml_status dml_repo_lookup_push_receipt(dml_repo *repo, dml_bytes operation_id, dml_bytes ref_name,
                                         const dml_object_id *expected, const dml_object_id *root,
                                         dml_bytes bundle_sha256, dml_object_id *out, dml_error *error);

/* Import and publish to a tracking ref, not a local head. NULL expected
 * requires an absent tracking ref; otherwise the stored tip must match.
 * Unlike push, this allows a rewind or divergence. An existing tip in the
 * bundle must already have a matching local closure; one outside the bundle
 * is checked with its direct references. Same-tip receive writes nothing.
 * Uses the same handle, output and component name rules as the above. */
dml_status dml_repo_import_commit_tracking(dml_repo *repo, dml_bytes bundle, dml_bytes remote,
                                           dml_bytes ref_name, const dml_object_id *expected,
                                           dml_object_id *out, dml_error *error);

/* Apply an explicitly inspected (remote, tracking_name) to head_name in one
 * write transaction. Both ref expectations must match their stored IDs;
 * expected_tracking is required and NULL expected_head requires no head row.
 * The tracking closure must be intact, and an existing head must be equal to
 * the tracking tip or reachable through its commit parents. Only the named
 * head can change; same-tip success and failures leave refs and objects alone.
 * The repository must have no active transactions. No bundle or transport. */
dml_status dml_repo_apply_tracking(dml_repo *repo, dml_bytes remote, dml_bytes tracking_name,
                                   const dml_object_id *expected_tracking, dml_bytes head_name,
                                   const dml_object_id *expected_head, dml_error *error);

/* Export one canonical DMLL frame (24-byte header plus packed record) from a
 * caller-owned READ transaction to an exclusive fresh trusted local path.
 * Supports datum through commit. Checks this record's encoding/type/key ID and
 * 16-MiB packed-record bound before copying; does NOT validate its references
 * or certify a closure. Does not end the transaction, write repository state,
 * or imply durable transfer completion. Failure removes only its own output.
 * Caller owns subsequent fsync, strong-hash verification and immutable staging. */
dml_status dml_txn_export_record_file(dml_txn *txn, dml_record_type type,
                                       const dml_object_id *id, const char *path,
                                       dml_error *error);

/* Additive disk-backed DMLL v1 transfer. Paths are trusted local C strings.
 * Export path and scratch path must not exist. Scratch is an ephemeral private
 * LMDB index (8 GiB map on 64-bit POSIX; 256 MiB on Windows or 32-bit),
 * removed on return. Windows can reserve the map capacity on disk.
 * Export captures one source read snapshot and creates the file exclusively;
 * errors remove only a file created by this call. Import snapshots validated
 * bytes into a private temporary spool before opening its receiving transaction.
 * Transfer heap data and dirty payload pages are record-bounded; a private
 * pinned-engine spill adapter writes uncommitted pages after each insertion.
 * Native spill-ID metadata/page cache are separate, not constant-RSS promises.
 * Limits: 16,777,216 frames, 16 MiB packed record, 1 TiB total encoded bytes.
 * Same handle/name/expectation/output and atomicity rules as DMLB operations.
 * Export returns the selected root; import returns it only on success. */
dml_status dml_repo_export_commit_file(dml_repo *repo, const dml_object_id *root,
                                        const char *path, const char *scratch_path,
                                        dml_object_id *out, dml_error *error);
dml_status dml_repo_export_ref_file(dml_repo *repo, dml_bytes name, const char *path,
                                     const char *scratch_path, dml_object_id *out, dml_error *error);
dml_status dml_repo_import_file_expected(dml_repo *repo, const char *path, const char *scratch_path,
                                         dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *error);
dml_status dml_repo_import_file_expected_receipt(dml_repo *repo, const char *path, const char *scratch_path,
                                                 dml_bytes name, const dml_object_id *expected,
                                                 dml_bytes operation_id, dml_object_id *out, dml_error *error);
dml_status dml_repo_import_file_tracking(dml_repo *repo, const char *path, const char *scratch_path,
                                         dml_bytes remote, dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *error);
/* Read-only historical lookup, isolated from the legacy DMLB receipt profile.
 * stream_sha256 is the exact whole DMLL stream digest, 32 raw bytes. */
dml_status dml_repo_lookup_file_push_receipt(dml_repo *repo, dml_bytes operation_id, dml_bytes name,
                                            const dml_object_id *expected, const dml_object_id *root,
                                            dml_bytes stream_sha256, dml_object_id *out, dml_error *error);

/* M2 incremental application receipt profile 3. The complete DMLL stream,
 * validation, publication and resource rules are identical to file transfer;
 * receipts never match profiles 1 or 2, even with otherwise identical intent. */
dml_status dml_repo_import_incremental_file_expected_receipt(dml_repo *repo,
                                                             const char *path,
                                                             const char *scratch_path,
                                                             dml_bytes name,
                                                             const dml_object_id *expected,
                                                             dml_bytes operation_id,
                                                             dml_object_id *out,
                                                             dml_error *error);
dml_status dml_repo_lookup_incremental_file_push_receipt(dml_repo *repo,
                                                        dml_bytes operation_id,
                                                        dml_bytes name,
                                                        const dml_object_id *expected,
                                                        const dml_object_id *root,
                                                        dml_bytes stream_sha256,
                                                        dml_object_id *out,
                                                        dml_error *error);

#endif

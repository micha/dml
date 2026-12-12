#ifndef DML_REPO_INTERNAL_H
#define DML_REPO_INTERNAL_H

#include "dml/repo.h"
#include "sha256.h"

dml_status dml_repo_transfer_ready(dml_repo *repo, dml_error *error);
/* Opaque named-definition operand validation shared with guarded file receive. */
dml_status dml_validate_remote_target(dml_bytes target, dml_error *error);
/* Spill unpublished dirty payload pages through the pinned LMDB adapter.
 * Only the new file receiver calls this; it does not commit a transaction. */
dml_status dml_txn_spill_transfer(dml_txn *txn, dml_error *error);

/* NULL remote selects a head; otherwise the pair selects a tracking ref.
 * Read only the row: NOT_FOUND means the row is absent. */
dml_status dml_txn_read_ref_id(dml_txn *txn, const dml_bytes *remote, dml_bytes name,
                               dml_object_id *out, dml_error *error);
/* Explicit typed selection; existing helper above remains head-only. */
dml_status dml_txn_read_typed_ref_id(dml_txn *txn, const dml_bytes *remote, bool tag,
                                     dml_bytes name, dml_object_id *out, dml_error *error);
bool dml_txn_is_read(const dml_txn *txn);
dml_status dml_txn_validate_ref_target(dml_txn *txn, const dml_object_id *id, dml_error *error);
dml_status dml_txn_write_ref(dml_txn *txn, const dml_bytes *remote, dml_bytes name,
                              const dml_object_id *target, bool create, dml_error *error);

/* Compare with a validated transfer frame without creating or replacing a row.
 * Missing or differing bytes are repository integrity failures. */
dml_status dml_txn_require_stored_object(dml_txn *txn, dml_record_type type,
                                         const dml_object_id *id, dml_bytes record,
                                         dml_error *error);

typedef struct {
  dml_bytes head;
  bool tag; /* DMLP v5 kind flag; tags are absent-only. */
  bool force;
  uint64_t created_at;
  const dml_object_id *expected;
  const dml_object_id *root;
  uint8_t bundle_hash[DML_SHA256_SIZE];
} dml_push_intent;

/* The caller has validated the names. Matching is read-only in either mode,
 * never resolves refs or objects, and reports a missing row as no match.
 * Receipted import matches and creates in the same write transaction. */
dml_status dml_txn_match_push_receipt(dml_txn *txn, dml_bytes id, const dml_push_intent *intent,
                                      bool *matches, dml_error *error);
dml_status dml_txn_create_push_receipt(dml_txn *txn, dml_bytes id, const dml_push_intent *intent,
                                       dml_error *error);

/* Fixed DMLP v6 receipt; names/descriptors are validated and hashed by receiver. */
typedef struct {
  uint64_t created_at;
  uint16_t count;
  uint8_t descriptors_hash[DML_SHA256_SIZE], stream_hash[DML_SHA256_SIZE];
} dml_batch_push_intent;
dml_status dml_txn_match_batch_push_receipt(dml_txn *txn, dml_bytes id,
    const dml_batch_push_intent *intent, bool *matches, dml_error *error);
dml_status dml_txn_create_batch_push_receipt(dml_txn *txn, dml_bytes id,
    const dml_batch_push_intent *intent, dml_error *error);

/* Private scan classification only: refs contain raw IDs, never immutable
 * records. Supported metadata/object classifications use dml_record_type values. */
enum { DML_REC_REF = 7 };

/* Visit the current transaction view in the required mode. Valid push receipts
 * and remote definitions are metadata and are not visited. Type is zero for an
 * unrecognized key or malformed metadata; otherwise suffix follows the object/ref prefix. Bytes
 * are borrowed until the next update or transaction end, including after the
 * cursor closes. valid_ref_name applies only to ref rows and accounts for the
 * namespace. The visitor must not update the transaction. */
typedef dml_status (*dml_entry_visitor)(void *context, uint16_t type,
                                        dml_bytes suffix, dml_bytes record, bool valid_ref_name,
                                        dml_error *error);
dml_status dml_txn_scan_entries(dml_txn *txn, dml_txn_mode mode, dml_entry_visitor visitor,
                                 void *context, dml_error *error);

/* Internal mark/sweep: caller supplies a writable transaction with supported
 * database flags and poisons it on failure. Only the sweep calls the delete
 * helper, using typed IDs owned by the index, not borrowed storage bytes. */
dml_status dml_txn_sweep_unreachable(dml_txn *txn, size_t *removed, dml_error *error);
dml_status dml_txn_delete_scanned_object(dml_txn *txn, dml_record_type type,
                                          const dml_object_id *id, dml_error *error);

/* The validated packed bytes are borrowed until the next update or the
 * transaction ends. Object size is checked before hashing or decoding. */
dml_status dml_txn_borrow_object(dml_txn *txn, dml_record_type type, const dml_object_id *id,
                                 size_t max_size, dml_bytes *out, dml_error *error);

/* Internal no-overwrite write. Caller must supply a writable transaction and
 * have validated the record, type, ID, and references. */
dml_status dml_txn_store_validated_object(dml_txn *txn, dml_record_type type,
                                          const dml_object_id *id, dml_bytes record,
                                          dml_error *error);

#endif

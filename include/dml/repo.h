#ifndef DML_REPO_H
#define DML_REPO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dml/error.h"
#include "dml/object.h"

typedef struct dml_repo dml_repo;
typedef struct dml_txn dml_txn;

typedef struct {
  bool create;
  size_t map_size;
} dml_repo_options;

typedef enum {
  DML_TXN_READ = 1,
  DML_TXN_WRITE = 2
} dml_txn_mode;

/* Typed raw guards compare IDs, not generations (ABA is not detected). */
typedef enum {
  DML_REF_HEAD = 0,
  DML_REF_TAG = 1,
  DML_REF_INDEX = 2
} dml_ref_kind;
typedef struct {
  bool present;
  dml_object_id id; /* Ignored when present is false. */
} dml_ref_expected;

typedef enum {
  DML_TRACKING_KEEP = 0,
  DML_TRACKING_PUT = 1,
  DML_TRACKING_DELETE = 2
} dml_tracking_action;
typedef struct {
  dml_ref_kind kind; /* HEAD or TAG, never INDEX. */
  dml_bytes name;
  dml_ref_expected expected;
  dml_tracking_action action;
  dml_object_id target; /* Used only by PUT. */
} dml_tracking_update;
typedef struct {
  bool present;
  dml_bytes backend, target; /* Ignored when present is false. */
} dml_remote_expected;
typedef enum {
  DML_REMOTE_KEEP = 0,
  DML_REMOTE_REPLACE = 1,
  DML_REMOTE_DELETE = 2
} dml_remote_action;
#define DML_TRACKING_UPDATE_MAX 256u

#define DML_REF_BATCH_MAX 256u
typedef enum { DML_REF_PUT = 0, DML_REF_FORCE_PUT = 1, DML_REF_DELETE = 2 } dml_ref_update_op;
typedef struct {
  dml_ref_kind kind;
  dml_bytes name;
  dml_ref_update_op op;
  const dml_object_id *expected; /* NULL requires absence. */
  const dml_object_id *target;   /* Required for put; NULL for delete. */
} dml_ref_update;

/* Canonical descriptor digest, sorted by kind then name. Allows 0..256 rows
 * and present tag PUT expectations for tracking; publication encoding below
 * requires 1..256 rows and absent-only tag PUT. Output must not overlap any
 * descriptor array/name/ID input and is unchanged on error. */
dml_status dml_ref_updates_digest(const dml_ref_update *updates, size_t count,
                                   uint8_t digest[32], dml_error *error);

/* Sole DMLP v1 publication envelope. Output must be empty, remains empty on
 * failure, and is released with dml_buffer_free. Output slot must not overlap
 * descriptor array/name/ID or digest input. No repository access. */
dml_status dml_push_receipt_encode(const dml_ref_update *updates, size_t count,
    dml_bytes stream_sha256, uint64_t created_at, dml_buffer *out, dml_error *error);
typedef struct dml_push_receipt_view dml_push_receipt_view;
typedef struct {
  uint64_t created_at;
  size_t update_count;
  uint8_t updates_sha256[32], stream_sha256[32];
  size_t root_count;
  dml_object_id roots[DML_REF_BATCH_MAX]; /* Sorted unique non-delete targets. */
} dml_push_receipt_info;
typedef struct {
  dml_ref_kind kind;
  dml_ref_update_op op;
  dml_bytes name;
  bool expected_present, target_present;
  dml_object_id expected, target;
} dml_push_receipt_update;
/* Validates complete bytes, descriptor ordering/flags and digest. The empty
 * output handle borrows immutable input until close; caller bytes are not
 * copied. Invalid caller bytes return INVALID_ARGUMENT, not INTEGRITY_ERROR.
 * No repository/transaction is retained. */
dml_status dml_push_receipt_view_open(dml_bytes bytes, dml_push_receipt_view **out,
                                      dml_error *error);
void dml_push_receipt_view_close(dml_push_receipt_view **view);
/* Info is copied and survives view close. Descriptor names borrow the input;
 * IDs are copied. Start position at zero; next advances it only on a row.
 * At the end found=false and the row is unchanged. Errors change no outputs. */
dml_status dml_push_receipt_view_info(const dml_push_receipt_view *view,
    dml_push_receipt_info *out, dml_error *error);
dml_status dml_push_receipt_view_next(const dml_push_receipt_view *view,
    size_t *position, dml_push_receipt_update *out, bool *found, dml_error *error);

typedef struct {
  size_t refs;
  size_t broken_refs;                /* Malformed refs or invalid/missing commit targets. */
  size_t invalid_entries;            /* Unknown/malformed keys (excluding refs), or bad/missing schema. */
  size_t invalid_objects;            /* Canonical object keys with invalid values. */
  size_t reachable_objects;          /* Locally valid records reached from refs. */
  size_t broken_reachable_edges;      /* Direct invalid/missing targets or DFS cycle back edges. */
  size_t broken_unreachable_edges;    /* Same, from locally valid detached records. */
  size_t intact_unreachable_objects; /* Detached records with intact transitive closure. */
  size_t broken_unreachable_objects; /* Locally valid detached records with broken closure. */
} dml_repo_integrity;

/* All fields are owned numeric observations. Page/tree/entry/family fields and
 * snapshot_txn_id describe the caller's transaction (including staged writes).
 * map_size, last_page_number, last_txn_id and reader fields describe the live
 * environment, observed separately; they are NOT transaction-snapshot fields.
 * num_readers is LMDB's reader-slot high-water, NOT an active-reader count.
 * Family counts classify canonical KEY SHAPES ONLY, not values or graph health. */
typedef struct {
  size_t map_size, page_size, depth, branch_pages, leaf_pages, overflow_pages;
  size_t entries, snapshot_txn_id, last_page_number, last_txn_id;
  size_t max_readers, num_readers;
  size_t schema, datums, nodes, dags, trees, commits;
  size_t heads, tracking, named_remotes, push_receipts, unknown_malformed;
  size_t tags, index;
} dml_repo_stats;

typedef void (*dml_unreachable_visitor)(void *context, dml_record_type type,
                                       const dml_object_id *id);
typedef dml_status (*dml_remote_visitor)(void *context, dml_bytes name,
                                        dml_bytes backend, dml_bytes target, dml_error *error);
typedef dml_status (*dml_push_receipt_visitor)(void *context, dml_bytes operation_id,
                                              dml_bytes receipt, dml_error *error);
typedef dml_status (*dml_ref_visitor)(void *context, dml_bytes name,
                                     const dml_object_id *target, dml_error *error);
typedef dml_status (*dml_tracking_ref_visitor)(void *context, dml_bytes remote,
                                              dml_bytes name, const dml_object_id *target,
                                              dml_error *error);

/* Calls using one repository and its transactions require external
 * synchronization. A transaction must be used and ended by its creating
 * thread. Separate processes may open the same repository. */

#define DML_REPO_DEFAULT_MAP_SIZE (64u * 1024u * 1024u)
#define DML_REMOTE_TARGET_MAX_SIZE 4096u

/* Repository and transaction output slots must initially be null. */
dml_status dml_repo_open(const char *path, const dml_repo_options *options,
                         dml_repo **out, dml_error *error);
/* Open existing storage with MDB_RDONLY and its persisted map capacity. Never
 * creates a repository, schema or writable transaction, nor extends data.mdb.
 * LMDB's reader lock table may still be created/updated. */
dml_status dml_repo_open_readonly(const char *path, dml_repo **out, dml_error *error);
dml_status dml_repo_schema(dml_repo *repo, uint32_t *out, dml_error *error);
/* Explicit copy-compact, never GC or in-place replacement. Requires no active
 * transaction on this handle. Destination must be a new or empty directory;
 * source aliases, occupied paths, incremental-sync sidecar paths and
 * .dml-pack-cache components (including resolved aliases) are rejected.
 * Copies only one LMDB snapshot, including intact unreachable objects and
 * metadata; pack caches and other external sidecars are never copied or removed.
 * Unsupported DB flags, schema or integrity damage reject publication. Source
 * data is unchanged; errors never publish destination/data.mdb. Only owned
 * private artifacts are cleaned (cleanup failures can leave private artifacts).
 * Paths must be trusted/quiescent: hostile replacement and crash recovery are
 * outside this API. Close all handles before any caller-managed replacement. */
dml_status dml_repo_compact(dml_repo *repo, const char *destination, dml_error *error);
dml_status dml_txn_begin(dml_repo *repo, dml_txn_mode mode, dml_txn **out,
                         dml_error *error);
/* Read-only accounting in a read or write transaction. No graph validation or
 * writes, and no poisoning on failure; out is unchanged on error. Unsupported
 * database flags are rejected. See dml_repo_stats for observation scopes. */
dml_status dml_txn_stats(dml_txn *txn, dml_repo_stats *out, dml_error *error);
/* Scan a read transaction's snapshot; does not end the transaction or write.
 * DML_OK means the scan completed, not that the findings are clean. On error,
 * out is unchanged and no visitor calls are made. On success the optional
 * visitor receives each intact unreachable typed ID once; IDs are borrowed for
 * the call and the visitor must not use the repository or its transactions.
 * The report describes this snapshot only and is not a deletion plan. */
dml_status dml_txn_check_integrity(dml_txn *txn, dml_repo_integrity *out,
                                   dml_unreachable_visitor visitor, void *context,
                                   dml_error *error);
/* Explicitly delete objects unreachable from all refs in this write transaction.
 * Integrity damage blocks collection. The count output is required; on success
 * *removed is set (possibly to zero). Deletions are durable only on commit.
 * On failure the output is unchanged and a writable transaction is poisoned. */
dml_status dml_txn_collect_garbage(dml_txn *txn, size_t *removed, dml_error *error);
dml_status dml_txn_put_datum(dml_txn *txn, const uint8_t *data, size_t len,
                             dml_object_id *out, dml_error *error);
dml_status dml_txn_get_datum(dml_txn *txn, const dml_object_id *id,
                             dml_buffer *out, dml_error *error);
/* Expected type must be NODE, DAG, TREE or COMMIT; packed type must match. */
dml_status dml_txn_put_object(dml_txn *txn, dml_record_type type,
                               const uint8_t *data, size_t len, dml_object_id *out,
                               dml_error *error);
dml_status dml_txn_get_object(dml_txn *txn, dml_record_type type,
                               const dml_object_id *id, dml_buffer *out, dml_error *error);
/* Exact DAG scope only. Failed lookup is a read failure and does not poison writes. */
dml_status dml_txn_lookup_node(dml_txn *txn, const dml_object_id *dag,
                               dml_bytes name, dml_object_id *out, dml_error *error);
/* Raw selected-row reads never dereference the stored target. A null remote
 * selects local HEAD/TAG/INDEX; a remote selects typed tracking HEAD/TAG only.
 * Names, database flags and stored row widths are checked; tracking reads also
 * validate the complete selected remote namespace, including the other kind.
 * Both outputs are required and are cleared on entry: absence succeeds with
 * false and a zero ID; errors leave both empty. IDs are copied. Read failures
 * never poison a writer. */
dml_status dml_txn_ref_read_raw(dml_txn *txn, dml_ref_kind kind,
    const dml_bytes *remote, dml_bytes name, bool *present, dml_object_id *id,
    dml_error *error);
/* Read-only raw guard check, with the same selection and validation rules.
 * Missing/present mismatch or a stale ID returns INVALID_STATE. Neither this
 * operation nor raw reads validate objects or poison writers on failure. */
dml_status dml_txn_ref_check_expected(dml_txn *txn, dml_ref_kind kind,
    const dml_bytes *remote, dml_bytes name, const dml_ref_expected *expected,
    dml_error *error);
/* Guarded local HEAD/INDEX set or delete in the caller's writer. NULL target
 * deletes (including an absent/absent no-op); a nonnull target creates/updates.
 * Order: all operands, stored guard shape, original expectation, proposed commit
 * and direct references, then write. Same-tip PUT still validates the target.
 * All failures poison a writable transaction. No retry, commit or guard refresh. */
dml_status dml_txn_ref_update_expected(dml_txn *txn, dml_ref_kind kind,
    dml_bytes name, const dml_object_id *target, const dml_ref_expected *expected,
    dml_error *error);
/* Atomic named-definition plus selected ALL-tracking guard/update service in
 * the caller's writer. Inputs borrow only this call. Rows have unique typed
 * names; count is 0..DML_TRACKING_UPDATE_MAX, with NULL rows allowed only at zero.
 * KEEP definition requires NULL replacement and permits a selected subset of
 * tracking rows (including zero). REPLACE requires a present replacement;
 * DELETE requires NULL replacement. Definition changes/removal require DELETE
 * rows and complete namespace coverage: any unlisted tracking row conflicts.
 * Absent DELETE rows are no-ops if their absent guards match. KEEP rows validate
 * their guard only; PUT validates the proposed local commit/direct references.
 * All local operand shapes, all stored guard shapes, all original expectations,
 * all PUT targets, then writes are checked in that order. Malformed stored rows
 * return INTEGRITY_ERROR; stale guards return INVALID_STATE. Every failure
 * poisons a writable transaction, so failed/aborted commit rolls back all rows
 * and definition operations. No nested writer, IO, commit, retry or guard refresh. */
dml_status dml_txn_remote_apply_expected(dml_txn *txn, dml_bytes name,
    const dml_remote_expected *expected, dml_remote_action action,
    const dml_remote_expected *replacement, const dml_tracking_update *rows,
    size_t count, dml_error *error);

/* Head names use dml_name_validate(). Create never overwrites; update requires
 * an existing ref. Targets must resolve to commits in this transaction. */
dml_status dml_txn_ref_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error);
dml_status dml_txn_ref_update(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error);
dml_status dml_txn_ref_get(dml_txn *txn, dml_bytes name, dml_object_id *out,
                            dml_error *error);
/* List refs in lexicographic storage-key order in a read or write transaction.
 * The visitor is required; slices and IDs are borrowed for each callback only.
 * It must not mutate the transaction. Non-OK visitor status stops and propagates.
 * Names and target widths are checked, not target objects (dangling refs appear).
 * Read failures do not poison writes. A null remote filter lists all remotes. */
dml_status dml_txn_ref_list(dml_txn *txn, dml_ref_visitor visitor, void *context,
                             dml_error *error);
dml_status dml_txn_tracking_ref_list(dml_txn *txn, const dml_bytes *remote_filter,
                                      dml_tracking_ref_visitor visitor, void *context,
                                      dml_error *error);
/* Head-only tracking uses refs/remotes/<remote>/heads/<name>. Tag tracking
 * uses refs/remotes/<remote>/tags/<name>. Both names use dml_name_validate().
 * Get validates target commit/direct refs; list validates names/raw widths, not
 * objects. Every selected remote namespace must contain only typed, well-shaped
 * head/tag rows, even when a sibling kind is excluded from results. */
dml_status dml_txn_tracking_ref_get(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                    dml_object_id *out, dml_error *error);
/* Delete only if the stored target ID matches expected. Does not validate or
 * delete objects. Failure poisons a writable transaction, like create/update. */
dml_status dml_txn_ref_delete_expected(dml_txn *txn, dml_bytes name, const dml_object_id *expected,
                                       dml_error *error);
dml_status dml_txn_tracking_ref_delete_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                                const dml_object_id *expected, dml_error *error);
/* Atomic local-only CAS to an already-local valid commit. NULL expected requires
 * absence; otherwise the raw ID must match. Either presence conflict returns
 * INVALID_STATE. Target validation precedes CAS; dangling old IDs can be repaired.
 * Same-tip success does not write. No ancestry, retry, receipt or remote IO.
 * Every advance/delete failure poisons a writable transaction. Guards compare
 * IDs, not generations (ABA is not detected). */
dml_status dml_txn_tracking_ref_advance_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
    const dml_object_id *target, const dml_object_id *expected, dml_error *error);
dml_status dml_txn_tracking_tag_advance_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
    const dml_object_id *target, const dml_object_id *expected, dml_error *error);
dml_status dml_txn_tracking_tag_get(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                    dml_object_id *out, dml_error *error);
dml_status dml_txn_tracking_tag_list(dml_txn *txn, const dml_bytes *remote_filter,
                                      dml_tracking_ref_visitor visitor, void *context,
                                      dml_error *error);
dml_status dml_txn_tracking_tag_delete_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                                const dml_object_id *expected, dml_error *error);
/* Local tags use refs/tags/<name>, independently of heads/tracking. Names,
 * target validation, list callbacks and transaction failure/output rules match
 * the corresponding head operations. Create never overwrites; there is no tag
 * update. Expected-delete compares raw IDs without requiring intact objects.
 * Tags retain the complete commit/parent/object closure for integrity and GC;
 * commit-ID transfer selects objects, not tag names or automatic publication. */
dml_status dml_txn_tag_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error);
dml_status dml_txn_tag_get(dml_txn *txn, dml_bytes name, dml_object_id *out,
                            dml_error *error);
dml_status dml_txn_tag_list(dml_txn *txn, dml_ref_visitor visitor, void *context,
                             dml_error *error);
dml_status dml_txn_tag_delete_expected(dml_txn *txn, dml_bytes name,
                                        const dml_object_id *expected, dml_error *error);
/* Local staging refs use refs/index/<name>, independently of heads/tags/tracking.
 * Names, commit targets, list callbacks and write-poisoning/output rules match
 * head operations. Create never overwrites; update requires an existing row.
 * Expected-delete compares raw IDs, permitting release of a dangling ref.
 * Index refs retain complete commit/parent/object closures for integrity and GC,
 * but are excluded from remote inventories and named-remote tracking guards. */
dml_status dml_txn_index_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                                 dml_error *error);
dml_status dml_txn_index_update(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                                 dml_error *error);
dml_status dml_txn_index_get(dml_txn *txn, dml_bytes name, dml_object_id *out,
                              dml_error *error);
dml_status dml_txn_index_list(dml_txn *txn, dml_ref_visitor visitor, void *context,
                               dml_error *error);
dml_status dml_txn_index_delete_expected(dml_txn *txn, dml_bytes name,
                                          const dml_object_id *expected, dml_error *error);
/* Repository-local metadata, never object references or transfer payloads.
 * Names and backends use dml_name_validate(); targets are nonempty, NUL-free
 * UTF-8 of at most DML_REMOTE_TARGET_MAX_SIZE bytes, preserved without normalization.
 * Create never overwrites. Create/delete reject ANY row in the exact tracking
 * namespace refs/remotes/<name>/, even a malformed or dangling row. All write
 * failures poison a writable transaction. Retarget by deleting then creating
 * in one transaction, after explicitly pruning tracking refs. */
dml_status dml_txn_remote_create(dml_txn *txn, dml_bytes name, dml_bytes backend,
                                  dml_bytes target, dml_error *error);
dml_status dml_txn_remote_delete_expected(dml_txn *txn, dml_bytes name,
                                           dml_bytes expected_backend, dml_bytes expected_target,
                                           dml_error *error);
/* Read or write transactions. Both distinct output buffers are required and
 * must initially be empty; on failure neither is changed. Returned bytes are
 * owned by the caller. Missing rows return NOT_FOUND, corrupt rows INTEGRITY_ERROR.
 * Read failures never poison writes. */
dml_status dml_txn_remote_get(dml_txn *txn, dml_bytes name, dml_buffer *backend,
                               dml_buffer *target, dml_error *error);
/* Visit in lexicographic storage-key order, including uncommitted writes.
 * Visitor is required; slices are borrowed only for the call, and it must not
 * mutate the transaction. Non-OK status stops and propagates. A malformed row
 * rejects the scan; earlier callbacks may already have run. Read failures never
 * poison writes. */
dml_status dml_txn_remote_list(dml_txn *txn, dml_remote_visitor visitor, void *context,
                                dml_error *error);
/* Historical DMLP v1 publication metadata: no current ref/object access
 * or retention.
 * Get copies the exact validated stored bytes into a required initially empty
 * output buffer; failure leaves it unchanged. List visits operation IDs in
 * lexicographic key order, including earlier uncommitted changes. Borrowed slices
 * last only for the callback, which must not mutate the transaction. Visitor
 * errors propagate unchanged; earlier callbacks may have run. Missing get rows
 * return NOT_FOUND; malformed selected metadata returns INTEGRITY_ERROR.
 * Both accept read/write transactions; read failures never poison writes.
 * Only complete validated DMLP v1 envelopes are accepted; obsolete versions
 * are integrity damage in storage and invalid caller prune guards.
 * All receipt administration operations reject unsupported database flags. */
dml_status dml_txn_push_receipt_get(dml_txn *txn, dml_bytes operation_id,
                                     dml_buffer *receipt, dml_error *error);
dml_status dml_txn_push_receipt_list(dml_txn *txn, dml_push_receipt_visitor visitor,
                                      void *context, dml_error *error);
/* Delete only the exact validated bytes previously inspected, in this write
 * transaction. Invalid expected bytes return INVALID_ARGUMENT; absence NOT_FOUND,
 * malformed stored metadata INTEGRITY_ERROR, mismatch INVALID_STATE. Every write
 * failure poisons the transaction. No tombstone, cancellation or object
 * deletion: commit permanently relinquishes this historical acknowledgement.
 * Quiesce/recover ambiguous pushes before pruning; NEVER reuse operation IDs.
 * Equal byte values are equal guards, not ref/receipt generation checks. */
dml_status dml_txn_push_receipt_delete_expected(dml_txn *txn, dml_bytes operation_id,
                                                 dml_bytes expected, dml_error *error);
/* Remove every validated receipt with created_at <= cutoff_epoch_s in this
 * caller-owned writer. Default policy never expires receipts. Malformed keys,
 * values or unsupported flags reject with INTEGRITY_ERROR. On any failure the
 * writer is poisoned and removed stays unchanged; commit/abort owns durability. */
dml_status dml_txn_push_receipt_prune_older_than(dml_txn *txn, uint64_t cutoff_epoch_s,
                                                size_t *removed, dml_error *error);
/* Commit consumes the handle on success or failure; abort is null-safe. */
dml_status dml_txn_commit(dml_txn **txn, dml_error *error);
void dml_txn_abort(dml_txn **txn);
dml_status dml_repo_close(dml_repo **repo, dml_error *error);

#endif

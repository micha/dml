#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#include "../examples/transfer_stream.h"

/* Faults are linked into test copies, never the installed library. Private
 * scratch writes must succeed so late receiver faults reach publication. */
static size_t fail_at, allocation_count;
static bool fail_put, fail_commit, fail_receipt_put, fail_receipt_delete, fail_tag_put;
static size_t object_puts, head_puts, receipt_puts, tag_puts;
static const char *fault_repo;
static const dml_bytes stage_ref = {(const uint8_t *)"incoming", 8};
static const dml_bytes remote = {(const uint8_t *)"origin", 6};
static const dml_bytes review_ref = {(const uint8_t *)"review", 6};
static bool fail_allocation(void) { return fail_at != 0 && ++allocation_count == fail_at; }
void *dml_fault_malloc(size_t n) { return fail_allocation() ? NULL : malloc(n); }
void *dml_fault_calloc(size_t n, size_t width) { return fail_allocation() ? NULL : calloc(n, width); }
void *dml_fault_realloc(void *old, size_t n) { return fail_allocation() ? NULL : realloc(old, n); }
static bool receiving(MDB_txn *txn) {
  const char *path = NULL;
  return fault_repo != NULL && mdb_env_get_path(mdb_txn_env(txn), &path) == MDB_SUCCESS && strcmp(path, fault_repo) == 0;
}
static bool prefix(const MDB_val *key, const char *text) {
  size_t n = strlen(text); return key->mv_size >= n && memcmp(key->mv_data, text, n) == 0;
}
int dml_fault_put(MDB_txn *txn, MDB_dbi db, MDB_val *key, MDB_val *value, unsigned flags) {
  if (receiving(txn)) {
    bool receipt = prefix(key, "meta/push-receipts/");
    bool tag = prefix(key, "refs/tags/") || prefix(key, "refs/remotes/origin/tags/");
    object_puts += prefix(key, "objects/"); head_puts += prefix(key, "refs/heads/"); receipt_puts += receipt; tag_puts += tag;
    if (fail_put || (receipt && fail_receipt_put) || (tag && fail_tag_put)) return MDB_MAP_FULL;
  }
  return mdb_put(txn, db, key, value, flags);
}
int dml_fault_del(MDB_txn *txn, MDB_dbi db, MDB_val *key, MDB_val *value) {
  if (fail_receipt_delete && receiving(txn) && prefix(key, "meta/push-receipts/")) return MDB_MAP_FULL;
  return mdb_del(txn, db, key, value);
}
int dml_fault_cursor_del(MDB_cursor *cursor, unsigned flags) {
  if (fail_receipt_delete && receiving(mdb_cursor_txn(cursor))) return MDB_MAP_FULL;
  return mdb_cursor_del(cursor, flags);
}
int dml_fault_commit(MDB_txn *txn) {
  if (fail_commit && receiving(txn)) { mdb_txn_abort(txn); return MDB_MAP_FULL; }
  return mdb_txn_commit(txn);
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static dml_object_id put(dml_txn *txn, dml_object_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(txn, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id populate(dml_repo *repo, dml_object_id *tree) {
  dml_txn *txn = NULL; OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  *tree = put(txn, (dml_object_input){.type = DML_REC_TREE});
  dml_object_input input = {.type = DML_REC_COMMIT, .value.commit.tree = *tree};
  dml_object_id chain[48], parents[33];
  for (size_t i = 0; i < 48; ++i) {
    chain[i] = put(txn, input); input.value.commit.parents = (dml_id_array){&chain[i], 1};
  }
  for (size_t i = 0; i < 33; ++i) parents[i] = chain[47-i];
  input.value.commit.parents = (dml_id_array){parents, 33};
  dml_object_id root = put(txn, input); OK(dml_txn_commit(&txn, NULL));
  /* Wide-parent canonical validation still has a real allocation failure. */
  dml_buffer packed = {0}; OK(dml_object_encode(&input, &packed, NULL));
  allocation_count = 0; fail_at = 1;
  dml_status s = dml_record_validate(packed.data, packed.len, NULL); fail_at = 0;
  CHECK(s == DML_OUT_OF_MEMORY); dml_buffer_free(&packed);
  parents[32] = parents[0]; CHECK(dml_object_encode(&input, &packed, NULL) == DML_INVALID_PAYLOAD);
  CHECK(packed.data == NULL && packed.len == 0); return root;
}
static void object_present(dml_repo *repo, dml_record_type type, const dml_object_id *id, dml_status expected) {
  dml_txn *txn = NULL; dml_buffer packed = {0}; OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_get_object(txn, type, id, &packed, NULL) == expected);
  dml_buffer_free(&packed); dml_txn_abort(&txn);
}
static void ref_present(dml_repo *repo, dml_bytes name, const dml_object_id *root, dml_status expected) {
  dml_txn *txn = NULL; dml_object_id actual; OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_ref_get(txn, name, &actual, NULL) == expected);
  if (expected == DML_OK) CHECK(memcmp(actual.bytes, root->bytes, 16) == 0);
  dml_txn_abort(&txn);
}
static void sentinel(const dml_object_id *id) {
  for (size_t i = 0; i < 16; ++i) CHECK(id->bytes[i] == 0xa5);
}
static void stage_faults(dml_repo *repo, const char *wire, const char *scratch,
                          const dml_object_id *root, const dml_object_id *tree) {
  dml_object_id out; memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_staged(repo, wire, scratch, (dml_bytes){0}, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_import_file_staged(repo, wire, scratch, stage_ref, NULL, NULL) == DML_INVALID_ARGUMENT);
  dml_txn *txn = NULL; OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_repo_import_file_staged(repo, wire, scratch, stage_ref, &out, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&txn); sentinel(&out);
  for (size_t attempt = 1; attempt < 256; ++attempt) {
    allocation_count = 0; fail_at = attempt;
    dml_status s = dml_repo_import_file_staged(repo, wire, scratch, stage_ref, &out, NULL);
    fail_at = 0;
    if (s == DML_OK) {
      CHECK(attempt > 1 && allocation_count == attempt - 1);
      CHECK(memcmp(out.bytes, root->bytes, 16) == 0); ref_present(repo, stage_ref, root, DML_OK); return;
    }
    CHECK(s == DML_OUT_OF_MEMORY); sentinel(&out);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND); ref_present(repo, stage_ref, root, DML_NOT_FOUND);
  }
  CHECK(false);
}
static void apply_faults(dml_repo *repo, const char *wire, const char *scratch, const dml_object_id *root) {
  dml_object_id out; OK(dml_repo_import_file_tracking(repo, wire, scratch, remote, stage_ref, NULL, &out, NULL));
  CHECK(dml_repo_apply_tracking(repo, remote, stage_ref, NULL, review_ref, NULL, NULL) == DML_INVALID_ARGUMENT);
  fail_put = true;
  dml_status s = dml_repo_apply_tracking(repo, remote, stage_ref, root, review_ref, NULL, NULL); fail_put = false;
  CHECK(s == DML_MAP_FULL); ref_present(repo, review_ref, root, DML_NOT_FOUND);
  fail_commit = true;
  s = dml_repo_apply_tracking(repo, remote, stage_ref, root, review_ref, NULL, NULL); fail_commit = false;
  CHECK(s == DML_MAP_FULL); ref_present(repo, review_ref, root, DML_NOT_FOUND);
  for (size_t attempt = 1; attempt < 256; ++attempt) {
    allocation_count = 0; fail_at = attempt;
    s = dml_repo_apply_tracking(repo, remote, stage_ref, root, review_ref, NULL, NULL); fail_at = 0;
    if (s == DML_OK) {
      CHECK(attempt > 1 && allocation_count == attempt - 1);
      fail_put = fail_commit = true;
      s = dml_repo_apply_tracking(repo, remote, stage_ref, root, review_ref, root, NULL);
      fail_put = fail_commit = false; CHECK(s == DML_OK); return;
    }
    CHECK(s == DML_OUT_OF_MEMORY); ref_present(repo, review_ref, root, DML_NOT_FOUND);
  }
  CHECK(false);
}
static void receipt_faults(dml_repo *repo, const char *wire, const char *scratch,
                            const dml_object_id *root, const dml_object_id *tree) {
  const dml_bytes operation = {(const uint8_t *)"operation-A", 11}, same = {(const uint8_t *)"operation-B", 11};
  const dml_bytes heads[] = {stage_ref, review_ref}; dml_object_id out;
  for (size_t i = 0; i < 2; ++i) {
    memset(&out, 0xa5, sizeof(out)); object_puts = head_puts = receipt_puts = 0;
    fail_receipt_put = i == 0; fail_commit = i == 1;
    dml_status s = dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, heads[i], NULL, operation, false, 0, 0, &out, NULL);
    fail_receipt_put = fail_commit = false;
    CHECK(s == DML_MAP_FULL && object_puts > 1 && head_puts == 1 && receipt_puts == 1); sentinel(&out);
    ref_present(repo, heads[i], root, DML_NOT_FOUND); object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
  }
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, remote, NULL, operation, false, 0, 0, &out, NULL));
  for (size_t i = 0; i < 2; ++i) {
    memset(&out, 0xa5, sizeof(out)); object_puts = head_puts = receipt_puts = 0;
    fail_commit = i == 0; fail_receipt_put = i == 1;
    dml_status s = dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, remote, root, same, false, 0, 0, &out, NULL);
    fail_receipt_put = fail_commit = false;
    CHECK(s == DML_MAP_FULL && object_puts == 0 && head_puts == 0 && receipt_puts == 1); sentinel(&out);
    ref_present(repo, remote, root, DML_OK);
  }
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, remote, root, same, false, 0, 0, &out, NULL));
  fail_put = fail_commit = true;
  dml_status s = dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, remote, NULL, operation, false, 0, 0, &out, NULL);
  fail_put = fail_commit = false; CHECK(s == DML_OK && memcmp(out.bytes, root->bytes, 16) == 0);
  dml_txn *txn = NULL; dml_buffer a = {0}, b = {0}, missing = {0};
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  allocation_count = 0; fail_at = 1;
  CHECK(dml_txn_push_receipt_get(txn, operation, &missing, NULL) == DML_OUT_OF_MEMORY);
  fail_at = 0; CHECK(missing.data == NULL && missing.len == 0);
  OK(dml_txn_push_receipt_get(txn, operation, &a, NULL));
  OK(dml_txn_push_receipt_get(txn, same, &b, NULL));
  OK(dml_txn_commit(&txn, NULL)); /* Read allocation failure did not poison. */
  /* TTL cursor deletion, new receipt insertion and commit faults all restore
   * expired neighbors and preserve output. Fault state is test-only. */
  const dml_bytes expiry = {(const uint8_t *)"expiry", 6};
  for (size_t i = 0; i < 3; ++i) {
    fail_receipt_delete = i == 0; fail_receipt_put = i == 1; fail_commit = i == 2;
    memset(&out, 0xa5, sizeof(out));
    CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, remote, root,
      expiry, true, 21, 10, &out, NULL) == DML_MAP_FULL);
    fail_receipt_delete = fail_receipt_put = fail_commit = false; sentinel(&out);
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
    OK(dml_txn_push_receipt_get(txn, operation, &missing, NULL)); dml_buffer_free(&missing);
    OK(dml_txn_push_receipt_get(txn, same, &missing, NULL)); dml_buffer_free(&missing);
    CHECK(dml_txn_push_receipt_get(txn, expiry, &missing, NULL) == DML_NOT_FOUND);
    dml_txn_abort(&txn); ref_present(repo, remote, root, DML_OK);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  size_t pruned = 99; fail_receipt_delete = true;
  CHECK(dml_txn_push_receipt_prune_older_than(txn, UINT64_MAX, &pruned, NULL) == DML_MAP_FULL);
  fail_receipt_delete = false;
  CHECK(pruned == 99 && dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  for (size_t i = 0; i < 2; ++i) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_push_receipt_delete_expected(txn, operation, (dml_bytes){a.data, a.len}, NULL));
    if (i == 0) {
      fail_receipt_delete = true;
      CHECK(dml_txn_push_receipt_delete_expected(txn, same, (dml_bytes){b.data, b.len}, NULL) == DML_MAP_FULL);
      fail_receipt_delete = false;
      CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    } else {
      fail_commit = true; CHECK(dml_txn_commit(&txn, NULL) == DML_MAP_FULL); fail_commit = false;
    }
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
    OK(dml_txn_push_receipt_get(txn, operation, &missing, NULL));
    CHECK(missing.len == a.len && memcmp(missing.data, a.data, a.len) == 0);
    dml_buffer_free(&missing); dml_txn_abort(&txn); ref_present(repo, remote, root, DML_OK);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_delete_expected(txn, operation, (dml_bytes){a.data, a.len}, NULL));
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_push_receipt_get(txn, operation, &missing, NULL) == DML_NOT_FOUND);
  OK(dml_txn_push_receipt_get(txn, same, &missing, NULL));
  CHECK(missing.len == b.len && memcmp(missing.data, b.data, b.len) == 0);
  dml_buffer_free(&missing); dml_txn_abort(&txn); dml_buffer_free(&a); dml_buffer_free(&b);
  ref_present(repo, remote, root, DML_OK); object_present(repo, DML_REC_TREE, tree, DML_OK);
}
static void tag_faults(dml_repo *repo, const char *wire, const char *scratch,
                        const dml_object_id *root, const dml_object_id *tree) {
  const dml_bytes operation = {(const uint8_t *)"tag-operation", 13};
  const dml_bytes other = {(const uint8_t *)"tag-new", 7};
  dml_object_id out; dml_txn *txn = NULL; dml_buffer receipt = {0};
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, operation, 0, 0, NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, (dml_bytes){0}, operation, 0, 0, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_import_file_tracking_tag(repo, wire, scratch, (dml_bytes){0}, stage_ref, NULL, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_lookup_incremental_file_tag_push_receipt(repo, operation, stage_ref, root, (dml_bytes){0}, &out, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, operation, 0, 0, &out, NULL) == DML_INVALID_STATE);
  CHECK(dml_repo_import_file_tracking_tag(repo, wire, scratch, remote, stage_ref, NULL, &out, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&txn); sentinel(&out);
  for (size_t i = 0; i < 3; ++i) {
    memset(&out, 0xa5, sizeof(out)); object_puts = head_puts = receipt_puts = tag_puts = 0;
    fail_tag_put = i == 0; fail_receipt_put = i == 1; fail_commit = i == 2;
    dml_status s = dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, operation, 0, 0, &out, NULL);
    fail_tag_put = fail_receipt_put = fail_commit = false;
    CHECK(s == DML_MAP_FULL && object_puts > 1 && tag_puts == 1 && head_puts == 0);
    CHECK(receipt_puts == (i == 0 ? 0 : 1)); sentinel(&out);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
    CHECK(dml_txn_tag_get(txn, stage_ref, &out, NULL) == DML_NOT_FOUND);
    CHECK(dml_txn_push_receipt_get(txn, operation, &receipt, NULL) == DML_NOT_FOUND);
    dml_txn_abort(&txn);
  }
  /* Allocation failure in each native transfer allocation also rolls back. */
  for (size_t attempt = 1; attempt < 256; ++attempt) {
    memset(&out, 0xa5, sizeof(out)); allocation_count = 0; fail_at = attempt;
    dml_status s = dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, operation, 0, 0, &out, NULL);
    fail_at = 0;
    if (s == DML_OK) { CHECK(attempt > 1 && allocation_count == attempt - 1); break; }
    CHECK(attempt != 255 && s == DML_OUT_OF_MEMORY); sentinel(&out);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
  }
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_tag_get(txn, stage_ref, &out, NULL)); CHECK(memcmp(out.bytes, root->bytes, 16) == 0);
  CHECK(dml_txn_ref_get(txn, stage_ref, &out, NULL) == DML_NOT_FOUND);
  OK(dml_txn_push_receipt_get(txn, operation, &receipt, NULL));
  CHECK(receipt.len == 86 && memcmp(receipt.data, "DMLP\5\2", 6) == 0);
  for (size_t i = 6; i < 30; ++i) CHECK(receipt.data[i] == 0);
  dml_txn_abort(&txn);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, other, 0, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, stage_ref, NULL, operation, false, 0, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  dml_bytes digest = {receipt.data + 46, 32};
  CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, operation, stage_ref, NULL, root, digest, false, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tag_delete_expected(txn, stage_ref, root, NULL));
  size_t removed; OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed > 1);
  OK(dml_txn_commit(&txn, NULL));
  fail_put = fail_commit = true;
  OK(dml_repo_lookup_incremental_file_tag_push_receipt(repo, operation, stage_ref, root, digest, &out, NULL));
  OK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, operation, 0, 0, &out, NULL));
  fail_put = fail_commit = false;
  object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
  /* Tracking-tag receive has the same late-publication rollback boundary. */
  for (size_t i = 0; i < 2; ++i) {
    memset(&out, 0xa5, sizeof(out)); fail_tag_put = i == 0; fail_commit = i == 1;
    dml_status s = dml_repo_import_file_tracking_tag(repo, wire, scratch, remote, stage_ref, NULL, &out, NULL);
    fail_tag_put = fail_commit = false; CHECK(s == DML_MAP_FULL); sentinel(&out);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
  }
  OK(dml_repo_import_file_tracking_tag(repo, wire, scratch, remote, stage_ref, NULL, &out, NULL));
  fail_put = fail_commit = true;
  OK(dml_repo_import_file_tracking_tag(repo, wire, scratch, remote, stage_ref, root, &out, NULL));
  fail_put = fail_commit = false;
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tracking_tag_delete_expected(txn, remote, stage_ref, root, NULL));
  OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed > 1);
  OK(dml_txn_push_receipt_delete_expected(txn, operation, (dml_bytes){receipt.data, receipt.len}, NULL));
  OK(dml_txn_commit(&txn, NULL)); dml_buffer_free(&receipt);
}

static void definition_faults(dml_repo *repo, const char *wire, const char *scratch,
                               const dml_object_id *root, const dml_object_id *tree) {
  const dml_bytes backend = {(const uint8_t *)"filesystem", 10};
  const dml_bytes target = {(const uint8_t *)"A", 1}, wrong = {(const uint8_t *)"B", 1};
  const dml_bytes invalid_utf8 = {(const uint8_t *)"\xff", 1};
  dml_status (*imports[])(dml_repo *, const char *, const char *, dml_bytes, dml_bytes,
    const dml_object_id *, dml_bytes, dml_bytes, dml_object_id *, dml_error *) = {
      dml_repo_import_file_tracking_remote_expected, dml_repo_import_file_tracking_tag_remote_expected };
  dml_txn *txn = NULL; dml_object_id out;
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_create(txn, remote, backend, target, NULL)); OK(dml_txn_commit(&txn, NULL));
  for (size_t kind = 0; kind < 2; ++kind) {
    memset(&out, 0xa5, sizeof(out));
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, wrong, &out, NULL) == DML_INVALID_STATE);
    sentinel(&out); object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    CHECK(imports[kind](repo, wire, scratch, review_ref, stage_ref, NULL, backend, target, &out, NULL) == DML_INVALID_STATE);
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, (dml_bytes){0}, &out, NULL) == DML_INVALID_ARGUMENT);
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, invalid_utf8, &out, NULL) == DML_INVALID_UTF8);
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, target, NULL, NULL) == DML_INVALID_ARGUMENT);
    sentinel(&out);
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, target, &out, NULL) == DML_INVALID_STATE);
    dml_txn_abort(&txn); sentinel(&out);
    for (size_t late = 0; late < 2; ++late) {
      object_puts = 0; fail_put = late == 0; fail_commit = late == 1;
      dml_status status = imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, target, &out, NULL);
      fail_put = fail_commit = false; CHECK(status == DML_MAP_FULL && object_puts > 0); sentinel(&out);
      object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND); object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
    }
    for (size_t attempt = 1; attempt < 256; ++attempt) {
      allocation_count = 0; fail_at = attempt;
      dml_status status = imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, target, &out, NULL);
      fail_at = 0;
      if (status == DML_OK) { CHECK(attempt > 1 && allocation_count == attempt - 1); break; }
      CHECK(attempt != 255 && status == DML_OUT_OF_MEMORY); sentinel(&out);
      object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    }
    CHECK(memcmp(out.bytes, root->bytes, 16) == 0);
    memset(&out, 0xa5, sizeof(out));
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, root, backend, wrong, &out, NULL) == DML_INVALID_STATE);
    sentinel(&out);
    CHECK(imports[kind](repo, wire, scratch, remote, stage_ref, NULL, backend, target, &out, NULL) == DML_INVALID_STATE);
    sentinel(&out); fail_put = fail_commit = true;
    OK(imports[kind](repo, wire, scratch, remote, stage_ref, root, backend, target, &out, NULL));
    fail_put = fail_commit = false;
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    if (kind == 0) OK(dml_txn_tracking_ref_delete_expected(txn, remote, stage_ref, root, NULL));
    else OK(dml_txn_tracking_tag_delete_expected(txn, remote, stage_ref, root, NULL));
    size_t removed = 0; OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed > 1);
    OK(dml_txn_commit(&txn, NULL));
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_delete_expected(txn, remote, backend, target, NULL)); OK(dml_txn_commit(&txn, NULL));
}

int main(int argc, char **argv) {
  CHECK(argc == 4);
  dml_repo *source = NULL, *dest = NULL; const dml_repo_options options = {.create = true};
  OK(dml_repo_open(argv[1], &options, &source, NULL)); OK(dml_repo_open(argv[2], &options, &dest, NULL));
  dml_object_id tree, root = populate(source, &tree);
  char *wire = example_scratch(argv[1]), *scratch = wire == NULL ? NULL : example_scratch(wire);
  CHECK(wire != NULL && scratch != NULL); OK(example_export_stream(source, &root, wire, NULL));
  fault_repo = argv[2]; stage_faults(dest, wire, scratch, &root, &tree); apply_faults(dest, wire, scratch, &root);
  OK(dml_repo_close(&dest, NULL)); OK(dml_repo_open(argv[3], &options, &dest, NULL));
  fault_repo = argv[3]; tag_faults(dest, wire, scratch, &root, &tree);
  definition_faults(dest, wire, scratch, &root, &tree);
  receipt_faults(dest, wire, scratch, &root, &tree); fault_repo = NULL;
  OK(dml_repo_close(&dest, NULL)); OK(dml_repo_close(&source, NULL));
  CHECK(remove(wire) == 0); free(wire); free(scratch);
  puts("DMLL staging/apply allocation and receiver publication/receipt rollback faults passed"); return 0;
}

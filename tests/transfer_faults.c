#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#include "../examples/transfer_stream.h"

/* Faults are linked into test copies, never the installed library. Private
 * scratch writes must succeed so late receiver faults reach publication. */
static size_t fail_at, allocation_count;
static size_t fail_read_at, read_count, fail_write_at, write_count;
static bool fail_open, fail_close, io_read_error, fail_eof, fail_get, fail_spill, conflicting_get;
static FILE *io_error_stream;
static dml_buffer conflict_bytes;
static size_t spill_count, get_count, largest_allocation, allocated_bytes;
FILE *dml_fault_fopen(const char *path, const char *mode) {
  if (fail_open) { errno = EIO; return NULL; } return fopen(path, mode);
}
int dml_fault_fclose(FILE *stream) {
  if (io_error_stream == stream) io_error_stream = NULL;
  int result = fclose(stream); if (fail_close) { errno = EIO; return EOF; } return result;
}
int dml_fault_ferror(FILE *stream) { return stream == io_error_stream ? 1 : ferror(stream); }
int dml_fault_fgetc(FILE *stream) {
  if (fail_eof) { io_error_stream = stream; errno = EIO; return EOF; } return fgetc(stream);
}
/* These wrappers affect only fault-subject objects, not the fixture's own IO.
 * Perform a real partial transfer before reporting the short item count. */
size_t dml_fault_fread(void *data, size_t size, size_t count, FILE *stream) {
  if (fail_read_at != 0 && ++read_count == fail_read_at && count > 0) {
    if (io_read_error) { io_error_stream = stream; errno = EIO; }
    return fread(data, size, count - 1, stream);
  }
  return fread(data, size, count, stream);
}
size_t dml_fault_fwrite(const void *data, size_t size, size_t count, FILE *stream) {
  if (fail_write_at != 0 && ++write_count == fail_write_at && count > 0) {
    size_t written = fwrite(data, size, count - 1, stream); errno = EIO; return written;
  }
  return fwrite(data, size, count, stream);
}
static bool fail_put, fail_commit, fail_receipt_put, fail_receipt_delete, fail_tag_put;
static size_t object_puts, head_puts, receipt_puts, tag_puts, fail_ref_at, batch_ref_puts;
static const char *fault_repo;
static const dml_object_id *remove_object_at_commit;
static const dml_bytes stage_ref = {(const uint8_t *)"incoming", 8};
static const dml_bytes remote = {(const uint8_t *)"origin", 6};
static const dml_bytes review_ref = {(const uint8_t *)"review", 6};
static bool fail_allocation(void) { return fail_at != 0 && ++allocation_count == fail_at; }
void *dml_fault_malloc(size_t n) {
  if (n > largest_allocation) largest_allocation = n;
  allocated_bytes += n; return fail_allocation() ? NULL : malloc(n);
}
void *dml_fault_calloc(size_t n, size_t width) { return fail_allocation() ? NULL : calloc(n, width); }
void *dml_fault_realloc(void *old, size_t n) { return fail_allocation() ? NULL : realloc(old, n); }
static bool receiving(MDB_txn *txn) {
  const char *path = NULL;
  return fault_repo != NULL && mdb_env_get_path(mdb_txn_env(txn), &path) == MDB_SUCCESS && strcmp(path, fault_repo) == 0;
}
extern int dml_mdb_txn_spill(MDB_txn *txn, MDB_dbi db);
int dml_fault_spill(MDB_txn *txn, MDB_dbi db) {
  if (receiving(txn)) { ++spill_count; if (fail_spill) return MDB_MAP_FULL; }
  return dml_mdb_txn_spill(txn, db);
}
int dml_fault_get(MDB_txn *txn, MDB_dbi db, MDB_val *key, MDB_val *value) {
  if (receiving(txn)) { ++get_count; if (fail_get) return MDB_BAD_TXN; }
  return mdb_get(txn, db, key, value);
}
static bool prefix(const MDB_val *key, const char *text) {
  size_t n = strlen(text); return key->mv_size >= n && memcmp(key->mv_data, text, n) == 0;
}
int dml_fault_put(MDB_txn *txn, MDB_dbi db, MDB_val *key, MDB_val *value, unsigned flags) {
  if (receiving(txn)) {
    bool receipt = prefix(key, "meta/push-receipts/");
    bool tag = prefix(key, "refs/tags/") || prefix(key, "refs/remotes/origin/tags/");
    object_puts += prefix(key, "objects/"); head_puts += prefix(key, "refs/heads/"); receipt_puts += receipt; tag_puts += tag;
    bool ref = prefix(key, "refs/heads/") || prefix(key, "refs/tags/") || prefix(key, "refs/remotes/");
    if (ref) ++batch_ref_puts;
    if (fail_put || (receipt && fail_receipt_put) || (tag && fail_tag_put) ||
        (ref && fail_ref_at != 0 && batch_ref_puts == fail_ref_at)) return MDB_MAP_FULL;
  }
  int result = mdb_put(txn, db, key, value, flags);
  if (conflicting_get && receiving(txn) && result == MDB_KEYEXIST) {
    value->mv_data = conflict_bytes.data; value->mv_size = conflict_bytes.len;
  }
  return result;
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
  if (remove_object_at_commit != NULL && receiving(txn)) {
    /* Test-only raw corruption fixture: all ref kinds now dangle. */
    char key[49] = "objects/commits/"; MDB_dbi db;
    if (dml_object_id_format(remove_object_at_commit, key + 16, NULL) != DML_OK ||
        mdb_dbi_open(txn, NULL, 0, &db) != MDB_SUCCESS) abort();
    MDB_val value = {48, key};
    if (mdb_del(txn, db, &value, NULL) != MDB_SUCCESS) abort();
    remove_object_at_commit = NULL;
  }
  return mdb_txn_commit(txn);
}
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static void receipt_codec_faults(void) {
  dml_object_id root = {{1}}; uint8_t hash[32] = {0}; dml_buffer bytes = {0};
  dml_ref_update update = {DML_REF_HEAD, {(const uint8_t *)"main", 4}, DML_REF_PUT, NULL, &root};
  allocation_count = 0; fail_at = 1;
  CHECK(dml_push_receipt_encode(&update, 1, (dml_bytes){hash, 32}, 0, &bytes, NULL) == DML_OUT_OF_MEMORY);
  CHECK(bytes.data == NULL && bytes.len == 0); fail_at = 0;
  OK(dml_push_receipt_encode(&update, 1, (dml_bytes){hash, 32}, 0, &bytes, NULL));
  dml_push_receipt_view *view = NULL; allocation_count = 0; fail_at = 1;
  CHECK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL) == DML_OUT_OF_MEMORY);
  CHECK(view == NULL); fail_at = 0;
  OK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL));
  dml_push_receipt_view_close(&view); dml_buffer_free(&bytes);
}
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
  CHECK((type == DML_REC_DATUM ? dml_txn_get_datum(txn, id, &packed, NULL) :
    dml_txn_get_object(txn, type, id, &packed, NULL)) == expected);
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
static void io_faults(dml_repo *repo, dml_repo *source, const char *wire, const char *scratch,
    const dml_object_id *root, const dml_object_id *tree) {
  /* Fixed header, root list, first frame header and first packed record. */
  for (size_t step = 1; step <= 4; ++step) {
    dml_object_id out; memset(&out, 0xa5, sizeof(out));
    read_count = 0; fail_read_at = step;
    dml_status status = dml_repo_import_file_staged(repo, wire, scratch, stage_ref, &out, NULL);
    fail_read_at = 0; CHECK(status == DML_INVALID_BOUNDS && read_count == step); sentinel(&out);
    ref_present(repo, stage_ref, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
    FILE *leftover = fopen(scratch, "rb"); CHECK(leftover == NULL);
  }
  /* A private validated spool can fail after writing part of either record. */
  for (size_t step = 1; step <= 2; ++step) {
    dml_object_id out; memset(&out, 0xa5, sizeof(out));
    write_count = 0; fail_write_at = step;
    dml_status status = dml_repo_import_file_staged(repo, wire, scratch, stage_ref, &out, NULL);
    fail_write_at = 0; CHECK(status == DML_STORAGE_ERROR && write_count == step); sentinel(&out);
    ref_present(repo, stage_ref, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
    FILE *leftover = fopen(scratch, "rb"); CHECK(leftover == NULL);
  }
  /* Exclusive frame output must be removed after header or payload short write;
   * the caller's read transaction remains usable. */
  dml_txn *txn = NULL; OK(dml_txn_begin(source, DML_TXN_READ, &txn, NULL));
  for (size_t step = 1; step <= 2; ++step) {
    write_count = 0; fail_write_at = step;
    dml_status status = dml_txn_export_record_file(txn, DML_REC_TREE, tree, scratch, NULL);
    fail_write_at = 0; CHECK(status == DML_STORAGE_ERROR && write_count == step);
    FILE *leftover = fopen(scratch, "rb"); CHECK(leftover == NULL);
    OK(dml_txn_export_record_file(txn, DML_REC_TREE, tree, scratch, NULL)); CHECK(remove(scratch) == 0);
  }
  dml_txn_abort(&txn);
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
  CHECK(receipt.len == 118 + stage_ref.len && memcmp(receipt.data, "DMLP\1\1", 6) == 0);
  CHECK(receipt.data[6] == 1 && receipt.data[80] == 1);
  for (size_t i = 8; i < 16; ++i) CHECK(receipt.data[i] == 0);
  dml_txn_abort(&txn);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_incremental_file_tag_receipt(repo, wire, scratch, stage_ref, other, 0, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, stage_ref, NULL, operation, false, 0, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  dml_bytes digest = {receipt.data + 48, 32};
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

static void batch_faults(dml_repo *repo, const char *wire, const char *scratch,
    const dml_object_id *root, const dml_object_id *tree) {
  const dml_bytes a = {(const uint8_t *)"batch-a", 7}, b = {(const uint8_t *)"batch-b", 7};
  const dml_bytes operation = {(const uint8_t *)"batch", 5};
  const dml_bytes backend = {(const uint8_t *)"filesystem", 10}, target = {(const uint8_t *)"A", 1};
  dml_ref_update updates[] = {
    {DML_REF_HEAD, a, DML_REF_PUT, NULL, root},
    {DML_REF_HEAD, b, DML_REF_PUT, NULL, root},
    {DML_REF_TAG, a, DML_REF_PUT, NULL, root}};
  CHECK(dml_repo_apply_batch_file_receipt(repo, wire, scratch, updates, 0, operation, 0, 0, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_apply_batch_file_receipt(repo, wire, scratch, updates, 257, operation, 0, 0, NULL) == DML_INVALID_ARGUMENT);
  char *multi = example_scratch(scratch); CHECK(multi != NULL);
  FILE *source = fopen(wire, "rb"), *output = fopen(multi, "wb"); CHECK(source != NULL && output != NULL);
  uint8_t old[40], header[24];
  CHECK(fread(old, 1, sizeof(old), source) == sizeof(old)); memcpy(header, old, sizeof(header));
  CHECK(fwrite(header, 1, 24, output) == 24 && fwrite(root->bytes, 1, 16, output) == 16);
  uint8_t buffer[4096]; size_t n;
  while ((n = fread(buffer, 1, sizeof(buffer), source)) != 0) CHECK(fwrite(buffer, 1, n, output) == n);
  CHECK(!ferror(source) && fclose(source) == 0 && fclose(output) == 0);
  for (size_t i = 0; i < 3; ++i) {
    object_puts = head_puts = receipt_puts = tag_puts = batch_ref_puts = 0;
    fail_ref_at = i == 0 ? 2 : 0; fail_receipt_put = i == 1; fail_commit = i == 2;
    dml_error error = {0};
    dml_status status = dml_repo_apply_batch_file_receipt(repo, multi, scratch, updates, 3, operation, 10, 0, &error);
    if (status != DML_MAP_FULL) fprintf(stderr, "batch fault %zu: %s (%s)\n", i, dml_status_name(status), error.detail);
    CHECK(status == DML_MAP_FULL);
    fail_ref_at = 0; fail_receipt_put = fail_commit = false;
    CHECK(object_puts > 1 && head_puts == 2 && receipt_puts == (i == 0 ? 0 : 1));
    ref_present(repo, a, root, DML_NOT_FOUND); ref_present(repo, b, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND); object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
    dml_txn *tx = NULL; dml_buffer r = {0}; dml_object_id id;
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    CHECK(dml_txn_tag_get(tx, a, &id, NULL) == DML_NOT_FOUND);
    CHECK(dml_txn_push_receipt_get(tx, operation, &r, NULL) == DML_NOT_FOUND); dml_txn_abort(&tx);
  }
  for (size_t attempt = 1; attempt < 256; ++attempt) {
    allocation_count = 0; fail_at = attempt;
    dml_status s = dml_repo_apply_batch_file_receipt(repo, multi, scratch, updates, 3, operation, 10, 0, NULL);
    fail_at = 0;
    if (s == DML_OK) { CHECK(attempt > 1 && allocation_count == attempt - 1); break; }
    CHECK(attempt != 255 && s == DML_OUT_OF_MEMORY); ref_present(repo, a, root, DML_NOT_FOUND);
    object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
  }
  fail_put = fail_commit = true;
  OK(dml_repo_apply_batch_file_receipt(repo, multi, scratch, updates, 3, operation, 99, 0, NULL));
  fail_put = fail_commit = false;
  dml_txn *tx = NULL; dml_buffer receipt = {0};
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  OK(dml_txn_push_receipt_get(tx, operation, &receipt, NULL));
  CHECK(receipt.len == 80 + 3 * 38 + 2 * a.len + b.len && receipt.data[4] == 1 &&
    receipt.data[8] == 10 && receipt.data[6] == 3);
  dml_txn_abort(&tx);
  dml_ref_update reversed[] = {updates[2], updates[1], updates[0]};
  OK(dml_repo_lookup_batch_push_receipt(repo, operation, reversed, 3, (dml_bytes){receipt.data + 48, 32}, NULL));
  /* Both tracking kinds roll back together on the second ref write. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_remote_create(tx, remote, backend, target, NULL)); OK(dml_txn_commit(&tx, NULL));
  dml_ref_update tracking[] = {updates[0], updates[2]};
  fail_ref_at = 2; batch_ref_puts = 0;
  CHECK(dml_repo_import_file_tracking_batch_remote_expected(repo, multi, scratch, remote,
    tracking, 2, backend, target, NULL) == DML_MAP_FULL); fail_ref_at = 0;
  dml_object_id id;
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  CHECK(dml_txn_tracking_ref_get(tx, remote, a, &id, NULL) == DML_NOT_FOUND);
  CHECK(dml_txn_tracking_tag_get(tx, remote, a, &id, NULL) == DML_NOT_FOUND); dml_txn_abort(&tx);
  OK(dml_repo_import_file_tracking_batch_remote_expected(repo, multi, scratch, remote, tracking, 2, backend, target, NULL));
  dml_ref_update bound[DML_REF_BATCH_MAX]; char names[DML_REF_BATCH_MAX][16];
  for (size_t i = 0; i < DML_REF_BATCH_MAX; ++i) {
    int width = snprintf(names[i], sizeof(names[i]), "bound-%03zu", i); CHECK(width > 0 && width < 16);
    bound[i] = (dml_ref_update){DML_REF_HEAD, {(const uint8_t *)names[i], (size_t)width}, DML_REF_PUT, NULL, root};
  }
  const dml_bytes bounds = {(const uint8_t *)"bounds", 6}, bounds_delete = {(const uint8_t *)"bounds-delete", 13};
  remove_object_at_commit = root;
  OK(dml_repo_apply_batch_file_receipt(repo, multi, scratch, bound, DML_REF_BATCH_MAX, bounds, 10, 0, NULL));
  object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
  output = fopen(multi, "wb"); CHECK(output != NULL); memset(header + 8, 0, 16);
  CHECK(fwrite(header, 1, 24, output) == 24 && fclose(output) == 0);
  for (size_t i = 0; i < 3; ++i) { updates[i].op = DML_REF_DELETE; updates[i].expected = root; updates[i].target = NULL; }
  dml_bytes deletion = {(const uint8_t *)"batch-delete", 12};
  for (size_t i = 0; i < DML_REF_BATCH_MAX; ++i) { bound[i].op = DML_REF_DELETE; bound[i].expected = root; bound[i].target = NULL; }
  OK(dml_repo_apply_batch_file_receipt(repo, multi, scratch, bound, DML_REF_BATCH_MAX, bounds_delete, 20, 0, NULL));
  OK(dml_repo_apply_batch_file_receipt(repo, multi, scratch, updates, 3, deletion, 20, 0, NULL));
  ref_present(repo, a, root, DML_NOT_FOUND); ref_present(repo, b, root, DML_NOT_FOUND);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_ref_delete_expected(tx, remote, a, root, NULL));
  OK(dml_txn_tracking_tag_delete_expected(tx, remote, a, root, NULL));
  OK(dml_txn_remote_delete_expected(tx, remote, backend, target, NULL));
  size_t removed; OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed > 1);
  OK(dml_txn_push_receipt_prune_older_than(tx, 20, &removed, NULL)); CHECK(removed == 4);
  OK(dml_txn_commit(&tx, NULL)); dml_buffer_free(&receipt);
  CHECK(remove(multi) == 0); free(multi);
}

static void frames_faults(dml_repo *repo, const char *wire, const char *scratch,
                           const dml_object_id *root, const dml_object_id *tree) {
  FILE *in = fopen(wire, "rb"), *out = fopen(scratch, "wb"); CHECK(in != NULL && out != NULL);
  uint8_t old[40], header[16] = {'D','M','L','F',1}, block[4096]; size_t n;
  CHECK(fread(old, 1, sizeof(old), in) == sizeof(old)); memcpy(header + 8, old + 16, 8);
  CHECK(fwrite(header, 1, 16, out) == 16);
  while ((n = fread(block, 1, sizeof(block), in)) != 0) CHECK(fwrite(block, 1, n, out) == n);
  CHECK(!ferror(in) && fclose(in) == 0 && fclose(out) == 0);
  /* Every injected post-writer failure rolls back definition plus any earlier
   * imported/spilled pages, and failed commit consumes the poisoned writer. */
  for (size_t mode = 0; mode < 12; ++mode) {
    dml_txn *txn = NULL; OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_remote_create(txn, remote, (dml_bytes){(const uint8_t *)"filesystem", 10},
      (dml_bytes){(const uint8_t *)"A", 1}, NULL));
    fail_open = mode == 0; fail_close = mode == 1 || mode == 10 || mode == 11;
    fail_read_at = mode >= 2 && mode <= 4 ? mode - 1 : mode == 10 ? 1 : 0; read_count = 0;
    io_read_error = mode >= 2 && mode <= 4; fail_eof = mode == 5;
    fail_get = mode == 6; fail_put = mode == 7; fail_spill = mode == 8;
    if (mode == 9 || mode == 11) { allocation_count = 0; fail_at = 1; }
    dml_status status = dml_txn_import_frames_file(txn, scratch, NULL);
    fail_open = fail_close = io_read_error = fail_eof = fail_get = fail_put = fail_spill = false;
    fail_read_at = fail_at = 0;
    CHECK(status == (mode == 9 || mode == 11 ? DML_OUT_OF_MEMORY : mode == 10 ? DML_INVALID_BOUNDS :
      mode == 7 || mode == 8 ? DML_MAP_FULL : DML_STORAGE_ERROR));
    CHECK(dml_txn_import_frames_file(txn, scratch, NULL) == DML_INVALID_STATE);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND); object_present(repo, DML_REC_COMMIT, root, DML_NOT_FOUND);
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); dml_repo_stats stats; OK(dml_txn_stats(txn, &stats, NULL));
    CHECK(stats.named_remotes == 0 && stats.tracking == 0); dml_txn_abort(&txn);
  }
  /* Exhaust each actual allocation, without inventing a production allocator. */
  size_t allocations = 0;
  for (size_t attempt = 1; attempt < 256; ++attempt) {
    dml_txn *txn = NULL; OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    allocation_count = 0; fail_at = attempt;
    dml_status status = dml_txn_import_frames_file(txn, scratch, NULL); fail_at = 0;
    if (status == DML_OK) { allocations = allocation_count; dml_txn_abort(&txn); CHECK(allocations == attempt - 1); break; }
    CHECK(status == DML_OUT_OF_MEMORY && attempt != 255);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE); object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
  }
  CHECK(allocations > 0);
  dml_txn *txn = NULL; OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  largest_allocation = allocated_bytes = spill_count = 0;
  OK(dml_txn_import_frames_file(txn, scratch, NULL));
  CHECK(largest_allocation == (16u << 20) && spill_count == 50);
  printf("DMLF 50-frame allocation bytes=%zu max=%zu spill calls=%zu\n", allocated_bytes, largest_allocation, spill_count);
  OK(dml_txn_import_frames_file(txn, scratch, NULL)); CHECK(spill_count == 100); /* reuse spills too */
  dml_tree_entry wrong_entry = {{(const uint8_t *)"different", 9}, {{0}}};
  dml_object_input wrong_tree = {.type = DML_REC_TREE, .value.tree = {&wrong_entry, 1}};
  OK(dml_object_encode(&wrong_tree, &conflict_bytes, NULL));
  for (size_t malformed = 0; malformed < 2; ++malformed) {
    if (malformed) { OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); OK(dml_txn_import_frames_file(txn, scratch, NULL)); conflict_bytes.data[0] = 'X'; }
    conflicting_get = true; dml_status conflict = dml_txn_import_frames_file(txn, scratch, NULL); conflicting_get = false;
    CHECK(conflict == DML_INTEGRITY_ERROR); CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
  }
  dml_buffer_free(&conflict_bytes);
  /* A late native commit failure rolls back payload and tracking together. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); OK(dml_txn_import_frames_file(txn, scratch, NULL));
  OK(dml_txn_remote_create(txn, remote, (dml_bytes){(const uint8_t *)"filesystem", 10}, (dml_bytes){(const uint8_t *)"A", 1}, NULL));
  dml_remote_expected expected = {true, {(const uint8_t *)"filesystem", 10}, {(const uint8_t *)"A", 1}};
  dml_tracking_update row = {.kind = DML_REF_HEAD, .name = stage_ref, .action = DML_TRACKING_PUT, .target = *root};
  OK(dml_txn_remote_apply_expected(txn, remote, &expected, DML_REMOTE_KEEP, NULL, &row, 1, NULL));
  fail_commit = true; CHECK(dml_txn_commit(&txn, NULL) == DML_MAP_FULL); fail_commit = false;
  object_present(repo, DML_REC_TREE, tree, DML_NOT_FOUND);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); dml_repo_stats stats; OK(dml_txn_stats(txn, &stats, NULL));
  CHECK(stats.tracking == 0 && stats.named_remotes == 0); dml_txn_abort(&txn);
  /* A test-copy-only 1MiB aggregate seam exercises the same uint64 arithmetic
   * as the production 1TiB bound, without terabyte fixture IO. */
  const size_t limit = 1u << 20; uint8_t *payload = calloc(limit, 1); CHECK(payload != NULL);
  for (size_t extra = 0; extra < 2; ++extra) {
    dml_buffer packed = {0}; dml_object_id id;
    dml_datum_input input = {.kind = DML_DATUM_BYTES, .value.bytes = {payload, limit - 80 + extra}};
    OK(dml_datum_encode(&input, &packed, NULL)); CHECK(packed.len + 40 == limit + extra);
    OK(dml_object_id_compute(packed.data, packed.len, &id, NULL));
    FILE *file = fopen(scratch, "wb"); CHECK(file != NULL);
    uint8_t file_header[16] = {'D','M','L','F',1,0,0,0,1}, frame[24] = {DML_REC_DATUM};
    for (size_t i = 0; i < 4; ++i) frame[4+i] = (uint8_t)(packed.len >> (8*i));
    memcpy(frame + 8, id.bytes, 16);
    CHECK(fwrite(file_header, 1, 16, file) == 16 && fwrite(frame, 1, 24, file) == 24 &&
      fwrite(packed.data, 1, packed.len, file) == packed.len && fclose(file) == 0);
    dml_buffer_free(&packed); OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    dml_status status = dml_txn_import_frames_file(txn, scratch, NULL);
    CHECK(status == (extra ? DML_INVALID_BOUNDS : DML_OK));
    if (extra) CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE); else dml_txn_abort(&txn);
    object_present(repo, DML_REC_DATUM, &id, DML_NOT_FOUND);
  }
  free(payload); CHECK(remove(scratch) == 0);
}
static int compare_roots(const void *a, const void *b) { return memcmp(a, b, DML_OBJECT_ID_SIZE); }
static void root_limit(dml_repo *source, dml_repo *dest, const char *scratch, const dml_object_id *tree) {
  dml_object_id roots[DML_REF_BATCH_MAX]; dml_ref_update updates[DML_REF_BATCH_MAX];
  char names[DML_REF_BATCH_MAX][16]; dml_txn *tx = NULL;
  OK(dml_txn_begin(source, DML_TXN_WRITE, &tx, NULL));
  for (size_t i = 0; i < DML_REF_BATCH_MAX; ++i) {
    roots[i] = put(tx, (dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {*tree, {i == 0 ? NULL : &roots[i - 1], i == 0 ? 0 : 1}}});
    int width = snprintf(names[i], sizeof(names[i]), "root-%03zu", i); CHECK(width > 0 && width < 16);
    updates[i] = (dml_ref_update){DML_REF_HEAD, {(const uint8_t *)names[i], (size_t)width}, DML_REF_PUT, NULL, &roots[i]};
  }
  OK(dml_txn_commit(&tx, NULL));
  char *wire = example_scratch(scratch), *frame = wire == NULL ? NULL : example_scratch(wire);
  CHECK(wire != NULL && frame != NULL);
  uint8_t header[24] = {'D', 'M', 'L', 'L', 1}; header[9] = 1; header[16] = header[17] = 1;
  FILE *out = fopen(wire, "wbx"); CHECK(out != NULL && fwrite(header, 1, 24, out) == 24);
  dml_object_id sorted[DML_REF_BATCH_MAX]; memcpy(sorted, roots, sizeof(sorted));
  qsort(sorted, DML_REF_BATCH_MAX, sizeof(sorted[0]), compare_roots);
  CHECK(fwrite(sorted, sizeof(sorted[0]), DML_REF_BATCH_MAX, out) == DML_REF_BATCH_MAX);
  OK(dml_txn_begin(source, DML_TXN_READ, &tx, NULL));
  for (size_t i = 0; i <= DML_REF_BATCH_MAX; ++i) {
    OK(dml_txn_export_record_file(tx, i == 0 ? DML_REC_TREE : DML_REC_COMMIT, i == 0 ? tree : &roots[i - 1], frame, NULL));
    FILE *in = fopen(frame, "rb"); CHECK(in != NULL); uint8_t bytes[256]; size_t n;
    while ((n = fread(bytes, 1, sizeof(bytes), in)) != 0) CHECK(fwrite(bytes, 1, n, out) == n);
    CHECK(!ferror(in) && fclose(in) == 0 && remove(frame) == 0);
  }
  dml_txn_abort(&tx); CHECK(fclose(out) == 0);
  const dml_bytes operation = {(const uint8_t *)"root-limit", 10}, deletion = {(const uint8_t *)"root-limit-delete", 17};
  OK(dml_repo_apply_batch_file_receipt(dest, wire, scratch, updates, DML_REF_BATCH_MAX, operation, 0, 0, NULL));
  ref_present(dest, updates[255].name, &roots[255], DML_OK);
  memset(header + 8, 0, 16); out = fopen(wire, "wb");
  CHECK(out != NULL && fwrite(header, 1, 24, out) == 24 && fclose(out) == 0);
  for (size_t i = 0; i < DML_REF_BATCH_MAX; ++i) {
    updates[i].op = DML_REF_DELETE; updates[i].expected = &roots[i]; updates[i].target = NULL;
  }
  OK(dml_repo_apply_batch_file_receipt(dest, wire, scratch, updates, DML_REF_BATCH_MAX, deletion, 0, 0, NULL));
  OK(dml_txn_begin(dest, DML_TXN_WRITE, &tx, NULL)); size_t removed;
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 257);
  OK(dml_txn_push_receipt_prune_older_than(tx, 0, &removed, NULL)); CHECK(removed == 2);
  OK(dml_txn_commit(&tx, NULL)); CHECK(remove(wire) == 0); free(frame); free(wire);
}

static void initialization_faults(const char *base) {
  const uint8_t schema[] = {'D','M','L','1',1,0,1,0,24,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0};
  for (unsigned which = 0; which < 2; which++) {
    char path[4096]; CHECK(snprintf(path, sizeof(path), "%s-init-%u", base, which) > 0);
    dml_repo *repo = NULL; fault_repo = path;
    fail_put = which == 0; fail_commit = which == 1;
    CHECK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL) == DML_MAP_FULL && repo == NULL);
    fail_put = fail_commit = false; fault_repo = NULL;
    MDB_env *env = NULL; MDB_txn *tx = NULL; MDB_dbi db; MDB_stat stats;
    CHECK(mdb_env_create(&env) == 0 && mdb_env_open(env, path, MDB_RDONLY, 0664) == 0);
    CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &tx) == 0 && mdb_dbi_open(tx, NULL, 0, &db) == 0);
    MDB_val key = {11, "meta/schema"}, value;
    CHECK(mdb_get(tx, db, &key, &value) == MDB_NOTFOUND);
    CHECK(mdb_stat(tx, db, &stats) == 0 && stats.ms_entries == 0);
    mdb_txn_abort(tx); mdb_env_close(env);
    CHECK(dml_repo_open_readonly(path, &repo, NULL) == DML_NOT_FOUND && repo == NULL);
    OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
    uint32_t version = 0; OK(dml_repo_schema(repo, &version, NULL)); CHECK(version == 1);
    OK(dml_repo_close(&repo, NULL));
    CHECK(mdb_env_create(&env) == 0 && mdb_env_open(env, path, MDB_RDONLY, 0664) == 0);
    CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &tx) == 0 && mdb_dbi_open(tx, NULL, 0, &db) == 0);
    CHECK(mdb_get(tx, db, &key, &value) == 0 && value.mv_size == sizeof(schema) &&
          memcmp(value.mv_data, schema, sizeof(schema)) == 0);
    CHECK(mdb_stat(tx, db, &stats) == 0 && stats.ms_entries == 1);
    mdb_txn_abort(tx); mdb_env_close(env);
  }
}

int main(int argc, char **argv) {
  CHECK(argc == 4); initialization_faults(argv[1]);
  dml_repo *source = NULL, *dest = NULL; const dml_repo_options options = {.create = true};
  OK(dml_repo_open(argv[1], &options, &source, NULL)); OK(dml_repo_open(argv[2], &options, &dest, NULL));
  dml_object_id tree, root = populate(source, &tree);
  char *wire = example_scratch(argv[1]), *scratch = wire == NULL ? NULL : example_scratch(wire);
  CHECK(wire != NULL && scratch != NULL); OK(example_export_stream(source, &root, wire, NULL));
  fault_repo = argv[2]; io_faults(dest, source, wire, scratch, &root, &tree);
  stage_faults(dest, wire, scratch, &root, &tree); apply_faults(dest, wire, scratch, &root);
  OK(dml_repo_close(&dest, NULL)); OK(dml_repo_open(argv[3], &options, &dest, NULL));
  fault_repo = argv[3]; frames_faults(dest, wire, scratch, &root, &tree);
  batch_faults(dest, wire, scratch, &root, &tree);
  root_limit(source, dest, scratch, &tree);
  tag_faults(dest, wire, scratch, &root, &tree);
  definition_faults(dest, wire, scratch, &root, &tree);
  receipt_faults(dest, wire, scratch, &root, &tree); fault_repo = NULL;
  OK(dml_repo_close(&dest, NULL)); OK(dml_repo_close(&source, NULL));
  CHECK(remove(wire) == 0); free(wire); free(scratch);
  receipt_codec_faults();
  puts("DMLL short IO, staging/apply allocation and receiver publication/receipt rollback faults passed"); return 0;
}

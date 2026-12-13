#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <lmdb.h>
#define DML_MERGE_NATIVE_TEST
#include "installed_merge.c"
#include "../src/repo_storage.h"
#include "../src/repo_internal.h"

static size_t allocation, fail_allocation, operation, fail_operation, repo_writes, fail_repo_write;
static bool fail_repo_commit;
static unsigned synthetic_cycle;
static dml_object_id cycle_ids[2];
static dml_buffer cycle_records[2];
static size_t borrows;
dml_status dml_merge_borrow(dml_txn *tx, dml_record_type type, const dml_object_id *id,
    size_t max, dml_bytes *out, dml_error *e) {
  borrows++;
  if (synthetic_cycle && type == DML_REC_COMMIT) {
    for (unsigned i = 0; i < synthetic_cycle; i++) if (same(*id, cycle_ids[i])) {
      CHECK(cycle_records[i].len <= max);
      *out = (dml_bytes){cycle_records[i].data, cycle_records[i].len}; return DML_OK;
    }
  }
  return dml_txn_borrow_object(tx, type, id, max, out, e);
}
void *dml_merge_malloc(size_t n) { return ++allocation == fail_allocation ? NULL : malloc(n); }
void *dml_merge_calloc(size_t n, size_t m) { return ++allocation == fail_allocation ? NULL : calloc(n, m); }
static bool fault(void) { return ++operation == fail_operation; }
int dml_merge_env_create(MDB_env **e) { return fault() ? EIO : mdb_env_create(e); }
int dml_merge_env_open(MDB_env *e, const char *p, unsigned f, mdb_mode_t m) { return fault() ? EIO : mdb_env_open(e, p, f, m); }
int dml_merge_set_mapsize(MDB_env *e, size_t n) { return fault() ? EIO : mdb_env_set_mapsize(e, n); }
int dml_merge_txn_begin(MDB_env *e, MDB_txn *p, unsigned f, MDB_txn **t) { return fault() ? EIO : mdb_txn_begin(e, p, f, t); }
int dml_merge_dbi_open(MDB_txn *t, const char *n, unsigned f, MDB_dbi *d) { return fault() ? EIO : mdb_dbi_open(t, n, f, d); }
int dml_merge_get(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) { return fault() ? EIO : mdb_get(t, d, k, v); }
int dml_merge_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) { return fault() ? EIO : mdb_put(t, d, k, v, f); }
int dml_merge_del(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) { return fault() ? EIO : mdb_del(t, d, k, v); }
int dml_merge_cursor_open(MDB_txn *t, MDB_dbi d, MDB_cursor **c) { return fault() ? EIO : mdb_cursor_open(t, d, c); }
int dml_merge_cursor_get(MDB_cursor *c, MDB_val *k, MDB_val *v, MDB_cursor_op o) { return fault() ? EIO : mdb_cursor_get(c, k, v, o); }
int dml_merge_commit(MDB_txn *t) { if (fault()) { mdb_txn_abort(t); return EIO; } return mdb_txn_commit(t); }
int dml_merge_repo_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) {
  if (++repo_writes == fail_repo_write) return EIO;
  return mdb_put(t, d, k, v, f);
}
int dml_merge_repo_commit(MDB_txn *t) {
  if (fail_repo_commit) { fail_repo_commit = false; mdb_txn_abort(t); return EIO; }
  return mdb_txn_commit(t);
}
static dml_service_code attempt(dml_txn *tx, dml_object_id b, dml_object_id c, dml_merge_plan **p, dml_service_error *e) {
  dml_ref_expected expected = {true, b}; dml_merge_options options = {.strict = true};
  return dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &c, &options, p, e);
}
static void check_rollback(dml_repo *repo, dml_object_id b, size_t objects) {
  dml_txn *tx = NULL; OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  check_tip(tx, DML_REF_HEAD, b); dml_repo_stats stats;
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.entries == objects); dml_txn_abort(&tx);
}
static void native_checks(dml_repo *repo, dml_object_id root, dml_object_id a, dml_object_id b, dml_object_id c) {
  dml_txn *tx = NULL; dml_service_error e = {0};
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_repo_stats stats; OK(dml_txn_stats(tx, &stats, NULL)); size_t objects = stats.entries;
  dml_merge_plan *p = NULL;
  allocation = operation = 0; SERVICE(attempt(tx, b, c, &p, &e));
  size_t allocations = allocation, operations = operation; dml_merge_plan_free(p); p = NULL;
  for (size_t i = 1; i <= allocations; i++) {
    allocation = 0; fail_allocation = i;
    CHECK(attempt(tx, b, c, &p, &e) == DML_SERVICE_RESOURCE_ERROR && p == NULL && e.cause == DML_OUT_OF_MEMORY);
  }
  fail_allocation = 0;
  for (size_t i = 1; i <= operations; i++) {
    operation = 0; fail_operation = i;
    CHECK(attempt(tx, b, c, &p, &e) == DML_SERVICE_RESOURCE_ERROR && p == NULL);
  }
  fail_operation = 0; SERVICE(attempt(tx, b, c, &p, &e));
  dml_merge_result out = {0};
  CHECK(dml_merge_plan_get(p, &out, (dml_service_error *)&out) == DML_SERVICE_INVALID_ARGUMENT);
  out.parent_count = 1;
  CHECK(dml_merge_plan_get(p, &out, &e) == DML_SERVICE_INVALID_ARGUMENT && out.parent_count == 1);
  out = (dml_merge_result){0};
  dml_ref_expected expected = {true, b}; dml_merge_options options = {0}; dml_merge_plan *empty = NULL;
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &c, &options, (dml_merge_plan **)&expected, &e) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &c, &options, &empty, (dml_service_error *)&options) == DML_SERVICE_INVALID_ARGUMENT);
  dml_txn_abort(&tx);
  /* Invalid outputs never alter plan/result storage and poison only apply writers. */
  CHECK(dml_merge_plan_get(p, (dml_merge_result *)p, &e) == DML_SERVICE_INVALID_ARGUMENT);
  for (unsigned mode = 0; mode < 5; mode++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    out = (dml_merge_result){0};
    dml_merge_result *slot = &out; dml_service_error *error = &e;
    if (mode == 0) slot = NULL;
    if (mode == 1) out.parent_count = 1;
    if (mode == 2) error = (dml_service_error *)&out;
    if (mode == 3) slot = (dml_merge_result *)tx;
    if (mode == 4) slot = (dml_merge_result *)p;
    CHECK(dml_merge_apply(tx, p, slot, error) == DML_SERVICE_INVALID_ARGUMENT);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
    out = (dml_merge_result){0}; check_rollback(repo, b, objects);
  }
  /* Exhaust every apply allocation/scratch failure: no result or durable write. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); allocation = operation = 0;
  SERVICE(dml_merge_apply(tx, p, &out, &e)); allocations = allocation; operations = operation;
  dml_merge_result_free(&out); dml_txn_abort(&tx);
  for (size_t i = 1; i <= allocations; i++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); allocation = 0; fail_allocation = i;
    CHECK(dml_merge_apply(tx, p, &out, &e) == DML_SERVICE_RESOURCE_ERROR && out.parents == NULL && out.parent_count == 0);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); fail_allocation = 0;
    check_rollback(repo, b, objects);
  }
  for (size_t i = 1; i <= operations; i++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); operation = 0; fail_operation = i;
    CHECK(dml_merge_apply(tx, p, &out, &e) == DML_SERVICE_RESOURCE_ERROR && out.parents == NULL);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); fail_operation = 0;
    check_rollback(repo, b, objects);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); repo_writes = 0;
  SERVICE(dml_merge_apply(tx, p, &out, &e)); size_t writes = repo_writes;
  dml_merge_result_free(&out); dml_txn_abort(&tx); CHECK(writes >= 2);
  for (size_t i = 1; i <= writes; i++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); repo_writes = 0; fail_repo_write = i;
    CHECK(dml_merge_apply(tx, p, &out, &e) == DML_SERVICE_CORE_ERROR && out.parents == NULL);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); fail_repo_write = 0;
    check_rollback(repo, b, objects);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); SERVICE(dml_merge_apply(tx, p, &out, &e));
  fail_repo_commit = true; CHECK(dml_txn_commit(&tx, NULL) == DML_STORAGE_ERROR && tx == NULL);
  dml_merge_result_free(&out); check_rollback(repo, b, objects);
  /* Original guard is never adopted from a later writer. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, B("main"), &a, &(dml_ref_expected){true, b}, NULL));
  CHECK(dml_merge_apply(tx, p, &out, &e) == DML_SERVICE_CONFLICT);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); check_rollback(repo, b, objects);
  dml_merge_plan_free(p);
  /* Malformed stored guards outrank missing proposed targets; analysis is read-only. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  MDB_val key = {15, "refs/heads/main"}, value = {1, "x"};
  CHECK(mdb_put(tx->native, tx->repo->dbi, &key, &value, 0) == 0);
  dml_object_id missing = {{255}}; expected = (dml_ref_expected){true, b}; p = NULL;
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &missing, &options, &p, &e) == DML_SERVICE_INTEGRITY_ERROR);
  CHECK(!tx->poisoned && p == NULL); dml_txn_abort(&tx);
  /* Synthetic cycle bytes are isolated to this test-only borrowed-record seam;
   * content-address validation otherwise makes real hash-consistent cycles infeasible. */
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_buffer original = {0}; OK(dml_txn_get_object(tx, DML_REC_COMMIT, &root, &original, NULL));
  dml_object_view view; OK(dml_object_decode(original.data, original.len, &view, NULL));
  dml_object_id empty_tree = view.reference; dml_buffer_free(&original);
  cycle_ids[0] = root; cycle_ids[1] = a;
  for (unsigned mode = 1; mode <= 2; mode++) {
    for (unsigned i = 0; i < mode; i++) {
      dml_object_id parent = cycle_ids[mode == 1 ? 0 : 1 - i];
      OK(dml_object_encode(&(dml_object_input){.type = DML_REC_COMMIT,
          .value.commit = {empty_tree, {&parent, 1}}}, &cycle_records[i], NULL));
    }
    synthetic_cycle = mode; p = NULL; borrows = 0;
    CHECK(attempt(tx, b, c, &p, &e) == DML_SERVICE_INTEGRITY_ERROR && e.cause == DML_INTEGRITY_ERROR && p == NULL);
    expected = (dml_ref_expected){true, root}; size_t before = borrows;
    CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &missing, &options, &p, &e) == DML_SERVICE_CONFLICT);
    CHECK(borrows == before);
    synthetic_cycle = 0;
    for (unsigned i = 0; i < mode; i++) dml_buffer_free(&cycle_records[i]);
  }
  dml_txn_abort(&tx);
  /* Every visited ancestor's Tree is required even outside the selected LCA. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_buffer datum_bytes = {0}; dml_object_id datum;
  OK(dml_datum_encode(&(dml_datum_input){.kind = DML_DATUM_NULL}, &datum_bytes, NULL));
  OK(dml_txn_put_datum(tx, datum_bytes.data, datum_bytes.len, &datum, NULL)); dml_buffer_free(&datum_bytes);
  dml_object_id node = put(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, datum}});
  dml_object_id dag = put(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag = {.root = node}});
  dml_tree_entry entry = {B("ancestor"), dag};
  dml_object_id unique_tree = put(tx, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id ancestor = commit(tx, unique_tree, NULL, 0), child = commit(tx, empty_tree, &ancestor, 1);
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, B("main"), &child, &(dml_ref_expected){true, b}, NULL));
  OK(dml_txn_delete_scanned_object(tx, DML_REC_TREE, &unique_tree, NULL));
  p = NULL; expected = (dml_ref_expected){true, child};
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &child, &options, &p, &e) == DML_SERVICE_INTEGRITY_ERROR && e.cause == DML_NOT_FOUND && p == NULL);
  CHECK(!tx->poisoned); dml_txn_abort(&tx);
  /* Malformed ancestor records fail closed before policy, without writer poison. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  char hex[DML_OBJECT_ID_HEX_SIZE + 1], key_bytes[49];
  OK(dml_object_id_format(&root, hex, NULL));
  int key_len = snprintf(key_bytes, sizeof(key_bytes), "objects/commits/%s", hex);
  key = (MDB_val){(size_t)key_len, key_bytes}; value = (MDB_val){1, "x"};
  CHECK(mdb_put(tx->native, tx->repo->dbi, &key, &value, 0) == 0); p = NULL;
  CHECK(attempt(tx, b, c, &p, &e) == DML_SERVICE_INTEGRITY_ERROR && p == NULL);
  CHECK(!tx->poisoned); dml_txn_abort(&tx);
  /* Damage below the direct parents is detected at plan and at apply. */
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); p = plan(tx, DML_REF_HEAD, b, root, false); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_delete_scanned_object(tx, DML_REC_COMMIT, &root, NULL));
  CHECK(dml_merge_apply(tx, p, &out, &e) == DML_SERVICE_INTEGRITY_ERROR && e.cause == DML_NOT_FOUND);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); dml_merge_plan_free(p);
  check_rollback(repo, b, objects);
  printf("Merge fault checks: %zu allocations, %zu scratch calls, %zu repository writes; rollback/poisoning passed.\n", allocations, operations, writes);
}

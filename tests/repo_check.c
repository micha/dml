#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lmdb.h>

#include "dml/repo.h"
#include "dml/transfer.h"
#include "../examples/transfer_stream.h"

#define CHECK(condition) do { \
  if (!(condition)) { \
    fprintf(stderr, "repo_check:%d: %s\n", __LINE__, #condition); \
    exit(EXIT_FAILURE); \
  } \
} while (0)
#define OK(call) do { \
  dml_status check_status = (call); \
  if (check_status != DML_OK) { \
    fprintf(stderr, "repo_check:%d: %s returned %s\n", __LINE__, #call, dml_status_name(check_status)); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

static size_t allocation_limit;
static size_t allocation_count;
static size_t delete_limit;
static size_t delete_count;
static int cursor_open_error;
static size_t cursor_get_limit;
static size_t cursor_get_count;

int dml_check_fault_cursor_open(MDB_txn *txn, MDB_dbi dbi, MDB_cursor **cursor) {
  if (cursor_open_error != 0) return cursor_open_error;
  return mdb_cursor_open(txn, dbi, cursor);
}

int dml_check_fault_cursor_get(MDB_cursor *cursor, MDB_val *key, MDB_val *value, MDB_cursor_op op) {
  if (++cursor_get_count == cursor_get_limit) return MDB_BAD_TXN;
  return mdb_cursor_get(cursor, key, value, op);
}

void *dml_check_fault_malloc(size_t size) {
  if (++allocation_count == allocation_limit) return NULL;
  return malloc(size);
}

void *dml_check_fault_realloc(void *items, size_t size) {
  if (++allocation_count == allocation_limit) return NULL;
  return realloc(items, size);
}

int dml_check_fault_del(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value) {
  if (++delete_count == delete_limit) return MDB_MAP_FULL;
  return mdb_del(txn, dbi, key, value);
}

typedef struct {
  dml_record_type type;
  dml_object_id id;
} typed_id;

typedef struct {
  dml_object_id leaf;
  dml_object_id staged;
  typed_id detached[5];
  typed_id loose;
} fixture;

typedef struct {
  const typed_id *expected;
  size_t count;
  unsigned seen;
} expected_visits;

static void visit(void *context, dml_record_type type, const dml_object_id *id) {
  expected_visits *visits = context;
  for (size_t i = 0; i < visits->count; i++) {
    if (type == visits->expected[i].type &&
        memcmp(id->bytes, visits->expected[i].id.bytes, DML_OBJECT_ID_SIZE) == 0) {
      CHECK((visits->seen & (1u << i)) == 0);
      visits->seen |= 1u << i;
      return;
    }
  }
  CHECK(!"unexpected unreachable ID");
}

static dml_bytes bytes(const char *text) {
  return (dml_bytes){(const uint8_t *)text, strlen(text)};
}

static dml_object_id put_datum(dml_txn *txn, dml_datum_input input) {
  dml_object_id id;
  dml_buffer packed = {0};
  OK(dml_datum_encode(&input, &packed, NULL));
  OK(dml_txn_put_datum(txn, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed);
  return id;
}

static dml_object_id put_number(dml_txn *txn, int64_t value) {
  return put_datum(txn, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = value});
}

static dml_object_id put_object(dml_txn *txn, dml_object_input input) {
  dml_object_id id;
  dml_buffer packed = {0};
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(txn, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed);
  return id;
}

static dml_object_id put_node(dml_txn *txn, uint32_t kind, dml_object_id target) {
  return put_object(txn, (dml_object_input){.type = DML_REC_NODE, .value.node = {kind, target}});
}

static dml_object_id put_dag(dml_txn *txn, dml_object_id root,
                              const dml_dag_binding *bindings, size_t count) {
  return put_object(txn, (dml_object_input){.type = DML_REC_DAG, .value.dag = {root, bindings, count}});
}

static dml_object_id put_tree(dml_txn *txn, const dml_tree_entry *entries, size_t count) {
  return put_object(txn, (dml_object_input){.type = DML_REC_TREE, .value.tree = {entries, count}});
}

static dml_object_id put_commit(dml_txn *txn, dml_object_id tree, const dml_object_id *parent) {
  return put_object(txn, (dml_object_input){.type = DML_REC_COMMIT,
                                            .value.commit = {tree, {parent, parent != NULL}}});
}

static void expect_report(dml_repo_integrity actual, dml_repo_integrity expected) {
#define FIELD(name) CHECK(actual.name == expected.name)
  FIELD(refs);
  FIELD(broken_refs);
  FIELD(invalid_entries);
  FIELD(invalid_objects);
  FIELD(reachable_objects);
  FIELD(broken_reachable_edges);
  FIELD(broken_unreachable_edges);
  FIELD(intact_unreachable_objects);
  FIELD(broken_unreachable_objects);
#undef FIELD
}

static const dml_repo_integrity sentinel = {.refs = 999, .reachable_objects = 999};

#define CHAIN_LENGTH 64
#define ROOTED_COUNT (1 + CHAIN_LENGTH + 8)

static fixture seed(const char *path) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  fixture ids = {0};
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  dml_repo_integrity report = sentinel;
  expected_visits visits = {0};
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_check_integrity(NULL, &report, visit, &visits, NULL) == DML_INVALID_ARGUMENT);
  expect_report(report, sentinel);
  CHECK(dml_txn_check_integrity(txn, NULL, visit, &visits, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_check_integrity(txn, &report, visit, &visits, NULL));
  expect_report(report, (dml_repo_integrity){0});
  dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  ids.leaf = put_number(txn, 7);
  dml_object_id tip = ids.leaf;
  for (size_t i = 0; i < CHAIN_LENGTH; i++) {
    tip = put_datum(txn, (dml_datum_input){.kind = DML_DATUM_LIST, .value.ids = {&tip, 1}});
  }
  dml_object_id inner_node = put_node(txn, DML_NODE_LITERAL, tip);
  dml_object_id inner_dag = put_dag(txn, inner_node, NULL, 0);
  dml_object_id subdag = put_node(txn, DML_NODE_SUBDAG, inner_dag);
  dml_dag_binding binding = {bytes("leaf"), put_node(txn, DML_NODE_LITERAL, ids.leaf)};
  dml_object_id outer_dag = put_dag(txn, subdag, &binding, 1);
  dml_tree_entry entry = {bytes("input"), outer_dag};
  dml_object_id tree = put_tree(txn, &entry, 1);
  ids.staged = put_commit(txn, tree, NULL);
  dml_object_id result = put_commit(txn, tree, &ids.staged);
  OK(dml_txn_ref_create(txn, bytes("incoming"), &ids.staged, NULL));
  OK(dml_txn_ref_create(txn, bytes("result-pin"), &result, NULL));
  OK(dml_txn_ref_create(txn, bytes("second-pin"), &result, NULL));

  /* A detached branch can reference retained history without being a root. */
  dml_object_id detached_leaf = put_number(txn, 9);
  dml_object_id detached_node = put_node(txn, DML_NODE_LITERAL, detached_leaf);
  dml_object_id detached_dag = put_dag(txn, detached_node, NULL, 0);
  dml_tree_entry entries[] = {entry, {bytes("side"), detached_dag}};
  dml_object_id detached_tree = put_tree(txn, entries, 2);
  dml_object_id detached_commit = put_commit(txn, detached_tree, &result);
  ids.detached[0] = (typed_id){DML_REC_DATUM, detached_leaf};
  ids.detached[1] = (typed_id){DML_REC_NODE, detached_node};
  ids.detached[2] = (typed_id){DML_REC_DAG, detached_dag};
  ids.detached[3] = (typed_id){DML_REC_TREE, detached_tree};
  ids.detached[4] = (typed_id){DML_REC_COMMIT, detached_commit};
  ids.loose = (typed_id){DML_REC_DATUM, put_number(txn, 11)};

  report = sentinel;
  CHECK(dml_txn_check_integrity(txn, &report, visit, &visits, NULL) == DML_INVALID_STATE);
  expect_report(report, sentinel);
  OK(dml_txn_commit(&txn, NULL)); /* Checker rejection must not poison writes. */

  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_ref_delete_expected(txn, bytes("incoming"), &ids.staged, NULL));
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));
  return ids;
}

static void inspect_clean(const char *path, const fixture *ids) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  dml_object_id ref;
  CHECK(dml_txn_ref_get(txn, bytes("incoming"), &ref, NULL) == DML_NOT_FOUND);

  typed_id expected[] = {ids->detached[0], ids->detached[1], ids->detached[2],
                         ids->detached[3], ids->detached[4], ids->loose};
  expected_visits visits = {expected, 6, 0};
  dml_repo_integrity report;
  OK(dml_txn_check_integrity(txn, &report, visit, &visits, NULL));
  expect_report(report, (dml_repo_integrity){.refs = 2, .reachable_objects = ROOTED_COUNT,
                                            .intact_unreachable_objects = 6});
  CHECK(visits.seen == (1u << visits.count) - 1);
  dml_txn_abort(&txn);
  OK(dml_repo_close(&repo, NULL));
}

static void raw_put(MDB_txn *txn, MDB_dbi dbi, const char *key, dml_bytes value) {
  MDB_val native_key = {strlen(key), (void *)key};
  MDB_val native_value = {value.len, (void *)value.data};
  CHECK(mdb_put(txn, dbi, &native_key, &native_value, 0) == MDB_SUCCESS);
}

static void make_key(char *out, const char *prefix, const dml_object_id *id) {
  size_t len = strlen(prefix);
  memcpy(out, prefix, len);
  OK(dml_object_id_format(id, out + len, NULL));
}

/* Corruption unavailable from public writes: missing, wrong ID, wrong type,
 * malformed encoding, namespace/key errors, and unsound refs. */
static void damage(const char *path, const fixture *ids) {
  dml_buffer record = {0};
  const dml_datum_input other = {.kind = DML_DATUM_I64, .value.i64 = 11};
  OK(dml_datum_encode(&other, &record, NULL));
  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &dbi) == MDB_SUCCESS);
  char key[64];
  make_key(key, "objects/datums/", &ids->leaf);
  MDB_val dead_key = {strlen(key), key};
  CHECK(mdb_del(txn, dbi, &dead_key, NULL) == MDB_SUCCESS);
  make_key(key, "objects/datums/", &ids->detached[0].id);
  raw_put(txn, dbi, key, (dml_bytes){record.data, record.len});
  make_key(key, "objects/commits/", &ids->loose.id);
  raw_put(txn, dbi, key, (dml_bytes){record.data, record.len});
  dml_object_id missing = {0};
  record.data[0] ^= 1;
  make_key(key, "objects/datums/", &missing);
  raw_put(txn, dbi, key, (dml_bytes){record.data, record.len});
  raw_put(txn, dbi, "objects/datums/not-an-id", bytes("irrelevant"));
  raw_put(txn, dbi, "unknown/key", bytes("irrelevant"));
  raw_put(txn, dbi, "refs/heads/bad/name", (dml_bytes){ids->detached[4].id.bytes, DML_OBJECT_ID_SIZE});
  raw_put(txn, dbi, "refs/heads/short", bytes("short"));
  raw_put(txn, dbi, "refs/heads/dangling", (dml_bytes){missing.bytes, DML_OBJECT_ID_SIZE});
  raw_put(txn, dbi, "refs/heads/wrong-kind", (dml_bytes){ids->loose.id.bytes, DML_OBJECT_ID_SIZE});
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS);
  mdb_env_close(env);
  dml_buffer_free(&record);
}

static void inspect_damaged(const char *path, const fixture *ids) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  expected_visits visits = {&ids->loose, 1, 0};
  dml_repo_integrity report;
  dml_error error;
  allocation_count = 0;
  OK(dml_txn_check_integrity(txn, &report, visit, &visits, &error));
  const size_t successful_count = allocation_count;
  CHECK(error.code == DML_OK);
  expect_report(report, (dml_repo_integrity){.refs = 6, .broken_refs = 4,
                                            .invalid_entries = 2, .invalid_objects = 3,
                                            .reachable_objects = ROOTED_COUNT - 1,
                                            .broken_reachable_edges = 2, .broken_unreachable_edges = 1,
                                            .intact_unreachable_objects = 1, .broken_unreachable_objects = 4});
  CHECK(visits.seen == 1);

  /* Fail every checker-owned heap allocation (index growth, ID hash, stack). */
  CHECK(successful_count > ROOTED_COUNT);
  for (size_t fail = 1; fail <= successful_count; fail++) {
    allocation_limit = fail;
    allocation_count = 0;
    visits.seen = 0;
    report = sentinel;
    CHECK(dml_txn_check_integrity(txn, &report, visit, &visits, &error) == DML_OUT_OF_MEMORY);
    CHECK(error.code == DML_OUT_OF_MEMORY && error.detail[0] != '\0');
    CHECK(visits.seen == 0);
    expect_report(report, sentinel);
  }
  allocation_limit = 0;
  dml_buffer record = {0};
  OK(dml_txn_get_datum(txn, &ids->loose.id, &record, NULL));
  dml_buffer_free(&record);
  dml_txn_abort(&txn);
  OK(dml_repo_close(&repo, NULL));
}

static dml_buffer read_data_file(const char *path) {
  char file_path[4096];
  int len = snprintf(file_path, sizeof(file_path), "%s/data.mdb", path);
  CHECK(len > 0 && (size_t)len < sizeof(file_path));
  FILE *file = fopen(file_path, "rb");
  CHECK(file != NULL);
  CHECK(fseek(file, 0, SEEK_END) == 0);
  long size = ftell(file);
  CHECK(size > 0 && fseek(file, 0, SEEK_SET) == 0);
  dml_buffer data = {malloc((size_t)size), (size_t)size};
  CHECK(data.data != NULL);
  CHECK(fread(data.data, 1, data.len, file) == data.len);
  CHECK(fclose(file) == 0);
  return data;
}

static void expect_unchanged(const char *path, dml_buffer before) {
  dml_buffer after = read_data_file(path);
  CHECK(before.len == after.len && memcmp(before.data, after.data, before.len) == 0);
  dml_buffer_free(&before);
  dml_buffer_free(&after);
}

static void check_collection(const char *path, const fixture *ids) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error error = {0};
  size_t removed = SIZE_MAX;
  OK(dml_repo_open(path, NULL, &repo, NULL));
  CHECK(dml_txn_collect_garbage(NULL, &removed, &error) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_INVALID_STATE);
  CHECK(removed == SIZE_MAX);
  OK(dml_txn_check_integrity(txn, &(dml_repo_integrity){0}, NULL, NULL, NULL));
  dml_txn_abort(&txn);

  dml_buffer before = read_data_file(path);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_collect_garbage(txn, NULL, &error) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_INVALID_STATE);
  CHECK(removed == SIZE_MAX);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);

  /* Measure and then fail each allocation in the mark phase, before any deletes. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  allocation_count = 0;
  OK(dml_txn_collect_garbage(txn, &removed, &error));
  const size_t scan_allocations = allocation_count;
  CHECK(scan_allocations > ROOTED_COUNT && removed == 6 && error.code == DML_OK);
  dml_txn_abort(&txn);
  for (size_t fail = 1; fail <= scan_allocations; fail++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    allocation_limit = fail;
    allocation_count = delete_count = 0;
    removed = SIZE_MAX;
    CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_OUT_OF_MEMORY);
    CHECK(error.code == DML_OUT_OF_MEMORY && removed == SIZE_MAX && delete_count == 0);
    allocation_limit = 0;
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);
  }

  /* Fail after a successful delete and reject commit of the entire batch. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  (void)put_number(txn, 13);
  delete_limit = 2;
  delete_count = 0;
  CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_MAP_FULL);
  CHECK(error.native_code == MDB_MAP_FULL && removed == SIZE_MAX && delete_count == 2);
  delete_limit = 0;
  CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);
  expect_unchanged(path, before);

  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_object_id early = put_number(txn, 13);
  OK(dml_txn_collect_garbage(txn, &removed, &error));
  CHECK(removed == 7);
  dml_buffer record = {0};
  CHECK(dml_txn_get_datum(txn, &early, &record, NULL) == DML_NOT_FOUND);
  OK(dml_txn_collect_garbage(txn, &removed, &error));
  CHECK(removed == 0);
  dml_object_id late = put_number(txn, 15);
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));

  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  dml_repo_integrity report;
  OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  expect_report(report, (dml_repo_integrity){.refs = 2, .reachable_objects = ROOTED_COUNT,
                                            .intact_unreachable_objects = 1});
  CHECK(dml_txn_get_datum(txn, &ids->loose.id, &record, NULL) == DML_NOT_FOUND);
  OK(dml_txn_get_datum(txn, &ids->leaf, &record, NULL));
  dml_buffer_free(&record);
  OK(dml_txn_get_datum(txn, &late, &record, NULL));
  dml_buffer_free(&record);
  dml_txn_abort(&txn);
  OK(dml_repo_close(&repo, NULL));
}

static void expect_collection_blocked(const char *path, const dml_object_id *pin) {
  dml_buffer before = read_data_file(path);
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error error = {0};
  size_t removed = SIZE_MAX;
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  /* An earlier successful ref edit must also roll back when collection fails. */
  if (pin != NULL) OK(dml_txn_ref_create(txn, bytes("temporary-pin"), pin, NULL));
  delete_count = 0;
  CHECK(dml_txn_collect_garbage(txn, &removed, &error) == DML_INTEGRITY_ERROR);
  CHECK(error.code == DML_INTEGRITY_ERROR && removed == SIZE_MAX && delete_count == 0);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);
  OK(dml_repo_close(&repo, NULL));
  expect_unchanged(path, before);
}

static void check_broken_ref_release(const char *path, const fixture *ids) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_ref_delete_expected(txn, bytes("short"), &ids->staged, NULL) == DML_INTEGRITY_ERROR);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_object_id missing = {0};
  OK(dml_txn_ref_delete_expected(txn, bytes("dangling"), &missing, NULL));
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  dml_repo_integrity report;
  OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  CHECK(report.refs == 5 && report.broken_refs == 3);
  dml_txn_abort(&txn);
  OK(dml_repo_close(&repo, NULL));
}

typedef enum {
  BAD_ENTRY,
  BAD_OBJECT,
  BAD_REF,
  REACHABLE_EDGE,
  DETACHED_EDGE,
  BAD_FLAGS,
} damage_kind;

static void check_single_damage(const char *path, damage_kind kind) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  dml_object_id rooted = {0}, detached = {0}, loose = {0}, commit = {0};
  if (kind != BAD_FLAGS) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    rooted = put_number(txn, 1);
    dml_object_id node = put_node(txn, DML_NODE_LITERAL, rooted);
    dml_tree_entry entry = {bytes("input"), put_dag(txn, node, NULL, 0)};
    commit = put_commit(txn, put_tree(txn, &entry, 1), NULL);
    OK(dml_txn_ref_create(txn, bytes("main"), &commit, NULL));
    detached = put_number(txn, 2);
    (void)put_node(txn, DML_NODE_LITERAL, detached);
    loose = put_number(txn, 3);
    OK(dml_txn_commit(&txn, NULL));
  }
  OK(dml_repo_close(&repo, NULL));

  MDB_env *env = NULL;
  MDB_txn *raw = NULL;
  MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &raw) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(raw, NULL, kind == BAD_FLAGS ? MDB_REVERSEKEY : 0, &dbi) == MDB_SUCCESS);
  char key[64];
  switch (kind) {
    case BAD_ENTRY:
      raw_put(raw, dbi, "unknown/key", bytes("irrelevant"));
      break;
    case BAD_OBJECT:
      make_key(key, "objects/datums/", &loose);
      raw_put(raw, dbi, key, bytes("invalid encoding"));
      break;
    case BAD_REF: {
      dml_object_id missing = {0};
      raw_put(raw, dbi, "refs/heads/dangling", (dml_bytes){missing.bytes, sizeof(missing.bytes)});
      break;
    }
    case REACHABLE_EDGE:
    case DETACHED_EDGE:
      make_key(key, "objects/datums/", kind == REACHABLE_EDGE ? &rooted : &detached);
      CHECK(mdb_del(raw, dbi, &(MDB_val){strlen(key), key}, NULL) == MDB_SUCCESS);
      break;
    case BAD_FLAGS:
      break;
  }
  CHECK(mdb_txn_commit(raw) == MDB_SUCCESS);
  mdb_env_close(env);
  expect_collection_blocked(path, kind == DETACHED_EDGE ? &commit : NULL);
}

typedef struct {
  char remote[16][DML_NAME_MAX_SIZE + 1];
  char name[16][DML_NAME_MAX_SIZE + 1];
  dml_object_id id[16];
  size_t count;
  dml_status stop;
  int allocate;
} ref_visits;

static dml_status visit_tracking_ref(void *context, dml_bytes remote, dml_bytes name,
                                      const dml_object_id *id, dml_error *error) {
  ref_visits *visits = context;
  if (visits->allocate) {
    void *copy = dml_check_fault_malloc(1);
    if (copy == NULL) {
      if (error != NULL) *error = (dml_error){.code = DML_OUT_OF_MEMORY, .native_code = 123,
                                             .detail = "visitor allocation failed"};
      return DML_OUT_OF_MEMORY;
    }
    free(copy);
  }
  CHECK(visits->count < 16);
  size_t index = visits->count++;
  if (remote.len != 0) memcpy(visits->remote[index], remote.data, remote.len);
  visits->remote[index][remote.len] = '\0';
  memcpy(visits->name[index], name.data, name.len);
  visits->name[index][name.len] = '\0';
  visits->id[index] = *id;
  if (visits->stop != DML_OK && error != NULL) {
    *error = (dml_error){.code = visits->stop, .native_code = 321, .detail = "visitor stopped"};
  }
  return visits->stop;
}

static dml_status visit_ref(void *context, dml_bytes name, const dml_object_id *id, dml_error *error) {
  return visit_tracking_ref(context, (dml_bytes){0}, name, id, error);
}

static dml_status visit_remote(void *context, dml_bytes name, dml_bytes backend,
                                dml_bytes target, dml_error *error);

static dml_status visit_receipt_metadata(void *context, dml_bytes id, dml_bytes value, dml_error *error) {
  (void)context; (void)id; (void)value; (void)error;
  CHECK(0); /* Unsupported flags MUST reject before callbacks. */
  return DML_OK;
}

static void check_bad_flags_listing(const char *path) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  ref_visits visits = {0};
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_ref_list(txn, visit_ref, &visits, NULL) == DML_INTEGRITY_ERROR);
  CHECK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, NULL) == DML_INTEGRITY_ERROR);
  CHECK(dml_txn_remote_list(txn, visit_remote, NULL, NULL) == DML_INTEGRITY_ERROR);
  CHECK(dml_txn_push_receipt_list(txn, visit_receipt_metadata, NULL, NULL) == DML_INTEGRITY_ERROR);
  dml_buffer receipt = {0};
  CHECK(dml_txn_push_receipt_get(txn, bytes("op"), &receipt, NULL) == DML_INTEGRITY_ERROR);
  CHECK(receipt.data == NULL && receipt.len == 0 && visits.count == 0);
  OK(dml_txn_commit(&txn, NULL));
  dml_object_id target = {{0}}; uint8_t digest[32] = {0}; dml_buffer expected = {0};
  dml_ref_update update = {DML_REF_HEAD, bytes("a"), DML_REF_PUT, NULL, &target};
  OK(dml_push_receipt_encode(&update, 1, (dml_bytes){digest, 32}, 0, &expected, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_push_receipt_delete_expected(txn, bytes("op"), (dml_bytes){expected.data, expected.len}, NULL) == DML_INTEGRITY_ERROR);
  dml_buffer_free(&expected);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  OK(dml_repo_close(&repo, NULL));
}

static void change_raw_ref(const char *path, const char *key, const dml_bytes *value) {
  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &dbi) == MDB_SUCCESS);
  if (value != NULL) raw_put(txn, dbi, key, *value);
  else CHECK(mdb_del(txn, dbi, &(MDB_val){strlen(key), (void *)key}, NULL) == MDB_SUCCESS);
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS);
  mdb_env_close(env);
}

static void check_ref_inspection(const char *path) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error error = {0};
  ref_visits visits = {0};
  dml_bytes origin = bytes("origin"), absent = bytes("absent"), invalid = bytes("bad/remote");
  dml_object_id a, b, actual;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_ref_list(NULL, visit_ref, &visits, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_ref_list(txn, NULL, &visits, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_ref_list(txn, NULL, NULL, &visits, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_ref_list(txn, visit_ref, &visits, NULL));
  OK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 0);
  a = put_commit(txn, put_tree(txn, NULL, 0), NULL);
  b = put_commit(txn, put_tree(txn, NULL, 0), &a);
  OK(dml_txn_ref_create(txn, bytes("z"), &a, NULL));
  OK(dml_txn_ref_create(txn, bytes("a"), &a, NULL));
  OK(dml_txn_ref_create(txn, bytes("main"), &a, NULL));
  OK(dml_txn_ref_list(txn, visit_ref, &visits, NULL));
  CHECK(visits.count == 3 && strcmp(visits.name[0], "a") == 0 &&
        strcmp(visits.name[1], "main") == 0 && strcmp(visits.name[2], "z") == 0);
  OK(dml_txn_commit(&txn, NULL));
  char *wire = example_scratch(path), *scratch = wire == NULL ? NULL : example_scratch(wire);
  CHECK(wire != NULL && scratch != NULL);
  OK(example_export_stream(repo, &b, wire, NULL));
  OK(dml_repo_import_file_tracking(repo, wire, scratch, origin, bytes("z"), NULL, &actual, NULL));
  OK(dml_repo_import_file_tracking(repo, wire, scratch, origin, bytes("a"), NULL, &actual, NULL));
  OK(dml_repo_import_file_tracking(repo, wire, scratch, bytes("origin2"), bytes("a"), NULL, &actual, NULL));
  CHECK(remove(wire) == 0); free(wire); free(scratch);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 3 && strcmp(visits.remote[0], "origin") == 0 &&
        strcmp(visits.name[0], "a") == 0 && strcmp(visits.name[1], "z") == 0 &&
        strcmp(visits.remote[2], "origin2") == 0);
  CHECK(memcmp(visits.id[0].bytes, b.bytes, sizeof(b.bytes)) == 0);
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, &origin, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 2);
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, &absent, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 0);
  CHECK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("a"), &b, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&txn);

  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_ref_update(txn, bytes("main"), &b, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("a"), &b, NULL));
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, &origin, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 1 && strcmp(visits.name[0], "z") == 0);
  dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, &origin, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 2);
  CHECK(dml_txn_tracking_ref_list(txn, &invalid, visit_tracking_ref, &visits, NULL) == DML_INVALID_ARGUMENT);
  visits = (ref_visits){.stop = DML_INVALID_STATE};
  CHECK(dml_txn_ref_list(txn, visit_ref, &visits, &error) == DML_INVALID_STATE);
  CHECK(visits.count == 1 && error.native_code == 321 && strcmp(error.detail, "visitor stopped") == 0);
  visits = (ref_visits){.stop = DML_NOT_FOUND};
  CHECK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, &error) == DML_NOT_FOUND);
  CHECK(visits.count == 1 && error.native_code == 321);
  visits = (ref_visits){.allocate = 1};
  allocation_count = 0; allocation_limit = 1;
  CHECK(dml_txn_ref_list(txn, visit_ref, &visits, &error) == DML_OUT_OF_MEMORY);
  CHECK(visits.count == 0 && error.native_code == 123 && strcmp(error.detail, "visitor allocation failed") == 0);
  allocation_limit = 0;
  visits = (ref_visits){0};
  cursor_open_error = MDB_READERS_FULL;
  CHECK(dml_txn_ref_list(txn, visit_ref, &visits, &error) == DML_STORAGE_ERROR);
  CHECK(error.native_code == MDB_READERS_FULL && visits.count == 0);
  cursor_open_error = 0;
  for (size_t fail = 1; fail <= 4; fail++) {
    visits = (ref_visits){0};
    cursor_get_count = 0; cursor_get_limit = fail;
    CHECK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, &error) == DML_STORAGE_ERROR);
    CHECK(error.native_code == MDB_BAD_TXN && visits.count == fail - 1);
  }
  cursor_get_limit = 0;
  OK(dml_txn_ref_create(txn, bytes("survives-reads"), &a, NULL));
  OK(dml_txn_commit(&txn, NULL)); /* Every listing failure above is nonpoisoning. */

  for (int failure = 0; failure < 5; failure++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_ref_update(txn, bytes("main"), &b, NULL));
    dml_status status = dml_txn_tracking_ref_delete_expected(txn,
      failure == 2 ? invalid : origin, failure == 3 ? invalid : bytes(failure == 1 ? "absent" : "a"),
      failure == 4 ? NULL : failure == 0 ? &a : &b, NULL);
    CHECK(status == (failure == 0 ? DML_INVALID_STATE : failure == 1 ? DML_NOT_FOUND : DML_INVALID_ARGUMENT));
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE && txn == NULL);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_ref_get(txn, bytes("main"), &actual, NULL));
  CHECK(memcmp(actual.bytes, a.bytes, sizeof(a.bytes)) == 0);
  delete_count = 0; delete_limit = 1;
  CHECK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("a"), &b, &error) == DML_MAP_FULL);
  delete_limit = 0;
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("a"), &b, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("z"), &b, NULL));
  size_t removed;
  OK(dml_txn_collect_garbage(txn, &removed, NULL));
  CHECK(removed == 0); /* origin2 still retains fetched child history. */
  OK(dml_txn_tracking_ref_delete_expected(txn, bytes("origin2"), bytes("a"), &b, NULL));
  OK(dml_txn_collect_garbage(txn, &removed, NULL));
  CHECK(removed == 1);
  OK(dml_txn_ref_get(txn, bytes("main"), &actual, NULL));
  CHECK(memcmp(actual.bytes, a.bytes, sizeof(a.bytes)) == 0);
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));

  /* Raw dangling rows remain inspectable/removable without loading targets. */
  dml_object_id missing = {0};
  dml_bytes raw_id = {missing.bytes, sizeof(missing.bytes)};
  change_raw_ref(path, "refs/heads/dangling", &raw_id);
  change_raw_ref(path, "refs/remotes/origin/heads/dangling", &raw_id);
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  visits = (ref_visits){0};
  OK(dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, NULL));
  CHECK(visits.count == 1 && strcmp(visits.name[0], "dangling") == 0 &&
        memcmp(visits.id[0].bytes, missing.bytes, sizeof(missing.bytes)) == 0);
  visits = (ref_visits){0};
  OK(dml_txn_ref_list(txn, visit_ref, &visits, NULL));
  CHECK(visits.count == 5 && strcmp(visits.name[1], "dangling") == 0);
  OK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("dangling"), &missing, NULL));
  OK(dml_txn_ref_delete_expected(txn, bytes("dangling"), &missing, NULL));
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));

  const char *bad_keys[] = {"refs/heads/", "refs/heads/bad/name", "refs/heads/bad\xff",
    "refs/heads/short", "refs/remotes/", "refs/remotes/origin", "refs/remotes//name",
    "refs/remotes/origin/", "refs/remotes/origin/bad/name", "refs/remotes/origin/heads/short"};
  for (size_t i = 0; i < sizeof(bad_keys) / sizeof(*bad_keys); i++) {
    int tracking = i >= 4;
    dml_bytes bad_value = (i == 3 || i == 9) ? bytes("short") : raw_id;
    change_raw_ref(path, bad_keys[i], &bad_value);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    visits = (ref_visits){0};
    CHECK((tracking ? dml_txn_tracking_ref_list(txn, NULL, visit_tracking_ref, &visits, &error)
                    : dml_txn_ref_list(txn, visit_ref, &visits, &error)) == DML_INTEGRITY_ERROR);
    CHECK(error.code == DML_INTEGRITY_ERROR);
    OK(dml_txn_commit(&txn, NULL));
    if (i == 9) {
      OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
      CHECK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("short"), &missing, NULL) == DML_INTEGRITY_ERROR);
      CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    }
    OK(dml_repo_close(&repo, NULL));
    change_raw_ref(path, bad_keys[i], NULL);
  }
}

typedef struct {
  char names[8][DML_NAME_MAX_SIZE + 1];
  size_t count;
  dml_status stop;
  bool allocate;
} remote_visits;

static dml_status visit_remote(void *context, dml_bytes name, dml_bytes backend,
                                dml_bytes target, dml_error *error) {
  remote_visits *visits = context;
  CHECK(backend.len > 0 && target.len > 0);
  if (visits->allocate) {
    void *copy = dml_check_fault_malloc(1);
    if (copy == NULL) {
      if (error != NULL) *error = (dml_error){.code = DML_OUT_OF_MEMORY, .native_code = 123,
                                             .detail = "remote visitor allocation failed"};
      return DML_OUT_OF_MEMORY;
    }
    free(copy);
  }
  CHECK(visits->count < 8 && name.len <= DML_NAME_MAX_SIZE);
  memcpy(visits->names[visits->count], name.data, name.len);
  visits->names[visits->count++][name.len] = '\0';
  if (visits->stop != DML_OK && error != NULL) {
    *error = (dml_error){.code = visits->stop, .native_code = 321, .detail = "remote visitor stopped"};
  }
  return visits->stop;
}

static void remote_empty(dml_buffer backend, dml_buffer target) {
  CHECK(backend.data == NULL && backend.len == 0 && target.data == NULL && target.len == 0);
}

static void check_remotes(const char *path) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error error = {0};
  dml_bytes origin = bytes("origin"), backend = bytes("filesystem"), target = bytes("{\"path\":\"e\xcc\x81\"}");
  dml_buffer b = {0}, t = {0};
  remote_visits visits = {0};
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  CHECK(dml_txn_remote_create(NULL, origin, backend, target, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_remote_delete_expected(NULL, origin, backend, target, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_remote_get(NULL, origin, &b, &t, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_remote_list(NULL, visit_remote, &visits, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_remote_create(txn, origin, backend, target, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_remote_delete_expected(txn, origin, backend, target, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_remote_list(txn, NULL, &visits, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_remote_list(txn, visit_remote, &visits, NULL));
  CHECK(visits.count == 0);
  CHECK(dml_txn_remote_get(txn, origin, &b, &t, NULL) == DML_NOT_FOUND);
  remote_empty(b, t);
  OK(dml_txn_remote_create(txn, bytes("z"), backend, target, NULL));
  OK(dml_txn_remote_create(txn, origin, backend, target, NULL));
  OK(dml_txn_remote_create(txn, bytes("origin2"), backend, target, NULL));
  visits = (remote_visits){0};
  OK(dml_txn_remote_list(txn, visit_remote, &visits, NULL));
  CHECK(visits.count == 3 && strcmp(visits.names[0], "origin") == 0 &&
        strcmp(visits.names[1], "origin2") == 0 && strcmp(visits.names[2], "z") == 0);
  CHECK(dml_txn_remote_get(txn, origin, NULL, &t, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_remote_get(txn, origin, &b, NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_remote_get(txn, origin, &b, &b, NULL) == DML_INVALID_ARGUMENT);
  dml_buffer nonempty = {(uint8_t *)"sentinel", 8};
  CHECK(dml_txn_remote_get(txn, origin, &nonempty, &t, NULL) == DML_INVALID_ARGUMENT);
  CHECK(nonempty.len == 8 && memcmp(nonempty.data, "sentinel", 8) == 0);
  CHECK(dml_txn_remote_get(txn, origin, &b, &nonempty, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_remote_get(txn, bytes("bad/name"), &b, &t, NULL) == DML_INVALID_ARGUMENT);
  for (size_t fail = 1; fail <= 2; fail++) {
    allocation_count = 0; allocation_limit = fail;
    CHECK(dml_txn_remote_get(txn, origin, &b, &t, NULL) == DML_OUT_OF_MEMORY);
    remote_empty(b, t);
  }
  allocation_limit = 0;
  visits = (remote_visits){.stop = DML_NOT_FOUND};
  CHECK(dml_txn_remote_list(txn, visit_remote, &visits, &error) == DML_NOT_FOUND);
  CHECK(visits.count == 1 && error.native_code == 321 && strcmp(error.detail, "remote visitor stopped") == 0);
  visits = (remote_visits){.allocate = true};
  allocation_count = 0; allocation_limit = 1;
  CHECK(dml_txn_remote_list(txn, visit_remote, &visits, &error) == DML_OUT_OF_MEMORY);
  CHECK(visits.count == 0 && error.native_code == 123);
  allocation_limit = 0;
  cursor_open_error = MDB_READERS_FULL;
  CHECK(dml_txn_remote_list(txn, visit_remote, &visits, &error) == DML_STORAGE_ERROR);
  CHECK(error.native_code == MDB_READERS_FULL);
  cursor_open_error = 0;
  for (size_t fail = 1; fail <= 4; fail++) {
    visits = (remote_visits){0};
    cursor_get_count = 0; cursor_get_limit = fail;
    CHECK(dml_txn_remote_list(txn, visit_remote, &visits, &error) == DML_STORAGE_ERROR);
    CHECK(error.native_code == MDB_BAD_TXN && visits.count == fail - 1);
  }
  cursor_get_limit = 0;
  OK(dml_txn_remote_get(txn, origin, &b, &t, NULL));
  CHECK(b.len == backend.len && memcmp(b.data, backend.data, b.len) == 0);
  CHECK(t.len == target.len && memcmp(t.data, target.data, t.len) == 0); /* No normalization. */
  OK(dml_txn_commit(&txn, NULL)); /* All read failures above are nonpoisoning. */
  OK(dml_repo_close(&repo, NULL));
  CHECK(t.len == target.len && memcmp(t.data, target.data, t.len) == 0); /* Owned copies. */
  dml_buffer_free(&b); dml_buffer_free(&t);

  /* Public boundary sizes, UTF-8 and failed writes roll back earlier mutations. */
  uint8_t long_name[DML_NAME_MAX_SIZE + 1], long_target[DML_REMOTE_TARGET_MAX_SIZE + 1];
  memset(long_name, 'a', sizeof(long_name)); memset(long_target, 't', sizeof(long_target));
  dml_bytes max_name = {long_name, DML_NAME_MAX_SIZE}, max_target = {long_target, DML_REMOTE_TARGET_MAX_SIZE};
  OK(dml_repo_open(path, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_create(txn, max_name, max_name, max_target, NULL));
  OK(dml_txn_remote_get(txn, max_name, &b, &t, NULL));
  CHECK(b.len == DML_NAME_MAX_SIZE && t.len == DML_REMOTE_TARGET_MAX_SIZE);
  dml_buffer_free(&b); dml_buffer_free(&t);
  OK(dml_txn_remote_delete_expected(txn, max_name, max_name, max_target, NULL));
  OK(dml_txn_commit(&txn, NULL));
  const dml_bytes bad_targets[] = {{0}, {(const uint8_t *)"", 0}, {(const uint8_t *)"a\0b", 3},
    {(const uint8_t *)"\xc0\xaf", 2}, {(const uint8_t *)"\xed\xa0\x80", 3},
    {(const uint8_t *)"\xf4\x90\x80\x80", 4}, {long_target, sizeof(long_target)}};
  for (size_t fail = 0; fail < sizeof(bad_targets) / sizeof(*bad_targets) + 7; fail++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_remote_create(txn, bytes("rolled-back"), backend, target, NULL));
    dml_status status;
    if (fail < sizeof(bad_targets) / sizeof(*bad_targets)) {
      status = dml_txn_remote_create(txn, bytes("invalid"), backend, bad_targets[fail], NULL);
      CHECK(status == ((fail >= 3 && fail <= 5) ? DML_INVALID_UTF8 : DML_INVALID_ARGUMENT));
    } else {
      size_t which = fail - sizeof(bad_targets) / sizeof(*bad_targets);
      if (which == 0) status = dml_txn_remote_create(txn, origin, backend, target, NULL);
      else if (which == 1) status = dml_txn_remote_delete_expected(txn, bytes("missing"), backend, target, NULL);
      else if (which == 2) status = dml_txn_remote_delete_expected(txn, origin, bytes("ssh"), target, NULL);
      else if (which == 3) status = dml_txn_remote_delete_expected(txn, origin, backend, bytes("different"), NULL);
      else if (which == 4) status = dml_txn_remote_create(txn, bytes("bad/name"), backend, target, NULL);
      else if (which == 5) status = dml_txn_remote_create(txn, bytes("valid"), (dml_bytes){long_name, sizeof(long_name)}, target, NULL);
      else status = dml_txn_remote_delete_expected(txn, origin, backend, bad_targets[3], NULL);
      CHECK(status == (which == 1 ? DML_NOT_FOUND : which == 4 || which == 5 ? DML_INVALID_ARGUMENT :
                       which == 6 ? DML_INVALID_UTF8 : DML_INVALID_STATE));
    }
    CHECK(dml_txn_remote_create(txn, bytes("poisoned"), backend, target, NULL) == DML_INVALID_STATE);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  }
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_remote_get(txn, bytes("rolled-back"), &b, &t, NULL) == DML_NOT_FOUND);
  dml_txn_abort(&txn);

  /* Cursor and delete faults poison the batch; successful replacement is atomic. */
  for (int fail = 0; fail < 5; fail++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_remote_create(txn, bytes("rolled-back"), backend, target, NULL));
    if (fail < 2) cursor_open_error = MDB_READERS_FULL;
    else if (fail < 4) { cursor_get_count = 0; cursor_get_limit = 1; }
    else { delete_count = 0; delete_limit = 1; }
    dml_status status = fail == 0 || fail == 2
      ? dml_txn_remote_create(txn, bytes("new"), backend, target, NULL)
      : dml_txn_remote_delete_expected(txn, origin, backend, target, NULL);
    CHECK(status == (fail == 4 ? DML_MAP_FULL : DML_STORAGE_ERROR));
    cursor_open_error = 0; cursor_get_limit = 0; delete_limit = 0;
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  (void)put_number(txn, 197);
  size_t removed = 99;
  OK(dml_txn_collect_garbage(txn, &removed, NULL));
  CHECK(removed == 1); /* Metadata retains no objects and survives GC. */
  OK(dml_txn_remote_delete_expected(txn, origin, backend, target, NULL));
  OK(dml_txn_remote_create(txn, origin, bytes("ssh"), bytes("new-target"), NULL));
  dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_get(txn, origin, &b, &t, NULL));
  CHECK(b.len == backend.len && memcmp(b.data, backend.data, b.len) == 0);
  dml_buffer_free(&b); dml_buffer_free(&t);
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));

  /* Any exact-namespace row blocks create/delete, not adjacent origin2. */
  const char *tracking_keys[] = {"refs/remotes/origin/", "refs/remotes/origin/bad/name",
                                  "refs/remotes/origin/heads/dangling"};
  dml_object_id missing = {0};
  for (size_t i = 0; i < sizeof(tracking_keys) / sizeof(*tracking_keys); i++) {
    dml_bytes raw_target = i == 2 ? (dml_bytes){missing.bytes, sizeof(missing.bytes)} : bytes("bad");
    change_raw_ref(path, tracking_keys[i], &raw_target);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    CHECK(dml_txn_remote_delete_expected(txn, origin, backend, target, NULL) == DML_INVALID_STATE);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_remote_delete_expected(txn, bytes("origin2"), backend, target, NULL));
    OK(dml_txn_remote_create(txn, bytes("origin2"), backend, target, NULL));
    if (i == 2) { /* Explicitly pruning a dangling row enables replacement. */
      OK(dml_txn_tracking_ref_delete_expected(txn, origin, bytes("dangling"), &missing, NULL));
      OK(dml_txn_remote_delete_expected(txn, origin, backend, target, NULL));
      OK(dml_txn_remote_create(txn, origin, backend, target, NULL));
    }
    dml_txn_abort(&txn);
    OK(dml_repo_close(&repo, NULL));
    change_raw_ref(path, "meta/remotes/origin", NULL);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    CHECK(dml_txn_remote_create(txn, origin, backend, target, NULL) == DML_INVALID_STATE);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    OK(dml_repo_close(&repo, NULL));
    change_raw_ref(path, tracking_keys[i], NULL);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_remote_create(txn, origin, backend, target, NULL));
    OK(dml_txn_commit(&txn, NULL));
    OK(dml_repo_close(&repo, NULL));
  }

}

static void check_remote_map_full(const char *path) {
  /* Exercise the actual native create MAP_FULL path, not a mocked put. */
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  uint8_t data[DML_REMOTE_TARGET_MAX_SIZE];
  memset(data, 'x', sizeof(data));
  dml_bytes target = {data, sizeof(data)};
  OK(dml_repo_open(path, &(dml_repo_options){.create = true, .map_size = 1048576}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  bool full = false;
  for (size_t i = 0; i < 1024; i++) {
    char label[32];
    (void)snprintf(label, sizeof(label), "fill-%zu", i);
    dml_status status = dml_txn_remote_create(txn, bytes(label), bytes("plugin"), target, NULL);
    if (status == DML_MAP_FULL) { full = true; break; }
    CHECK(status == DML_OK);
  }
  CHECK(full && dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  dml_buffer b = {0}, t = {0};
  CHECK(dml_txn_remote_get(txn, bytes("fill-0"), &b, &t, NULL) == DML_NOT_FOUND);
  dml_txn_abort(&txn);
  OK(dml_repo_close(&repo, NULL));
}

static void check_remote_damage(const char *path) {
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_bytes name = bytes("origin"), backend = bytes("x"), target = bytes("y");
  dml_buffer b = {0}, t = {0};
  static const uint8_t valid[] = {'D', 'M', 'L', 'R', 1, 1, 1, 0, 'x', 'y'};
  uint8_t data[8 + DML_NAME_MAX_SIZE + DML_REMOTE_TARGET_MAX_SIZE + 1];
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_create(txn, name, backend, target, NULL));
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_repo_close(&repo, NULL));
  /* Verify persisted bytes directly, independent of the remote reader. */
  MDB_env *env = NULL; MDB_txn *raw = NULL; MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &raw) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(raw, NULL, 0, &dbi) == MDB_SUCCESS);
  MDB_val key = {strlen("meta/remotes/origin"), "meta/remotes/origin"}, value;
  CHECK(mdb_get(raw, dbi, &key, &value) == MDB_SUCCESS);
  CHECK(value.mv_size == sizeof(valid) && memcmp(value.mv_data, valid, sizeof(valid)) == 0);
  mdb_txn_abort(raw); mdb_env_close(env);
  for (size_t bad = 0; bad < 19; bad++) {
    memcpy(data, valid, sizeof(valid));
    size_t len = sizeof(valid);
    const char *stored_key = "meta/remotes/origin";
    switch (bad) {
      case 0: len = 0; break;
      case 1: len = 7; break;
      case 2: data[0] = 'X'; break;
      case 3: data[4] = 2; break;
      case 4: data[5] = 0; break;
      case 5: data[5] = 129; memset(data + 8, 'x', 130); len = 138; break;
      case 6: data[8] = '/'; break;
      case 7: data[8] = 0xff; break;
      case 8: data[6] = 0; len = 9; break;
      case 9: data[6] = 1; data[7] = 16; memset(data + 9, 'y', 4097); len = 4106; break;
      case 10: data[9] = 0; break;
      case 11: data[9] = 0xff; break;
      case 12: len = 9; break;
      case 13: data[10] = 'z'; len = 11; break;
      case 14: stored_key = "meta/remotes/"; break;
      case 15: stored_key = "meta/remotes/bad/name"; break;
      case 16: stored_key = "meta/remotes/bad\xff"; break;
      case 17: data[6] = 2; data[9] = 0xc0; data[10] = 0xaf; len = 11; break;
      case 18: data[6] = 3; data[9] = 0xed; data[10] = 0xa0; data[11] = 0x80; len = 12; break;
    }
    dml_bytes stored = {data, len};
    change_raw_ref(path, stored_key, &stored);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
    dml_repo_integrity report;
    OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
    expect_report(report, (dml_repo_integrity){.invalid_entries = 1});
    dml_txn_abort(&txn);
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    remote_visits visits = {0};
    CHECK(dml_txn_remote_list(txn, visit_remote, &visits, NULL) == DML_INTEGRITY_ERROR);
    if (bad < 14 || bad > 16) {
      CHECK(dml_txn_remote_get(txn, name, &b, &t, NULL) == DML_INTEGRITY_ERROR);
      remote_empty(b, t);
    }
    OK(dml_txn_commit(&txn, NULL)); /* Damage read errors do not poison. */
    if (bad < 14 || bad > 16) {
      for (int create = 0; create < 2; create++) {
        OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
        CHECK((create ? dml_txn_remote_create(txn, name, backend, target, NULL)
                      : dml_txn_remote_delete_expected(txn, name, backend, target, NULL)) == DML_INTEGRITY_ERROR);
        CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
      }
    }
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    size_t removed = 99;
    CHECK(dml_txn_collect_garbage(txn, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 99);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    OK(dml_repo_close(&repo, NULL));
    change_raw_ref(path, stored_key, NULL);
  }
}

static void check_unsupported_records(const char *path) {
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id datum = put_number(tx, 1), commit = put_commit(tx, put_tree(tx, NULL, 0), NULL);
  OK(dml_txn_ref_create(tx, bytes("main"), &commit, NULL));
  OK(dml_txn_commit(&tx, NULL)); OK(dml_repo_close(&repo, NULL));
  char datum_key[64], commit_key[64];
  make_key(datum_key, "objects/datums/", &datum); make_key(commit_key, "objects/commits/", &commit);
  const uint16_t kinds[] = {0, 7, 8, 9, 10, 11, UINT16_MAX, 8};
  for (size_t i = 0; i < sizeof(kinds) / sizeof(*kinds); i++) {
    /* Both previously recognized and malformed tombstone bodies use the same
     * ordinary unsupported-kind rejection; neither body is interpreted. */
    uint8_t packed[36] = {'D','M','L','1',1,0,0,0,36};
    packed[6] = (uint8_t)kinds[i]; packed[7] = (uint8_t)(kinds[i] >> 8);
    packed[24] = i == 7 ? 255 : 36;
    CHECK(dml_record_validate(packed, sizeof(packed), NULL) == DML_INVALID_KIND);
    dml_object_id out; memset(&out, 0xa5, sizeof(out));
    CHECK(dml_object_id_compute(packed, sizeof(packed), &out, NULL) == DML_INVALID_KIND);
    for (size_t j = 0; j < sizeof(out.bytes); j++) CHECK(out.bytes[j] == 0xa5);
    dml_bytes raw = {packed, sizeof(packed)};
    change_raw_ref(path, datum_key, &raw); change_raw_ref(path, commit_key, &raw);
    OK(dml_repo_open(path, NULL, &repo, NULL));
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    dml_buffer buffer = {0}; dml_error error = {0};
    CHECK(dml_txn_get_datum(tx, &datum, &buffer, &error) == DML_INVALID_KIND);
    CHECK(buffer.data == NULL && buffer.len == 0 && strstr(error.detail, "tombstone") == NULL);
    CHECK(dml_txn_get_object(tx, DML_REC_COMMIT, &commit, &buffer, &error) == DML_INVALID_KIND);
    CHECK(buffer.data == NULL && buffer.len == 0 && strstr(error.detail, "tombstone") == NULL);
    dml_repo_integrity report; OK(dml_txn_check_integrity(tx, &report, NULL, NULL, NULL));
    CHECK(report.invalid_objects == 2 && report.refs == 1 && report.broken_refs == 1 && !report.invalid_entries);
    dml_repo_stats stats; OK(dml_txn_stats(tx, &stats, NULL));
    CHECK(stats.datums == 1 && stats.commits == 1 && stats.heads == 1 && stats.unknown_malformed == 0);
    dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
    expect_collection_blocked(path, NULL);
  }
}

static void subpath(char out[4096], const char *root, const char *name) {
  int len = snprintf(out, 4096, "%s/%s", root, name);
  CHECK(len > 0 && len < 4096);
}

int main(int argc, char **argv) {
  CHECK(argc == 2);
  char path[4096];
  subpath(path, argv[1], "inspect");
  fixture ids = seed(path);
  dml_buffer before = read_data_file(path);
  inspect_clean(path, &ids);
  expect_unchanged(path, before);
  damage(path, &ids);
  before = read_data_file(path);
  inspect_damaged(path, &ids);
  expect_unchanged(path, before);
  check_broken_ref_release(path, &ids);

  subpath(path, argv[1], "collect");
  ids = seed(path);
  check_collection(path, &ids);
  const char *cases[] = {"bad-entry", "bad-object", "bad-ref", "reachable-edge", "detached-edge", "bad-flags"};
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
    subpath(path, argv[1], cases[i]);
    check_single_damage(path, (damage_kind)i);
    if ((damage_kind)i == BAD_FLAGS) check_bad_flags_listing(path);
  }
  subpath(path, argv[1], "ref-inspection");
  check_ref_inspection(path);
  subpath(path, argv[1], "named-remotes");
  check_remotes(path);
  subpath(path, argv[1], "remote-damage");
  check_remote_damage(path);
  subpath(path, argv[1], "remote-map-full");
  check_remote_map_full(path);
  subpath(path, argv[1], "unsupported-records");
  check_unsupported_records(path);
  return EXIT_SUCCESS;
}

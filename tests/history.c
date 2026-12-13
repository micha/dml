#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#ifdef _WIN32
#include <direct.h>
#define directory_remove _rmdir
#else
#include <unistd.h>
#define directory_remove rmdir
#endif

#include "dml/dml.h"
#include "../src/repo_internal.h"

#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define OK(c) REQUIRE((c) == DML_OK)
#define SERVICE(c) REQUIRE((c) == DML_SERVICE_OK)

static size_t allocations, alloc_fail, live_allocations, operations, op_fail, environments, borrows;
static dml_object_id synthetic_id;
static dml_buffer synthetic_record;
static bool synthetic;
static bool force_remove, force_rmdir;
static char owned_index[32768], owned_directory[32768];

void *dml_history_malloc(size_t size) {
  if (++allocations == alloc_fail) return NULL;
  void *p = malloc(size); if (p != NULL) live_allocations++; return p;
}
void *dml_history_calloc(size_t count, size_t size) {
  if (++allocations == alloc_fail) return NULL;
  void *p = calloc(count, size); if (p != NULL) live_allocations++; return p;
}
void dml_history_free(void *p) { if (p != NULL) { REQUIRE(live_allocations > 0); live_allocations--; } free(p); }
static bool fault(void) { return ++operations == op_fail; }
int dml_history_env_create(MDB_env **env) {
  if (fault()) return EIO;
  int code = mdb_env_create(env); if (code == 0) environments++; return code;
}
int dml_history_env_open(MDB_env *env, const char *path, unsigned flags, mdb_mode_t mode) {
  snprintf(owned_index, sizeof(owned_index), "%s", path);
  return fault() ? EIO : mdb_env_open(env, path, flags, mode);
}
void dml_history_env_close(MDB_env *env) { REQUIRE(environments > 0); environments--; mdb_env_close(env); }
int dml_history_set_mapsize(MDB_env *env, size_t size) { return fault() ? EIO : mdb_env_set_mapsize(env, size); }
int dml_history_txn_begin(MDB_env *env, MDB_txn *parent, unsigned flags, MDB_txn **txn) {
  return fault() ? EIO : mdb_txn_begin(env, parent, flags, txn);
}
int dml_history_dbi_open(MDB_txn *txn, const char *name, unsigned flags, MDB_dbi *dbi) {
  return fault() ? EIO : mdb_dbi_open(txn, name, flags, dbi);
}
int dml_history_get(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value) {
  return fault() ? EIO : mdb_get(txn, dbi, key, value);
}
int dml_history_put(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value, unsigned flags) {
  return fault() ? EIO : mdb_put(txn, dbi, key, value, flags);
}
int dml_history_del(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value) {
  return fault() ? EIO : mdb_del(txn, dbi, key, value);
}
int dml_history_commit(MDB_txn *txn) {
  if (fault()) { mdb_txn_abort(txn); return EIO; }
  return mdb_txn_commit(txn);
}
int dml_history_remove(const char *path) {
  if (force_remove || fault()) { force_remove = false; errno = EACCES; return -1; }
  return remove(path);
}
int dml_history_rmdir(const char *path) {
  snprintf(owned_directory, sizeof(owned_directory), "%s", path);
  if (force_rmdir || fault()) { force_rmdir = false; errno = EACCES; return -1; }
  return directory_remove(path);
}
static void repair_cleanup(const dml_service_error *error) {
  if (error->cleanup_native_code == 0) return;
  REQUIRE(error->cleanup_detail[0] != '\0' && owned_directory[0] != '\0');
  /* Only exact owned paths recorded at environment open/directory removal.
   * Prove a refused index deletion really left that artifact. The Python
   * runner separately verifies caller-owned sentinel preservation. */
  if (strstr(error->cleanup_detail, " index") != NULL) {
    FILE *left = fopen(owned_index, "rb"); REQUIRE(left != NULL); REQUIRE(fclose(left) == 0);
  }
  (void)remove(owned_index);
  REQUIRE(directory_remove(owned_directory) == 0);
}
dml_status dml_history_borrow(dml_txn *txn, dml_record_type type, const dml_object_id *id,
    size_t max_size, dml_bytes *out, dml_error *error) {
  borrows++;
  if (synthetic && memcmp(id, &synthetic_id, sizeof(*id)) == 0) {
    REQUIRE(synthetic_record.len <= max_size);
    *out = (dml_bytes){synthetic_record.data, synthetic_record.len};
    return DML_OK;
  }
  return dml_txn_borrow_object(txn, type, id, max_size, out, error);
}

static dml_object_id dag;
static unsigned ordinal;
static dml_object_id put(dml_txn *txn, dml_object_input input) {
  dml_buffer bytes = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &bytes, NULL));
  OK(dml_txn_put_object(txn, input.type, bytes.data, bytes.len, &id, NULL));
  dml_buffer_free(&bytes); return id;
}
static dml_object_id commit(dml_txn *txn, const dml_object_id *parents, size_t count) {
  char name[32]; int len = snprintf(name, sizeof(name), "tree-%u", ++ordinal);
  dml_tree_entry entry = {.name = {(uint8_t *)name, (size_t)len}, .dag = dag};
  dml_object_id tree = put(txn, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  return put(txn, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {parents, count}}});
}
static dml_object_id raw_commit(dml_txn *txn, const dml_object_id *parents, size_t count) {
  dml_object_id tree = {{0}}, id; dml_buffer bytes = {0};
  OK(dml_object_encode(&(dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {tree, {parents, count}}}, &bytes, NULL));
  OK(dml_object_id_compute(bytes.data, bytes.len, &id, NULL));
  OK(dml_txn_store_validated_object(txn, DML_REC_COMMIT, &id,
      (dml_bytes){bytes.data, bytes.len}, NULL));
  dml_buffer_free(&bytes); return id;
}
static dml_history_cursor *open_history(dml_txn *txn, dml_object_id root, bool all, uint64_t limit) {
  dml_history_cursor *cursor = NULL;
  dml_history_options options = {all ? DML_HISTORY_ALL_PARENTS : DML_HISTORY_FIRST_PARENT, limit};
  SERVICE(dml_history_open(txn, &root, &options, &cursor, NULL));
  return cursor;
}
static void walk(dml_txn *txn, dml_object_id root, bool all, uint64_t limit,
    const dml_object_id *expected, size_t count, dml_history_state terminal) {
  dml_history_cursor *cursor = open_history(txn, root, all, limit);
  for (size_t i = 0; i < count; i++) {
    dml_history_row row = {0}; dml_history_state state = DML_HISTORY_LIMIT;
    SERVICE(dml_history_next(cursor, &row, &state, NULL));
    REQUIRE(state == DML_HISTORY_ROW && memcmp(&row.id, &expected[i], sizeof(row.id)) == 0);
    dml_history_row_free(&row);
  }
  for (size_t i = 0; i < 3; i++) {
    dml_history_row row = {0}; dml_history_state state = DML_HISTORY_ROW;
    SERVICE(dml_history_next(cursor, &row, &state, NULL));
    REQUIRE(state == terminal && row.parents == NULL && row.parent_count == 0);
  }
  REQUIRE(environments == 0); /* terminal closes scratch, before cursor close */
  SERVICE(dml_history_close(&cursor, NULL)); REQUIRE(cursor == NULL && live_allocations == 0);
  SERVICE(dml_history_close(&cursor, NULL)); SERVICE(dml_history_close(NULL, NULL));
}

static void invalid_arguments(dml_txn *read, dml_txn *write, dml_object_id root) {
  dml_history_options options = {DML_HISTORY_ALL_PARENTS, DML_HISTORY_NO_LIMIT};
  dml_history_cursor *cursor = NULL; dml_service_error error = {0};
  REQUIRE(dml_history_open(NULL, &root, &options, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(write, &root, &options, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, NULL, &options, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, &root, NULL, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, &root, &options, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, &root, &options, (dml_history_cursor **)read, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, &root, &options, &cursor, (dml_service_error *)read) == DML_SERVICE_INVALID_ARGUMENT);
  options.mode = 99;
  REQUIRE(dml_history_open(read, &root, &options, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  options.mode = DML_HISTORY_ALL_PARENTS; options.limit = DML_HISTORY_MAX_COUNT + 1;
  REQUIRE(dml_history_open(read, &root, &options, &cursor, &error) == DML_SERVICE_INVALID_BOUNDS);
  REQUIRE(cursor == NULL && live_allocations == 0);
  options.limit = DML_HISTORY_NO_LIMIT;
  union { dml_service_error error; dml_history_cursor *cursor; dml_object_id root; } alias = {0};
  REQUIRE(dml_history_open(read, &root, &options, &alias.cursor, &alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_open(read, &alias.root, &options, &alias.cursor, &error) == DML_SERVICE_INVALID_ARGUMENT);
  cursor = open_history(read, root, true, DML_HISTORY_NO_LIMIT);
  dml_history_cursor *saved = cursor;
  REQUIRE(dml_history_close(&cursor, (dml_service_error *)&cursor) == DML_SERVICE_INVALID_ARGUMENT && cursor == saved);
  REQUIRE(dml_history_close(&cursor, (dml_service_error *)read) == DML_SERVICE_INVALID_ARGUMENT && cursor == saved);
  REQUIRE(dml_history_close(&cursor, (dml_service_error *)cursor) == DML_SERVICE_INVALID_ARGUMENT && cursor == saved);
  REQUIRE(dml_history_open(read, &root, &options, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT && cursor == saved);
  dml_history_row row = {0}; dml_history_state state = DML_HISTORY_LIMIT;
  REQUIRE(dml_history_next(NULL, &row, &state, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_next(cursor, NULL, &state, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_next(cursor, &row, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_next(cursor, (dml_history_row *)read, &state, &error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_next(cursor, &row, &state, (dml_service_error *)read) == DML_SERVICE_INVALID_ARGUMENT);
  row.id.bytes[0] = 1;
  REQUIRE(dml_history_next(cursor, &row, &state, &error) == DML_SERVICE_INVALID_ARGUMENT && row.id.bytes[0] == 1);
  row = (dml_history_row){0};
  union { dml_history_row row; dml_service_error error; } next_alias = {0};
  REQUIRE(dml_history_next(cursor, &next_alias.row, &state, &next_alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_history_next(cursor, &row, (dml_history_state *)&row, &error) == DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_history_next(cursor, &row, &state, &error));
  REQUIRE(state == DML_HISTORY_ROW && error.code == DML_SERVICE_OK);
  dml_history_row_free(&row); SERVICE(dml_history_close(&cursor, NULL));
  REQUIRE(environments == 0 && live_allocations == 0);
}

static dml_service_error failure_walk(dml_txn *txn, dml_object_id root, dml_service_code expected, dml_status cause) {
  dml_history_options options = {DML_HISTORY_ALL_PARENTS, DML_HISTORY_NO_LIMIT};
  dml_history_cursor *cursor = NULL; dml_service_error error = {0};
  dml_service_code code = dml_history_open(txn, &root, &options, &cursor, &error);
  dml_history_row row = {0}; dml_history_state state = DML_HISTORY_LIMIT;
  while (code == DML_SERVICE_OK) {
    code = dml_history_next(cursor, &row, &state, &error);
    if (code == DML_SERVICE_OK) {
      REQUIRE(state == DML_HISTORY_ROW);
      dml_history_row_free(&row); state = DML_HISTORY_LIMIT;
    }
  }
  if (code != expected || error.code != expected || error.cause != cause)
    fprintf(stderr, "expected %s/%s, got %s/%s at %s: %s\n",
        dml_service_code_name(expected), dml_status_name(cause), dml_service_code_name(code),
        dml_status_name(error.cause), error.stage, error.detail);
  REQUIRE(code == expected && error.code == expected && error.cause == cause);
  REQUIRE(state == DML_HISTORY_LIMIT && row.parents == NULL && environments == 0);
  if (cursor != NULL) {
    dml_service_error repeat = {0};
    REQUIRE(dml_history_next(cursor, &row, &state, &repeat) == code);
    REQUIRE(memcmp(&error, &repeat, sizeof(error)) == 0);
  }
  SERVICE(dml_history_close(&cursor, NULL));
  REQUIRE(live_allocations == 0 && environments == 0);
  repair_cleanup(&error);
  return error;
}

int main(int argc, char **argv) {
  REQUIRE(argc == 2 || argc == 3);
  bool byte_bound = argc == 3 && strcmp(argv[2], "--bytes") == 0;
  bool small = argc == 3 && strcmp(argv[2], "--small") == 0;
  bool count_bound = argc == 3 && strcmp(argv[2], "--count") == 0;
  bool edge_bound = argc == 3 && strcmp(argv[2], "--edges") == 0;
  bool pending_bound = argc == 3 && strcmp(argv[2], "--pending") == 0;
  dml_repo *repo = NULL; dml_txn *write = NULL, *read = NULL;
  dml_repo_options repo_options = {.create = true, .map_size = 64u * 1024u * 1024u};
  OK(dml_repo_open(argv[1], &repo_options, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &write, NULL));
  dml_buffer datum = {0}; dml_object_id datum_id;
  OK(dml_datum_encode(&(dml_datum_input){.kind = DML_DATUM_NULL}, &datum, NULL));
  OK(dml_txn_put_datum(write, datum.data, datum.len, &datum_id, NULL)); dml_buffer_free(&datum);
  dml_object_id node = put(write, (dml_object_input){.type = DML_REC_NODE,
      .value.node = {DML_NODE_LITERAL, datum_id}});
  dag = put(write, (dml_object_input){.type = DML_REC_DAG, .value.dag = {.root = node}});
  dml_object_id a = commit(write, NULL, 0), b = commit(write, &a, 1), c = commit(write, &a, 1);
  dml_object_id parents[] = {b, c, a}, d = commit(write, parents, 3);
  dml_object_id missing = {{255}}, damaged = raw_commit(write, &missing, 1);
  dml_object_id corrupt = {{254}}, malformed = {{253}}, bad_bounds = {{252}};
  dml_buffer corrupt_bytes = {0};
  OK(dml_object_encode(&(dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {.tree = dag}}, &corrupt_bytes, NULL));
  OK(dml_txn_store_validated_object(write, DML_REC_COMMIT, &corrupt,
      (dml_bytes){corrupt_bytes.data, corrupt_bytes.len}, NULL));
  OK(dml_txn_store_validated_object(write, DML_REC_COMMIT, &malformed,
      (dml_bytes){corrupt_bytes.data, 3}, NULL));
  corrupt_bytes.data[36] = 1; /* Parent count disagrees with the validated envelope length. */
  OK(dml_txn_store_validated_object(write, DML_REC_COMMIT, &bad_bounds,
      (dml_bytes){corrupt_bytes.data, corrupt_bytes.len}, NULL));
  dml_buffer_free(&corrupt_bytes);
  dml_object_id corrupt_child = raw_commit(write, &corrupt, 1);
  /* The reduced map must fit the small walks even with 16/32-KiB LMDB pages.
   * A deep all-parent chain retains a 30-byte visited entry and a 36-byte
   * pending exit entry per ancestor, so 8192 commits exceed its 512-KiB map
   * even before page headers, splits and copy-on-write overhead. */
  size_t depth = small ? 8192 : 1800;
  dml_object_id *deep = malloc(depth * sizeof(*deep)); REQUIRE(deep != NULL);
  deep[0] = a;
  for (size_t i = 1; i < depth; i++) deep[i] = commit(write, &deep[i - 1], 1);
  dml_object_id wide_root = commit(write, deep, depth);
  /* A maximum-sized valid commit, but no huge pending work is scheduled at a
   * limit. Raw insertion keeps this low-level test independent of ref authoring. */
  size_t parent_count = (DML_HISTORY_MAX_RECORD - 40) / 16;
  dml_object_id *wide = malloc(parent_count * sizeof(*wide)); REQUIRE(wide != NULL);
  for (size_t i = 0; i < parent_count; i++) {
    wide[i] = (dml_object_id){{0}};
    for (size_t j = 0; j < sizeof(i); j++) wide[i].bytes[15 - j] = (uint8_t)(i >> (j * 8));
  }
  dml_object_id maximal = raw_commit(write, wide, parent_count);
  free(wide);
  OK(dml_txn_commit(&write, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &read, NULL));
  if (byte_bound || count_bound || edge_bound || pending_bound) {
    borrows = 0;
    dml_object_id resource_root = byte_bound ? d : count_bound ? deep[depth - 1] : wide_root;
    dml_service_error limit_error = failure_walk(read, resource_root,
        DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS);
    REQUIRE(strcmp(limit_error.stage, pending_bound ? "commit_graph.pending" : "history.bounds") == 0);
    REQUIRE(borrows == (byte_bound ? 4u : count_bound ? 128u : 1u));
    dml_txn_abort(&read); OK(dml_repo_close(&repo, NULL)); free(deep);
    printf("Native history reduced %s ceiling passed.\n", argv[2]);
    return 0;
  }
  dml_object_id first[] = {d, b, a}, all[] = {d, b, a, c};
  borrows = 0; walk(read, d, false, DML_HISTORY_NO_LIMIT, first, 3, DML_HISTORY_END); REQUIRE(borrows == 3);
  borrows = 0; walk(read, d, true, DML_HISTORY_NO_LIMIT, all, 4, DML_HISTORY_END); REQUIRE(borrows == 4);
  if (small) puts("Native history reduced-map first-parent and all-parent walks passed.");
  borrows = 0; walk(read, missing, true, 0, NULL, 0, DML_HISTORY_LIMIT); REQUIRE(borrows == 0);
  borrows = 0; walk(read, damaged, true, 1, &damaged, 1, DML_HISTORY_LIMIT); REQUIRE(borrows == 1);
  walk(read, a, true, 1, &a, 1, DML_HISTORY_LIMIT);
  failure_walk(read, missing, DML_SERVICE_NOT_FOUND, DML_NOT_FOUND);
  failure_walk(read, damaged, DML_SERVICE_INTEGRITY_ERROR, DML_NOT_FOUND);
  failure_walk(read, corrupt, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR);
  failure_walk(read, malformed, DML_SERVICE_INTEGRITY_ERROR, DML_INVALID_HEADER);
  failure_walk(read, bad_bounds, DML_SERVICE_INTEGRITY_ERROR, DML_INVALID_BOUNDS);
  borrows = 0;
  walk(read, corrupt_child, true, 1, &corrupt_child, 1, DML_HISTORY_LIMIT);
  REQUIRE(borrows == 1);
  failure_walk(read, corrupt_child, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR);
#ifndef _WIN32
  force_remove = true;
  dml_service_error primary_cleanup = failure_walk(read, missing, DML_SERVICE_NOT_FOUND, DML_NOT_FOUND);
  REQUIRE(primary_cleanup.cleanup_native_code == EACCES);
  operations = 0; op_fail = 1; force_rmdir = true;
  dml_service_error initialization_cleanup = failure_walk(read, a,
      DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR);
  op_fail = 0;
  REQUIRE(initialization_cleanup.cleanup_native_code == EACCES &&
      strcmp(initialization_cleanup.stage, "commit_graph.scratch") == 0);
  dml_history_cursor *cleanup_cursor = open_history(read, a, true, DML_HISTORY_NO_LIMIT);
  force_remove = true;
  dml_service_error close_error = {0};
  REQUIRE(dml_history_close(&cleanup_cursor, &close_error) == DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(cleanup_cursor == NULL && close_error.cause == DML_STORAGE_ERROR && close_error.cleanup_native_code == EACCES);
  repair_cleanup(&close_error);
  cleanup_cursor = open_history(read, a, true, 0);
  force_rmdir = true;
  dml_history_row cleanup_row = {0}; dml_history_state cleanup_state = DML_HISTORY_ROW;
  REQUIRE(dml_history_next(cleanup_cursor, &cleanup_row, &cleanup_state, &close_error) == DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(cleanup_state == DML_HISTORY_ROW && close_error.cleanup_native_code == EACCES);
  dml_service_error repeated_cleanup = {0};
  REQUIRE(dml_history_next(cleanup_cursor, &cleanup_row, &cleanup_state, &repeated_cleanup) == DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(memcmp(&close_error, &repeated_cleanup, sizeof(close_error)) == 0);
  SERVICE(dml_history_close(&cleanup_cursor, NULL));
  repair_cleanup(&close_error);
#endif
  /* Explicit active-cycle coverage without pretending to find a content-hash
   * fixed point: only the test reader substitutes a checked commit's parent. */
  synthetic_id = a;
  OK(dml_object_encode(&(dml_object_input){.type = DML_REC_COMMIT,
      .value.commit = {dag, {&a, 1}}}, &synthetic_record, NULL));
  synthetic = true;
  failure_walk(read, a, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR);
  synthetic = false; dml_buffer_free(&synthetic_record);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &write, NULL));
  invalid_arguments(read, write, d);
  dml_txn_abort(&write);
  dml_history_cursor *cursor = open_history(read, maximal, true, 1);
  dml_history_row owned = {0}; dml_history_state state;
  SERVICE(dml_history_next(cursor, &owned, &state, NULL));
  REQUIRE(state == DML_HISTORY_ROW && owned.parent_count == parent_count);
  dml_history_row empty = {0}; SERVICE(dml_history_next(cursor, &empty, &state, NULL));
  REQUIRE(state == DML_HISTORY_LIMIT && environments == 0);
  SERVICE(dml_history_close(&cursor, NULL));
  dml_object_id zero_id = {{0}};
  REQUIRE(memcmp(&owned.parents[0], &zero_id, sizeof(zero_id)) == 0);
  dml_history_row_free(&owned);
  if (small) {
    failure_walk(read, deep[depth - 1], DML_SERVICE_RESOURCE_ERROR, DML_MAP_FULL);
  } else {
    dml_object_id *width_order = malloc((depth + 1) * sizeof(*width_order)); REQUIRE(width_order != NULL);
    width_order[0] = wide_root;
    memcpy(width_order + 1, deep, depth * sizeof(*deep));
    walk(read, wide_root, true, DML_HISTORY_NO_LIMIT, width_order, depth + 1, DML_HISTORY_END);
    free(width_order);
    for (size_t i = 0; i < depth / 2; i++) {
      dml_object_id temp = deep[i]; deep[i] = deep[depth - 1 - i]; deep[depth - 1 - i] = temp;
    }
    walk(read, deep[0], true, DML_HISTORY_NO_LIMIT, deep, depth, DML_HISTORY_END);
    allocations = operations = 0;
    walk(read, d, true, DML_HISTORY_NO_LIMIT, all, 4, DML_HISTORY_END);
    size_t allocation_total = allocations, operation_total = operations;
    for (size_t i = 1; i <= allocation_total; i++) {
      allocations = 0; alloc_fail = i;
      failure_walk(read, d, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY);
      alloc_fail = 0;
    }
    for (size_t i = 1; i <= operation_total; i++) {
      operations = 0; op_fail = i;
      failure_walk(read, d, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR);
      op_fail = 0;
    }
  }
  /* Cursor and copied row do not create retention roots. The read snapshot is
   * still caller-owned and usable after all success/failure/limit paths. */
  dml_buffer check = {0}; OK(dml_txn_get_object(read, DML_REC_COMMIT, &d, &check, NULL)); dml_buffer_free(&check);
  dml_txn_abort(&read); OK(dml_repo_close(&repo, NULL)); free(deep);
  REQUIRE(environments == 0 && live_allocations == 0);
  puts(small ? "Native history reduced-map exhaustion passed." : "Native history ordering, limits, lifetimes, cycles and fault cleanup passed.");
  return 0;
}

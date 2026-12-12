/* Typed tracking native boundary/fault tests. Fault state is test-only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "typed_tracking:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static int put_fault, del_fault, cursor_fault;
static size_t cursor_count, cursor_limit;
int dml_tag_fault_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) {
  return put_fault ? MDB_MAP_FULL : mdb_put(t, d, k, v, f);
}
int dml_tag_fault_del(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) {
  return del_fault ? MDB_MAP_FULL : mdb_del(t, d, k, v);
}
int dml_tag_fault_cursor_open(MDB_txn *t, MDB_dbi d, MDB_cursor **out) {
  return cursor_fault ? MDB_BAD_TXN : mdb_cursor_open(t, d, out);
}
int dml_tag_fault_cursor_get(MDB_cursor *c, MDB_val *k, MDB_val *v, MDB_cursor_op op) {
  return ++cursor_count == cursor_limit ? MDB_BAD_TXN : mdb_cursor_get(c, k, v, op);
}
static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static bool same(dml_object_id a, dml_object_id b) { return memcmp(a.bytes, b.bytes, 16) == 0; }
static dml_object_id object(dml_txn *tx, dml_object_input in) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&in, &packed, NULL));
  OK(dml_txn_put_object(tx, in.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id number(dml_txn *tx, int64_t n) {
  dml_buffer packed = {0}; dml_object_id id;
  dml_datum_input in = {.kind = DML_DATUM_I64, .value.i64 = n};
  OK(dml_datum_encode(&in, &packed, NULL));
  OK(dml_txn_put_datum(tx, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
typedef struct { size_t count; dml_object_id target; int fail; } visits;
static dml_status visit(void *ctx, dml_bytes remote, dml_bytes name, const dml_object_id *id, dml_error *error) {
  visits *v = ctx; CHECK(remote.len == 6 && memcmp(remote.data, "origin", 6) == 0);
  CHECK(name.len == 4 && memcmp(name.data, "main", 4) == 0 && same(*id, v->target));
  ++v->count;
  if (v->fail) { if (error) error->native_code = 123; return DML_INVALID_ARGUMENT; }
  return DML_OK;
}
static dml_status count_visit(void *ctx, dml_bytes remote, dml_bytes name, const dml_object_id *id, dml_error *error) {
  (void)remote; (void)name; (void)id; (void)error; ++*(size_t *)ctx; return DML_OK;
}
static void raw_put(const char *p, const char *key, const void *data, size_t size) {
  MDB_env *e = NULL; MDB_txn *t = NULL; MDB_dbi d;
  CHECK(mdb_env_create(&e) == 0 && mdb_env_open(e, p, 0, 0664) == 0);
  CHECK(mdb_txn_begin(e, NULL, 0, &t) == 0 && mdb_dbi_open(t, NULL, 0, &d) == 0);
  MDB_val k = {strlen(key), (void *)key}, v = {size, (void *)data};
  CHECK(mdb_put(t, d, &k, &v, 0) == 0 && mdb_txn_commit(t) == 0); mdb_env_close(e);
}
static void raw_check(const char *path, const char *key, const void *data, size_t size, size_t entries) {
  MDB_env *env = NULL; MDB_txn *tx = NULL; MDB_dbi db; MDB_stat stats;
  CHECK(mdb_env_create(&env) == 0 && mdb_env_open(env, path, MDB_RDONLY, 0664) == 0);
  CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &tx) == 0 && mdb_dbi_open(tx, NULL, 0, &db) == 0);
  MDB_val k = {strlen(key), (void *)key}, value;
  CHECK(mdb_get(tx, db, &k, &value) == 0 && value.mv_size == size && memcmp(value.mv_data, data, size) == 0);
  CHECK(mdb_stat(tx, db, &stats) == 0 && stats.ms_entries == entries);
  mdb_txn_abort(tx); mdb_env_close(env);
}
static void clean(dml_repo *repo, size_t refs, size_t objects, size_t loose) {
  dml_txn *tx = NULL; dml_repo_integrity r; dml_repo_stats s;
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL)); OK(dml_txn_stats(tx, &s, NULL));
  CHECK(r.refs == refs && s.tracking == refs && r.reachable_objects == objects && r.intact_unreachable_objects == loose);
  CHECK(!r.broken_refs && !r.invalid_entries && !r.invalid_objects && !r.broken_reachable_edges &&
    !r.broken_unreachable_edges && !r.broken_unreachable_objects);
  dml_txn_abort(&tx);
}
static void lifecycle(const char *path, const char *copy) {
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id out, missing = {{0}}, sentinel = {{0xa5}};
  dml_bytes remote = text("origin"), name = text("main");
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id value = number(tx, 42);
  dml_object_id node = object(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, value}});
  dml_object_id dag = object(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag.root = node});
  dml_tree_entry entry = {text("answer"), dag};
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  dml_object_id child = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {&root, 1}}});
  (void)number(tx, 99);
  OK(dml_txn_tracking_ref_advance_expected(tx, remote, name, &root, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &child, NULL, NULL));
  char maxname[DML_NAME_MAX_SIZE + 1]; memset(maxname, 'a', DML_NAME_MAX_SIZE); maxname[DML_NAME_MAX_SIZE] = '\0';
  OK(dml_txn_tracking_ref_advance_expected(tx, text(maxname), text(maxname), &root, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, text(maxname), text(maxname), &child, NULL, NULL));
  OK(dml_txn_tracking_tag_get(tx, text(maxname), text(maxname), &out, NULL)); CHECK(same(out, child));
  OK(dml_txn_tracking_ref_delete_expected(tx, text(maxname), text(maxname), &root, NULL));
  OK(dml_txn_tracking_tag_delete_expected(tx, text(maxname), text(maxname), &child, NULL));
  visits v = {.target = root}; OK(dml_txn_tracking_ref_list(tx, NULL, visit, &v, NULL)); CHECK(v.count == 1);
  v = (visits){.target = child}; OK(dml_txn_tracking_tag_list(tx, &remote, visit, &v, NULL)); CHECK(v.count == 1);
  OK(dml_txn_commit(&tx, NULL)); clean(repo, 2, 6, 1);
  CHECK(dml_txn_tracking_tag_get(NULL, remote, name, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_advance_expected(NULL, remote, name, &child, NULL, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_tracking_tag_delete_expected(NULL, remote, name, &child, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  out = sentinel;
  CHECK(dml_txn_tracking_tag_get(tx, remote, text("missing"), &out, NULL) == DML_NOT_FOUND && same(out, sentinel));
  CHECK(dml_txn_tracking_tag_get(tx, remote, name, NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_get(tx, text("bad/name"), name, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_get(tx, text(""), name, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_get(tx, remote, text(""), &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_list(tx, NULL, NULL, NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, &child, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_tracking_tag_delete_expected(tx, remote, name, &child, NULL) == DML_INVALID_STATE); dml_txn_abort(&tx);
  /* A stale value observation after committed away/back is accepted (ABA). */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, &child, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &child, &root, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &child, &child, NULL)); OK(dml_txn_commit(&tx, NULL));
  for (int fault = 0; fault < 10; fault++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    dml_object_id loose = number(tx, 100 + fault); dml_status s;
    if (fault == 0) s = dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, NULL, NULL);
    else if (fault == 1) s = dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, &root, NULL);
    else if (fault == 2) s = dml_txn_tracking_tag_advance_expected(tx, remote, text("absent"), &root, &child, NULL);
    else if (fault == 3) s = dml_txn_tracking_tag_advance_expected(tx, remote, name, &missing, &child, NULL);
    else if (fault == 4) s = dml_txn_tracking_tag_advance_expected(tx, remote, name, &tree, &child, NULL);
    else if (fault == 5) s = dml_txn_tracking_tag_advance_expected(tx, remote, name, NULL, &child, NULL);
    else if (fault == 6) s = dml_txn_tracking_tag_advance_expected(tx, remote, text("bad/name"), &root, &child, NULL);
    else if (fault == 7) s = dml_txn_tracking_tag_delete_expected(tx, remote, name, &root, NULL);
    else if (fault == 8) s = dml_txn_tracking_tag_delete_expected(tx, remote, text("absent"), &child, NULL);
    else s = dml_txn_tracking_tag_delete_expected(tx, remote, name, NULL, NULL);
    CHECK(s == (fault == 3 || fault == 4 || fault == 8 ? DML_NOT_FOUND :
      fault == 5 || fault == 6 || fault == 9 ? DML_INVALID_ARGUMENT : DML_INVALID_STATE));
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE && tx == NULL);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_buffer packed = {0};
    CHECK(dml_txn_get_datum(tx, &loose, &packed, NULL) == DML_NOT_FOUND);
    OK(dml_txn_tracking_tag_get(tx, remote, name, &out, NULL)); CHECK(same(out, child)); dml_txn_abort(&tx);
  }
  for (int fault = 0; fault < 2; fault++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    OK(dml_txn_tracking_ref_advance_expected(tx, remote, name, &child, &root, NULL));
    put_fault = fault == 0; del_fault = fault == 1;
    dml_status s = fault == 0 ? dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, &child, NULL)
      : dml_txn_tracking_tag_delete_expected(tx, remote, name, &child, NULL);
    put_fault = del_fault = 0; CHECK(s == DML_MAP_FULL); CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    OK(dml_txn_tracking_ref_get(tx, remote, name, &out, NULL)); CHECK(same(out, root)); dml_txn_abort(&tx);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  put_fault = 1; /* same-tip succeeds without issuing a put */
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &child, &child, NULL)); put_fault = 0;
  cursor_fault = 1; CHECK(dml_txn_tracking_tag_get(tx, remote, name, &out, NULL) == DML_STORAGE_ERROR); cursor_fault = 0;
  cursor_count = 0; cursor_limit = 2; size_t count = 0;
  CHECK(dml_txn_tracking_tag_list(tx, &remote, count_visit, &count, NULL) == DML_STORAGE_ERROR); cursor_limit = 0;
  v = (visits){.target = child, .fail = 1}; dml_error error = {0};
  CHECK(dml_txn_tracking_tag_list(tx, NULL, visit, &v, &error) == DML_INVALID_ARGUMENT && error.native_code == 123 && v.count == 1);
  OK(dml_txn_tracking_ref_advance_expected(tx, remote, name, &child, &root, NULL)); dml_txn_abort(&tx);
  clean(repo, 2, 6, 1);
  OK(dml_repo_compact(repo, copy, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_ref_delete_expected(tx, remote, name, &root, NULL));
  size_t removed; OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 1);
  OK(dml_txn_commit(&tx, NULL)); clean(repo, 1, 6, 0);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, &child, NULL));
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &child, &root, NULL)); /* rewind + ABA */
  OK(dml_txn_tracking_tag_delete_expected(tx, remote, name, &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 6); dml_txn_abort(&tx); clean(repo, 1, 6, 0);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); OK(dml_txn_tracking_tag_delete_expected(tx, remote, name, &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 6); OK(dml_txn_commit(&tx, NULL)); clean(repo, 0, 0, 0);
  OK(dml_repo_close(&repo, NULL)); OK(dml_repo_open_readonly(copy, &repo, NULL)); clean(repo, 2, 6, 1); OK(dml_repo_close(&repo, NULL));
}
static void damage(const char *base, int which) {
  char path[4096]; CHECK(snprintf(path, sizeof(path), "%s/damage-%d", base, which) > 0);
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id missing = {{0}}, out, sentinel = {{0xa5}};
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL)); OK(dml_repo_close(&repo, NULL));
  const char *keys[] = {"refs/remotes/origin/main", "refs/remotes/origin/wrong/main",
    "refs/remotes/origin/tags/bad/name", "refs/remotes/origin/tags/main", "refs/remotes/origin/tags/main",
    "refs/remotes/origin/heads", "refs/remotes/origin/tags/", "refs/remotes/origin/heads/main/extra"};
  raw_put(path, keys[which], missing.bytes, which == 3 ? 3 : 16);
  OK(dml_repo_open(path, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_repo_stats stats; dml_repo_integrity report; OK(dml_txn_stats(tx, &stats, NULL));
  CHECK(stats.tracking == (which == 3 || which == 4) && stats.unknown_malformed == (which < 3 || which > 4));
  OK(dml_txn_check_integrity(tx, &report, NULL, NULL, NULL)); CHECK(report.refs == 1 && report.broken_refs == 1);
  size_t count = 0; dml_bytes remote = text("origin");
  CHECK(dml_txn_tracking_ref_list(tx, &remote, count_visit, &count, NULL) == (which == 4 ? DML_OK : DML_INTEGRITY_ERROR));
  count = 0; CHECK(dml_txn_tracking_tag_list(tx, &remote, count_visit, &count, NULL) == (which == 4 ? DML_OK : DML_INTEGRITY_ERROR));
  out = sentinel; CHECK(dml_txn_tracking_tag_get(tx, remote, text("main"), &out, NULL) ==
    (which == 4 ? DML_NOT_FOUND : DML_INTEGRITY_ERROR)); CHECK(same(out, sentinel)); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); size_t removed = 999;
  CHECK(dml_txn_collect_garbage(tx, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 999);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  if (which == 4) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
    dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
    OK(dml_txn_tracking_tag_advance_expected(tx, remote, text("main"), &root, &missing, NULL));
    OK(dml_txn_commit(&tx, NULL)); clean(repo, 1, 2, 0);
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    OK(dml_txn_tracking_tag_delete_expected(tx, remote, text("main"), &root, NULL)); OK(dml_txn_commit(&tx, NULL));
  }
  OK(dml_repo_close(&repo, NULL));
}
static void damaged_target(const char *base, bool commit_damage) {
  char path[4096], key[80]; CHECK(snprintf(path, sizeof(path), "%s/bad-target-%d", base, commit_damage) > 0);
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id out, sentinel = {{0xa5}};
  dml_bytes remote = text("origin"), name = text("main");
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  OK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, NULL, NULL));
  OK(dml_txn_commit(&tx, NULL)); OK(dml_repo_close(&repo, NULL));
  const char *prefix = commit_damage ? "objects/commits/" : "objects/trees/";
  memcpy(key, prefix, strlen(prefix)); OK(dml_object_id_format(commit_damage ? &root : &tree, key + strlen(prefix), NULL));
  raw_put(path, key, "bad", 3);
  OK(dml_repo_open(path, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  out = sentinel; CHECK(dml_txn_tracking_tag_get(tx, remote, name, &out, NULL) == DML_INVALID_HEADER && same(out, sentinel));
  dml_object_id loose = number(tx, 123);
  /* Damaged target rejects before both absent and present CAS conflicts. */
  CHECK(dml_txn_tracking_tag_advance_expected(tx, remote, name, &root, NULL, NULL) == DML_INVALID_HEADER);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_buffer buffer = {0};
  CHECK(dml_txn_get_datum(tx, &loose, &buffer, NULL) == DML_NOT_FOUND); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_tag_delete_expected(tx, remote, name, &root, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_repo_close(&repo, NULL));
}
static void capacity(const char *base) {
  char path[4096], remote_name[30]; CHECK(snprintf(path, sizeof(path), "%s/capacity", base) > 0);
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true, .map_size = 1024 * 1024}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  OK(dml_txn_commit(&tx, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_ref_advance_expected(tx, text("prior"), text("main"), &root, NULL, NULL));
  dml_status status = DML_OK; size_t count = 0;
  for (; count < 100000 && status == DML_OK; count++) {
    CHECK(snprintf(remote_name, sizeof(remote_name), "remote-%06zu", count) > 0);
    status = dml_txn_tracking_tag_advance_expected(tx, text(remote_name), text("main"), &root, NULL, NULL);
  }
  CHECK(status == DML_MAP_FULL && count > 1 && count < 100000);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); clean(repo, 0, 0, 2);
  OK(dml_repo_close(&repo, NULL));
}
static void reject_schema_open(const char *path, dml_status expected) {
  dml_repo *repo = NULL;
  CHECK(dml_repo_open(path, NULL, &repo, NULL) == expected && repo == NULL);
  CHECK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL) == expected && repo == NULL);
  CHECK(dml_repo_open_readonly(path, &repo, NULL) == expected && repo == NULL);
}
static void rejected_schema(const char *base) {
  char path[4096]; CHECK(snprintf(path, sizeof(path), "%s/rejected-schema", base) > 0);
  dml_repo *repo = NULL;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL)); OK(dml_repo_close(&repo, NULL));
  uint8_t schema[] = {'D','M','L','1',1,0,1,0,24,0,0,0,0,0,0,0,0,0,0,0,2,0,0,0};
  raw_put(path, "meta/schema", schema, sizeof(schema));
  reject_schema_open(path, DML_UNSUPPORTED_SCHEMA);
  raw_check(path, "meta/schema", schema, sizeof(schema), 1);
  const char *legacy = "refs/remotes/origin/main"; const uint8_t value[3] = {1, 2, 3};
  raw_put(path, legacy, value, sizeof(value));
  reject_schema_open(path, DML_UNSUPPORTED_SCHEMA);
  raw_check(path, "meta/schema", schema, sizeof(schema), 2); raw_check(path, legacy, value, sizeof(value), 2);
  /* Rejection is ordinary validation, not a loader or version-origin detector. */
  for (unsigned which = 0; which < 6; which++) {
    schema[0] = 'D'; schema[6] = 1; schema[8] = 24; schema[20] = 1;
    size_t size = sizeof(schema); dml_status expected = DML_UNSUPPORTED_SCHEMA;
    if (which == 0) schema[20] = 0;
    if (which == 1) schema[20] = 255;
    if (which == 2) { schema[0] = 'X'; expected = DML_INVALID_HEADER; }
    if (which == 3) { size = 20; schema[8] = 20; expected = DML_INVALID_BOUNDS; }
    if (which == 4) { schema[6] = 8; expected = DML_INVALID_KIND; }
    if (which == 5) { size = 23; expected = DML_INVALID_HEADER; }
    raw_put(path, "meta/schema", schema, size); reject_schema_open(path, expected);
    raw_check(path, "meta/schema", schema, size, 2); raw_check(path, legacy, value, sizeof(value), 2);
  }
  /* A nonempty unrelated environment must never gain a schema row. */
  MDB_env *env = NULL; MDB_txn *tx = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == 0 && mdb_env_open(env, path, 0, 0664) == 0);
  CHECK(mdb_txn_begin(env, NULL, 0, &tx) == 0 && mdb_dbi_open(tx, NULL, 0, &db) == 0);
  MDB_val key = {11, "meta/schema"}; CHECK(mdb_del(tx, db, &key, NULL) == 0);
  key = (MDB_val){strlen(legacy), (void *)legacy}; CHECK(mdb_del(tx, db, &key, NULL) == 0);
  const char *foreign = "foreign/application";
  key = (MDB_val){strlen(foreign), (void *)foreign};
  MDB_val unrelated = {sizeof(value), (void *)value}; CHECK(mdb_put(tx, db, &key, &unrelated, 0) == 0);
  CHECK(mdb_txn_commit(tx) == 0); mdb_env_close(env);
  CHECK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL) == DML_INVALID_STATE && repo == NULL);
  CHECK(dml_repo_open(path, NULL, &repo, NULL) == DML_NOT_FOUND && repo == NULL);
  CHECK(dml_repo_open_readonly(path, &repo, NULL) == DML_NOT_FOUND && repo == NULL);
  raw_check(path, foreign, value, sizeof(value), 1);
}
int main(int argc, char **argv) {
  CHECK(argc == 2); char path[4096], copy[4096];
  CHECK(snprintf(path, sizeof(path), "%s/repo", argv[1]) > 0 && snprintf(copy, sizeof(copy), "%s/copy", argv[1]) > 0);
  lifecycle(path, copy); for (int i = 0; i < 8; i++) damage(argv[1], i);
  damaged_target(argv[1], false); damaged_target(argv[1], true); capacity(argv[1]); rejected_schema(argv[1]);
  puts("typed tracking native boundaries/faults passed"); return 0;
}

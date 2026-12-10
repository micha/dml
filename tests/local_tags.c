/* Native local tag boundaries; fault state exists only in this test copy. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#include "../examples/transfer_stream.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "local_tags:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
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
static void path(char *out, const char *root, const char *name) {
  CHECK(snprintf(out, 4096, "%s/%s", root, name) > 0);
}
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
typedef struct { size_t count; const char *names[3]; dml_object_id target; int fail; } visits;
static dml_status visit(void *ctx, dml_bytes name, const dml_object_id *id, dml_error *error) {
  (void)error; visits *v = ctx;
  CHECK(v->count < 3 && strlen(v->names[v->count]) == name.len);
  CHECK(memcmp(name.data, v->names[v->count++], name.len) == 0);
  CHECK(same(*id, v->target)); return v->fail ? DML_INVALID_ARGUMENT : DML_OK;
}
static dml_status count_visit(void *ctx, dml_bytes name, const dml_object_id *id, dml_error *error) {
  (void)name; (void)id; (void)error; ++*(size_t *)ctx; return DML_OK;
}
static void clean(dml_repo *repo, size_t refs, size_t reachable, size_t loose) {
  dml_txn *tx = NULL; dml_repo_integrity r;
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL));
  CHECK(r.refs == refs && r.reachable_objects == reachable && r.intact_unreachable_objects == loose);
  CHECK(!r.broken_refs && !r.invalid_entries && !r.invalid_objects && !r.broken_reachable_edges &&
        !r.broken_unreachable_edges && !r.broken_unreachable_objects);
  dml_txn_abort(&tx);
}
static void raw_put(const char *p, const char *key, const void *data, size_t size) {
  MDB_env *e = NULL; MDB_txn *t = NULL; MDB_dbi d;
  CHECK(mdb_env_create(&e) == 0 && mdb_env_open(e, p, 0, 0664) == 0);
  CHECK(mdb_txn_begin(e, NULL, 0, &t) == 0 && mdb_dbi_open(t, NULL, 0, &d) == 0);
  MDB_val k = {strlen(key), (void *)key}, v = {size, (void *)data};
  CHECK(mdb_put(t, d, &k, &v, 0) == 0 && mdb_txn_commit(t) == 0); mdb_env_close(e);
}
static void boundaries(dml_repo *repo, dml_object_id root, dml_object_id child, dml_object_id tree) {
  dml_txn *tx = NULL; dml_object_id out, missing = {{0}}, sentinel = {{0xa5}};
  size_t count = 0;
  CHECK(dml_txn_tag_get(NULL, text("v1"), &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tag_list(NULL, count_visit, &count, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tag_create(NULL, text("v1"), &child, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_tag_delete_expected(NULL, text("v1"), &child, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  out = sentinel;
  CHECK(dml_txn_tag_get(tx, text("absent"), &out, NULL) == DML_NOT_FOUND && same(out, sentinel));
  CHECK(dml_txn_tag_get(tx, text("bad/name"), &out, NULL) == DML_INVALID_ARGUMENT && same(out, sentinel));
  CHECK(dml_txn_tag_get(tx, text("v1"), NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tag_list(tx, NULL, NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_tag_create(tx, text("v1"), &child, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&tx);
  /* Each rejected write rolls back unrelated prior writes as well. */
  for (int fault = 0; fault < 9; fault++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    dml_object_id loose = number(tx, 100 + fault);
    dml_status s;
    if (fault == 0) s = dml_txn_tag_create(tx, text("v1"), &child, NULL);
    else if (fault == 1) s = dml_txn_tag_create(tx, text("v1"), &root, NULL);
    else if (fault == 2) s = dml_txn_tag_create(tx, text("bad/name"), &child, NULL);
    else if (fault == 3) s = dml_txn_tag_create(tx, text("absent"), &missing, NULL);
    else if (fault == 4) s = dml_txn_tag_create(tx, text("absent"), &tree, NULL);
    else if (fault == 5) s = dml_txn_tag_create(tx, text("absent"), NULL, NULL);
    else if (fault == 6) s = dml_txn_tag_delete_expected(tx, text("v1"), &root, NULL);
    else if (fault == 7) s = dml_txn_tag_delete_expected(tx, text("absent"), &child, NULL);
    else s = dml_txn_tag_delete_expected(tx, text("v1"), NULL, NULL);
    CHECK(s != DML_OK);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE && tx == NULL);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    dml_buffer packed = {0}; CHECK(dml_txn_get_datum(tx, &loose, &packed, NULL) == DML_NOT_FOUND);
    OK(dml_txn_tag_get(tx, text("v1"), &out, NULL)); CHECK(same(out, child)); dml_txn_abort(&tx);
  }
  for (int fault = 0; fault < 2; fault++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    OK(dml_txn_tag_create(tx, text("prior"), &root, NULL));
    put_fault = fault == 0; del_fault = fault == 1;
    dml_status s = fault == 0 ? dml_txn_tag_create(tx, text("new"), &child, NULL)
                              : dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL);
    put_fault = del_fault = 0; CHECK(s == DML_MAP_FULL);
    CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    CHECK(dml_txn_tag_get(tx, text("prior"), &out, NULL) == DML_NOT_FOUND);
    OK(dml_txn_tag_get(tx, text("v1"), &out, NULL)); CHECK(same(out, child)); dml_txn_abort(&tx);
  }
  /* Delete/recreate makes an old observation stale; all prior mutations roll back. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL));
  OK(dml_txn_tag_create(tx, text("v1"), &root, NULL));
  CHECK(dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  /* List faults and visitor rejection do not poison an otherwise valid writer. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  cursor_fault = 1; CHECK(dml_txn_tag_list(tx, count_visit, &count, NULL) == DML_STORAGE_ERROR); cursor_fault = 0;
  cursor_count = 0; cursor_limit = 2;
  CHECK(dml_txn_tag_list(tx, count_visit, &count, NULL) == DML_STORAGE_ERROR); cursor_limit = 0;
  visits v = {.names = {"v1"}, .target = child, .fail = 1};
  CHECK(dml_txn_tag_list(tx, visit, &v, NULL) == DML_INVALID_ARGUMENT && v.count == 1);
  OK(dml_txn_tag_create(tx, text("z"), &child, NULL)); OK(dml_txn_commit(&tx, NULL));
}
static void damage(const char *root, int which) {
  char p[4096], clone[4096], name[30]; snprintf(name, sizeof(name), "damage-%d", which); path(p, root, name);
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id id = {{0}}, out, sentinel = {{0xa5}};
  OK(dml_repo_open(p, &(dml_repo_options){.create = true}, &repo, NULL)); OK(dml_repo_close(&repo, NULL));
  const char *key = which == 0 ? "refs/tags/bad/name" : "refs/tags/dangling";
  raw_put(p, key, id.bytes, which == 1 ? 3 : 16);
  OK(dml_repo_open(p, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_repo_integrity r; dml_repo_stats stats; OK(dml_txn_stats(tx, &stats, NULL));
  CHECK(stats.tags == (which != 0) && stats.unknown_malformed == (which == 0));
  OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL)); CHECK(r.refs == 1 && r.broken_refs == 1 && !r.invalid_entries);
  size_t count = 0; dml_status s = dml_txn_tag_list(tx, count_visit, &count, NULL);
  CHECK(s == (which == 2 ? DML_OK : DML_INTEGRITY_ERROR));
  out = sentinel;
  CHECK(dml_txn_tag_get(tx, text("dangling"), &out, NULL) == (which == 1 ? DML_INTEGRITY_ERROR : DML_NOT_FOUND));
  CHECK(same(out, sentinel)); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); size_t removed = 999;
  CHECK(dml_txn_collect_garbage(tx, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 999);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  snprintf(name, sizeof(name), "bad-clone-%d", which); path(clone, root, name);
  CHECK(dml_repo_compact(repo, clone, NULL) == DML_INTEGRITY_ERROR);
  if (which == 2) {
    /* A dangling tag can be deleted using its inspected raw ID. */
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    OK(dml_txn_tag_delete_expected(tx, text("dangling"), &id, NULL)); OK(dml_txn_commit(&tx, NULL)); clean(repo, 0, 0, 0);
  }
  OK(dml_repo_close(&repo, NULL));
}
static void damaged_target(const char *base, bool corrupt_commit) {
  char p[4096], clone[4096], key[80];
  path(p, base, corrupt_commit ? "bad-commit" : "bad-tree");
  path(clone, base, corrupt_commit ? "bad-commit-copy" : "bad-tree-copy");
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id out, sentinel = {{0xa5}};
  OK(dml_repo_open(p, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  OK(dml_txn_tag_create(tx, text("v1"), &root, NULL));
  OK(dml_txn_commit(&tx, NULL)); OK(dml_repo_close(&repo, NULL));
  const char *prefix = corrupt_commit ? "objects/commits/" : "objects/trees/";
  memcpy(key, prefix, strlen(prefix));
  OK(dml_object_id_format(corrupt_commit ? &root : &tree, key + strlen(prefix), NULL));
  raw_put(p, key, "bad", 3);
  OK(dml_repo_open(p, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  out = sentinel;
  CHECK(dml_txn_tag_get(tx, text("v1"), &out, NULL) == DML_INVALID_HEADER && same(out, sentinel));
  size_t count = 0; OK(dml_txn_tag_list(tx, count_visit, &count, NULL)); CHECK(count == 1);
  dml_repo_integrity r; OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL));
  CHECK(r.refs == 1 && r.invalid_objects == 1 && r.broken_refs == (size_t)corrupt_commit);
  CHECK(r.broken_reachable_edges == (size_t)!corrupt_commit); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  /* Target validation precedes occupied-name rejection and poisons the batch. */
  CHECK(dml_txn_tag_create(tx, text("v1"), &root, NULL) == DML_INVALID_HEADER);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); size_t removed = 999;
  CHECK(dml_txn_collect_garbage(tx, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 999);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  CHECK(dml_repo_compact(repo, clone, NULL) == DML_INTEGRITY_ERROR);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("v1"), &root, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_repo_close(&repo, NULL));
}
static void actual_map_full(const char *base) {
  char p[4096]; path(p, base, "map-full");
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(p, &(dml_repo_options){.create = true, .map_size = 1024u * 1024u}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  OK(dml_txn_ref_create(tx, text("main"), &root, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_status status = DML_OK; size_t n = 0;
  for (; n < 100000 && status == DML_OK; n++) {
    char name[129]; memset(name, 'x', 128); name[128] = '\0';
    char number_text[24]; int len = snprintf(number_text, sizeof(number_text), "%zu", n);
    CHECK(len > 0); memcpy(name, number_text, (size_t)len);
    status = dml_txn_tag_create(tx, text(name), &root, NULL);
  }
  CHECK(n > 1 && status == DML_MAP_FULL);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_repo_stats stats;
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.tags == 0 && stats.heads == 1 && stats.entries == 4);
  dml_txn_abort(&tx); clean(repo, 1, 2, 0); OK(dml_repo_close(&repo, NULL));
}
int main(int argc, char **argv) {
  CHECK(argc == 2); char source[4096], clone[4096], received[4096], wire[4096], frame[4096], scratch[4096];
  path(source, argv[1], "source"); path(clone, argv[1], "clone"); path(received, argv[1], "received");
  path(wire, argv[1], "wire"); path(frame, argv[1], "frame"); path(scratch, argv[1], "scratch");
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(source, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); dml_object_id datum = number(tx, 42);
  dml_object_id node = object(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, datum}});
  dml_object_id dag = object(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag = {node, NULL, 0}});
  dml_tree_entry entry = {text("data"), dag};
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {NULL, 0}}});
  dml_object_id child = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {&root, 1}}});
  OK(dml_txn_ref_create(tx, text("v1"), &root, NULL)); OK(dml_txn_tag_create(tx, text("v1"), &child, NULL));
  (void)number(tx, 43); OK(dml_txn_commit(&tx, NULL));
  boundaries(repo, root, child, tree); clean(repo, 3, 6, 1);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_ref_delete_expected(tx, text("v1"), &root, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("z"), &child, NULL));
  size_t removed; OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 1);
  dml_txn_abort(&tx); clean(repo, 3, 6, 1);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_ref_delete_expected(tx, text("v1"), &root, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("z"), &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 1); OK(dml_txn_commit(&tx, NULL));
  clean(repo, 1, 6, 0);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_repo_stats stats; dml_object_id out;
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.tags == 1 && stats.heads == 0 && stats.commits == 2 && !stats.unknown_malformed);
  CHECK(stats.entries == stats.schema + stats.datums + stats.nodes + stats.dags + stats.trees +
    stats.commits + stats.heads + stats.tags + stats.index + stats.tracking + stats.named_remotes + stats.push_receipts + stats.unknown_malformed);
  visits v = {.names = {"v1"}, .target = child}; OK(dml_txn_tag_list(tx, visit, &v, NULL)); CHECK(v.count == 1);
  OK(dml_txn_export_record_file(tx, DML_REC_COMMIT, &child, frame, NULL));
  CHECK(dml_repo_compact(repo, clone, NULL) == DML_INVALID_STATE); dml_txn_abort(&tx);
  OK(example_export_stream(repo, &child, wire, NULL));
  OK(dml_repo_compact(repo, clone, NULL)); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(clone, &repo, NULL));
  CHECK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL) == DML_INVALID_STATE && !tx);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); OK(dml_txn_tag_get(tx, text("v1"), &out, NULL)); CHECK(same(out, child));
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.tags == 1 && stats.heads == 0); dml_txn_abort(&tx); clean(repo, 1, 6, 0);
  OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(received, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_repo_import_file_staged(repo, wire, scratch, text("imported"), &out, NULL)); CHECK(same(out, child));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.tags == 0 && stats.heads == 1);
  CHECK(dml_txn_tag_get(tx, text("v1"), &out, NULL) == DML_NOT_FOUND); dml_txn_abort(&tx); clean(repo, 1, 6, 0);
  OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(source, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 6); dml_txn_abort(&tx); clean(repo, 1, 6, 0);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); OK(dml_txn_tag_delete_expected(tx, text("v1"), &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 6); OK(dml_txn_commit(&tx, NULL)); clean(repo, 0, 0, 0);
  OK(dml_repo_close(&repo, NULL));
  for (int i = 0; i < 3; i++) damage(argv[1], i);
  damaged_target(argv[1], false); damaged_target(argv[1], true);
  actual_map_full(argv[1]);
  puts("native local tags: passed"); return 0;
}

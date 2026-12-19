/* Native index/error boundaries. Fault state is confined to the test repo copy. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#include "../examples/transfer_stream.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "native_index_error:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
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
  dml_buffer b = {0}; dml_object_id id;
  OK(dml_object_encode(&in, &b, NULL));
  OK(dml_txn_put_object(tx, in.type, b.data, b.len, &id, NULL));
  dml_buffer_free(&b); return id;
}
static dml_object_id datum(dml_txn *tx, dml_datum_input in) {
  dml_buffer b = {0}; dml_object_id id;
  OK(dml_datum_encode(&in, &b, NULL)); OK(dml_txn_put_datum(tx, b.data, b.len, &id, NULL));
  dml_buffer_free(&b); return id;
}
static dml_object_id number(dml_txn *tx, int64_t n) {
  return datum(tx, (dml_datum_input){.kind = DML_DATUM_I64, .value.i64 = n});
}
static dml_object_id commit(dml_txn *tx, dml_object_id tree, const dml_object_id *parent) {
  return object(tx, (dml_object_input){.type = DML_REC_COMMIT,
    .value.commit = {tree, {parent, parent != NULL}}});
}
static dml_status count_visit(void *ctx, dml_bytes name, const dml_object_id *id, dml_error *e) {
  (void)name; (void)id; (void)e; ++*(size_t *)ctx; return DML_OK;
}
static dml_status reject_visit(void *ctx, dml_bytes name, const dml_object_id *id, dml_error *e) {
  (void)ctx; (void)name; (void)id; (void)e; return DML_INVALID_ARGUMENT;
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
static void index_boundaries(dml_repo *repo, dml_object_id base, dml_object_id child,
                              dml_object_id tree) {
  dml_txn *tx = NULL; dml_object_id out, sentinel = {{0xa5}}, missing = {{0}}; size_t count = 0;
  CHECK(dml_txn_index_create(NULL, text("same"), &base, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_index_update(NULL, text("same"), &base, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_index_delete_expected(NULL, text("same"), &base, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_index_get(NULL, text("same"), &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_index_list(NULL, count_visit, &count, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  CHECK(dml_txn_index_create(tx, text("x"), &base, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_index_update(tx, text("same"), &base, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_index_delete_expected(tx, text("same"), &base, NULL) == DML_INVALID_STATE);
  out = sentinel; CHECK(dml_txn_index_get(tx, text("missing"), &out, NULL) == DML_NOT_FOUND && same(out, sentinel));
  CHECK(dml_txn_index_get(tx, text("bad/name"), &out, NULL) == DML_INVALID_ARGUMENT && same(out, sentinel));
  CHECK(dml_txn_index_get(tx, text("same"), NULL, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_index_list(tx, NULL, NULL, NULL) == DML_INVALID_ARGUMENT); dml_txn_abort(&tx);
  const dml_status failures[] = {DML_INVALID_STATE, DML_INVALID_ARGUMENT, DML_NOT_FOUND,
    DML_NOT_FOUND, DML_INVALID_ARGUMENT, DML_NOT_FOUND, DML_NOT_FOUND, DML_NOT_FOUND,
    DML_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, DML_INVALID_STATE, DML_NOT_FOUND, DML_INVALID_ARGUMENT};
  for (int n = 0; n < 13; n++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); dml_object_id loose = number(tx, 100 + n);
    dml_status s;
    if (n == 0) s = dml_txn_index_create(tx, text("same"), &child, NULL);
    else if (n == 1) s = dml_txn_index_create(tx, text("bad/name"), &base, NULL);
    else if (n == 2) s = dml_txn_index_create(tx, text("x"), &missing, NULL);
    else if (n == 3) s = dml_txn_index_create(tx, text("x"), &tree, NULL);
    else if (n == 4) s = dml_txn_index_create(tx, text("x"), NULL, NULL);
    else if (n == 5) s = dml_txn_index_update(tx, text("missing"), &base, NULL);
    else if (n == 6) s = dml_txn_index_update(tx, text("same"), &missing, NULL);
    else if (n == 7) s = dml_txn_index_update(tx, text("same"), &tree, NULL);
    else if (n == 8) s = dml_txn_index_update(tx, text("same"), NULL, NULL);
    else if (n == 9) s = dml_txn_index_update(tx, text("bad/name"), &base, NULL);
    else if (n == 10) s = dml_txn_index_delete_expected(tx, text("same"), &base, NULL);
    else if (n == 11) s = dml_txn_index_delete_expected(tx, text("missing"), &child, NULL);
    else s = dml_txn_index_delete_expected(tx, text("same"), NULL, NULL);
    CHECK(s == failures[n] && dml_txn_commit(&tx, NULL) == DML_INVALID_STATE && !tx);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_buffer b = {0};
    CHECK(dml_txn_get_datum(tx, &loose, &b, NULL) == DML_NOT_FOUND);
    OK(dml_txn_index_get(tx, text("same"), &out, NULL)); CHECK(same(out, child)); dml_txn_abort(&tx);
  }
  for (int n = 0; n < 3; n++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); OK(dml_txn_index_create(tx, text("prior"), &base, NULL));
    put_fault = n < 2; del_fault = n == 2;
    dml_status s = n == 0 ? dml_txn_index_create(tx, text("x"), &base, NULL)
      : n == 1 ? dml_txn_index_update(tx, text("same"), &base, NULL)
      : dml_txn_index_delete_expected(tx, text("same"), &child, NULL);
    put_fault = del_fault = 0; CHECK(s == DML_MAP_FULL && dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
    OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
    CHECK(dml_txn_index_get(tx, text("prior"), &out, NULL) == DML_NOT_FOUND);
    OK(dml_txn_index_get(tx, text("same"), &out, NULL)); CHECK(same(out, child)); dml_txn_abort(&tx);
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_index_update(tx, text("same"), &base, NULL));
  CHECK(dml_txn_index_delete_expected(tx, text("same"), &child, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  cursor_fault = 1; CHECK(dml_txn_index_list(tx, count_visit, &count, NULL) == DML_STORAGE_ERROR); cursor_fault = 0;
  cursor_count = 0; cursor_limit = 2;
  CHECK(dml_txn_index_list(tx, count_visit, &count, NULL) == DML_STORAGE_ERROR); cursor_limit = 0;
  CHECK(dml_txn_index_list(tx, reject_visit, NULL, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_index_update(tx, text("same"), &base, NULL));
  OK(dml_txn_index_update(tx, text("same"), &child, NULL)); OK(dml_txn_commit(&tx, NULL));
}
static void index_damage(const char *root, int n) {
  char p[4096], clone[4096], name[40]; snprintf(name, sizeof(name), "index-damage-%d", n); path(p, root, name);
  snprintf(name, sizeof(name), "index-bad-copy-%d", n); path(clone, root, name);
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_object_id id = {{0}}, out;
  OK(dml_repo_open(p, &(dml_repo_options){.create = true}, &repo, NULL)); OK(dml_repo_close(&repo, NULL));
  raw_put(p, n == 0 ? "refs/index/bad/name" : "refs/index/dangling", id.bytes, n == 1 ? 3 : 16);
  OK(dml_repo_open(p, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_repo_stats stats; dml_repo_integrity r; OK(dml_txn_stats(tx, &stats, NULL));
  CHECK(stats.index == (size_t)(n != 0) && stats.unknown_malformed == (size_t)(n == 0));
  OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL)); CHECK(r.refs == 1 && r.broken_refs == 1 && !r.invalid_entries);
  size_t count = 0; CHECK(dml_txn_index_list(tx, count_visit, &count, NULL) == (n == 2 ? DML_OK : DML_INTEGRITY_ERROR));
  CHECK(dml_txn_index_get(tx, text("dangling"), &out, NULL) == (n == 1 ? DML_INTEGRITY_ERROR : DML_NOT_FOUND));
  dml_txn_abort(&tx); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); size_t removed = 999;
  CHECK(dml_txn_collect_garbage(tx, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 999);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  CHECK(dml_repo_compact(repo, clone, NULL) == DML_INTEGRITY_ERROR);
  if (n == 2) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
    OK(dml_txn_index_delete_expected(tx, text("dangling"), &id, NULL)); OK(dml_txn_commit(&tx, NULL)); clean(repo, 0, 0, 0);
  }
  OK(dml_repo_close(&repo, NULL));
}
static void codecs(void) {
  dml_object_id id = {{0xa5}}, out; dml_buffer b = {0}; dml_datum_view v;
  dml_datum_input in = {.kind = DML_DATUM_ERROR, .value.target = id};
  OK(dml_datum_encode(&in, &b, NULL)); CHECK(b.len == 56 && b.data[20] == 11 && b.data[24] == 16 && b.data[32] == 40);
  OK(dml_datum_decode(b.data, b.len, &v, NULL)); CHECK(v.kind == DML_DATUM_ERROR && v.count == 1 && v.payload_len == 16);
  OK(dml_datum_view_id(&v, 0, &out, NULL)); CHECK(same(id, out));
  CHECK(dml_datum_view_id(&v, 1, &out, NULL) == DML_INVALID_ARGUMENT);
  /* Keep envelope/payload bounds self-consistent so the unary-width rule rejects. */
  b.data[8] = 55; b.data[24] = 15; CHECK(dml_record_validate(b.data, 55, NULL) == DML_INVALID_PAYLOAD);
  b.data[8] = 56; b.data[24] = 16; b.data[20] = DML_DATUM_MULTISET + 1; CHECK(dml_record_validate(b.data, 56, NULL) == DML_INVALID_KIND);
  dml_buffer_free(&b);
}
/* A correctly hashed/encoded graph with a semantically wrong error-node target. */
static void bad_error_graph(const char *root, bool reachable) {
  char p[4096], clone[4096], wire[4096], scratch[4096], key[80];
  path(p, root, reachable ? "error-reachable" : "error-detached");
  path(clone, root, reachable ? "error-bad-copy-r" : "error-bad-copy-d");
  path(wire, root, reachable ? "bad-r.dmll" : "bad-d.dmll");
  path(scratch, root, reachable ? "bad-r.scratch" : "bad-d.scratch");
  dml_repo *repo = NULL; dml_txn *tx = NULL; dml_buffer records[5] = {{0}}; dml_object_id ids[5];
  OK(dml_repo_open(p, &(dml_repo_options){.create = true}, &repo, NULL));
  dml_datum_input plain = {.kind = DML_DATUM_I64, .value.i64 = 42};
  OK(dml_datum_encode(&plain, &records[0], NULL)); OK(dml_datum_id(records[0].data, records[0].len, &ids[0], NULL));
  dml_object_input in = {.type = DML_REC_NODE, .value.node = {DML_NODE_ERROR, ids[0]}};
  OK(dml_object_encode(&in, &records[1], NULL)); OK(dml_object_id_compute(records[1].data, records[1].len, &ids[1], NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  (void)number(tx, 42); dml_object_id sentinel = {{0xa5}}, out = sentinel;
  /* Put may return the computed content ID before reference validation fails. */
  CHECK(dml_txn_put_object(tx, DML_REC_NODE, records[1].data, records[1].len, &out, NULL) == DML_INVALID_KIND);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); clean(repo, 0, 0, 0);
  in = (dml_object_input){.type = DML_REC_DAG, .value.dag.root = ids[1]};
  OK(dml_object_encode(&in, &records[2], NULL)); OK(dml_object_id_compute(records[2].data, records[2].len, &ids[2], NULL));
  dml_tree_entry entry = {text("bad"), ids[2]};
  in = (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}};
  OK(dml_object_encode(&in, &records[3], NULL)); OK(dml_object_id_compute(records[3].data, records[3].len, &ids[3], NULL));
  in = (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = ids[3]};
  OK(dml_object_encode(&in, &records[4], NULL)); OK(dml_object_id_compute(records[4].data, records[4].len, &ids[4], NULL));
  FILE *f = fopen(wire, "wb"); CHECK(f != NULL); uint8_t header[40] = {'D','M','L','L',1,0,0,0,1};
  memcpy(header + 24, ids[4].bytes, 16); header[16] = 5; CHECK(fwrite(header, 1, sizeof(header), f) == sizeof(header));
  for (size_t n = 0; n < 5; n++) {
    uint8_t frame[24] = {0}; stream_le(frame, DML_REC_DATUM + n, 2); stream_le(frame + 4, records[n].len, 4);
    memcpy(frame + 8, ids[n].bytes, 16); CHECK(fwrite(frame, 1, 24, f) == 24);
    CHECK(fwrite(records[n].data, 1, records[n].len, f) == records[n].len);
  }
  CHECK(fclose(f) == 0); out = sentinel;
  CHECK(dml_repo_import_file_staged(repo, wire, scratch, text("new"), &out, NULL) == DML_INVALID_KIND && same(out, sentinel));
  clean(repo, 0, 0, 0); OK(dml_repo_close(&repo, NULL));
  const char *families[] = {"objects/datums/", "objects/nodes/", "objects/dags/", "objects/trees/", "objects/commits/"};
  for (size_t n = 0; n < 5; n++) {
    memcpy(key, families[n], strlen(families[n])); OK(dml_object_id_format(&ids[n], key + strlen(families[n]), NULL));
    raw_put(p, key, records[n].data, records[n].len); dml_buffer_free(&records[n]);
  }
  if (reachable) raw_put(p, "refs/index/run", ids[4].bytes, 16);
  OK(dml_repo_open(p, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_buffer b = {0}; CHECK(dml_txn_get_object(tx, DML_REC_NODE, &ids[1], &b, NULL) == DML_INVALID_KIND && !b.data);
  dml_repo_integrity r; OK(dml_txn_check_integrity(tx, &r, NULL, NULL, NULL));
  CHECK(!r.invalid_objects && !r.invalid_entries && !r.broken_refs);
  CHECK(r.broken_reachable_edges == (size_t)reachable && r.broken_unreachable_edges == (size_t)!reachable);
  dml_txn_abort(&tx); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); size_t removed = 999;
  CHECK(dml_txn_collect_garbage(tx, &removed, NULL) == DML_INTEGRITY_ERROR && removed == 999);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  CHECK(dml_repo_compact(repo, clone, NULL) == DML_INTEGRITY_ERROR);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_tracking_ref_advance_expected(tx, text("origin"), text("bad"), &ids[4], NULL, NULL));
  OK(dml_txn_commit(&tx, NULL));
  CHECK(dml_repo_apply_tracking(repo, text("origin"), text("bad"), &ids[4], text("main"), NULL, NULL) == DML_INVALID_KIND);
  OK(dml_repo_close(&repo, NULL));
}
static void actual_map_full(const char *root) {
  char p[4096]; path(p, root, "map-full"); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(p, &(dml_repo_options){.create = true, .map_size = 1024u * 1024u}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE}), base = commit(tx, tree, NULL);
  OK(dml_txn_ref_create(tx, text("main"), &base, NULL)); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); dml_status s = DML_OK; size_t n = 0;
  while (n < 100000 && s == DML_OK) {
    char name[129], number_text[24]; memset(name, 'x', 128); name[128] = 0;
    int len = snprintf(number_text, sizeof(number_text), "%zu", n++); CHECK(len > 0); memcpy(name, number_text, (size_t)len);
    s = dml_txn_index_create(tx, text(name), &base, NULL);
  }
  CHECK(n > 1 && s == DML_MAP_FULL && dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_repo_stats stats;
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.index == 0 && stats.heads == 1 && stats.entries == 4);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
}
int main(int argc, char **argv) {
  CHECK(argc == 2); codecs(); char p[4096], clone[4096], wire[4096], scratch[4096], receiver[4096];
  path(p, argv[1], "source"); path(clone, argv[1], "clone"); path(wire, argv[1], "good.dmll");
  path(scratch, argv[1], "scratch"); path(receiver, argv[1], "receiver");
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(p, &(dml_repo_options){.create = true}, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id empty = object(tx, (dml_object_input){.type = DML_REC_TREE}), base = commit(tx, empty, NULL);
  dml_object_id plain = number(tx, 42);
  dml_object_id err = datum(tx, (dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = plain});
  dml_object_id outer = datum(tx, (dml_datum_input){.kind = DML_DATUM_ERROR, .value.target = err});
  dml_object_id node = object(tx, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_ERROR, outer}});
  dml_object_id dag = object(tx, (dml_object_input){.type = DML_REC_DAG, .value.dag.root = node});
  dml_tree_entry entry = {text("error"), dag};
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id child = commit(tx, tree, &base); (void)number(tx, 43);
  OK(dml_txn_ref_create(tx, text("same"), &base, NULL)); OK(dml_txn_tag_create(tx, text("same"), &base, NULL));
  OK(dml_txn_tracking_ref_advance_expected(tx, text("same"), text("same"), &base, NULL, NULL));
  OK(dml_txn_index_create(tx, text("same"), &child, NULL)); OK(dml_txn_commit(&tx, NULL));
  index_boundaries(repo, base, child, tree); clean(repo, 4, 9, 1);
  /* ERROR is unary, but its child still must resolve in the datum keyspace. */
  for (int n = 0; n < 2; n++) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); (void)number(tx, 1000 + n);
    dml_datum_input invalid = {.kind = DML_DATUM_ERROR, .value.target = n == 0 ? (dml_object_id){{0}} : tree};
    dml_buffer packed = {0}; dml_object_id unused;
    OK(dml_datum_encode(&invalid, &packed, NULL));
    CHECK(dml_txn_put_datum(tx, packed.data, packed.len, &unused, NULL) == DML_INVALID_KIND);
    dml_buffer_free(&packed); CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE);
  }
  clean(repo, 4, 9, 1);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  /* An index with the same name cannot block a named-remote definition. */
  OK(dml_txn_index_create(tx, text("isolated"), &child, NULL));
  OK(dml_txn_remote_create(tx, text("isolated"), text("filesystem"), text("A"), NULL));
  OK(dml_txn_remote_delete_expected(tx, text("isolated"), text("filesystem"), text("A"), NULL));
  OK(dml_txn_index_delete_expected(tx, text("isolated"), &child, NULL));
  OK(dml_txn_ref_delete_expected(tx, text("same"), &base, NULL));
  OK(dml_txn_tag_delete_expected(tx, text("same"), &base, NULL));
  OK(dml_txn_tracking_ref_delete_expected(tx, text("same"), text("same"), &base, NULL));
  size_t removed; OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 1); OK(dml_txn_commit(&tx, NULL)); clean(repo, 1, 9, 0);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); dml_repo_stats stats; dml_object_id out;
  OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.index == 1 && !stats.heads && !stats.tags && !stats.tracking && stats.datums == 3);
  size_t count = 0; OK(dml_txn_ref_list(tx, count_visit, &count, NULL)); OK(dml_txn_tag_list(tx, count_visit, &count, NULL)); CHECK(count == 0);
  OK(dml_txn_index_list(tx, count_visit, &count, NULL)); CHECK(count == 1); dml_txn_abort(&tx);
  OK(example_export_stream(repo, &child, wire, NULL)); OK(dml_repo_compact(repo, clone, NULL)); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(clone, &repo, NULL)); clean(repo, 1, 9, 0);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); OK(dml_txn_index_get(tx, text("same"), &out, NULL)); CHECK(same(out, child));
  dml_buffer b = {0}; OK(dml_txn_get_object(tx, DML_REC_NODE, &node, &b, NULL)); dml_buffer_free(&b); dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(receiver, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_repo_import_file_staged(repo, wire, scratch, text("received"), &out, NULL)); CHECK(same(out, child)); clean(repo, 1, 9, 0);
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); OK(dml_txn_stats(tx, &stats, NULL)); CHECK(stats.index == 0);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(p, NULL, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  OK(dml_txn_index_delete_expected(tx, text("same"), &child, NULL)); OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 9);
  dml_txn_abort(&tx); clean(repo, 1, 9, 0);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL)); OK(dml_txn_index_delete_expected(tx, text("same"), &child, NULL));
  OK(dml_txn_collect_garbage(tx, &removed, NULL)); CHECK(removed == 9); OK(dml_txn_commit(&tx, NULL)); clean(repo, 0, 0, 0); OK(dml_repo_close(&repo, NULL));
  for (int n = 0; n < 3; n++) index_damage(argv[1], n);
  bad_error_graph(argv[1], false); bad_error_graph(argv[1], true); actual_map_full(argv[1]);
  puts("native index/error boundaries: passed"); return 0;
}

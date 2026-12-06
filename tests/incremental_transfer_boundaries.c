#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#include "../src/sha256.h"
#include "../examples/transfer_stream.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static const dml_bytes head = {(const uint8_t *)"main", 4};
static const dml_bytes operation = {(const uint8_t *)"incremental", 11};
static void path(char *out, size_t n, const char *base, const char *name) {
  int len = snprintf(out, n, "%s/%s", base, name); CHECK(len > 0 && (size_t)len < n);
}
static dml_repo *open_repo(const char *path) {
  dml_repo *repo = NULL;
  const dml_repo_options options = {.create = true, .map_size = 128u << 20};
  OK(dml_repo_open(path, &options, &repo, NULL)); return repo;
}
static dml_object_id object(dml_txn *txn, dml_object_input input) {
  dml_buffer record = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &record, NULL));
  OK(dml_txn_put_object(txn, input.type, record.data, record.len, &id, NULL));
  dml_buffer_free(&record); return id;
}
static uint8_t *bytes(const char *path, size_t *len) {
  FILE *file = fopen(path, "rb"); CHECK(file != NULL);
  CHECK(fseek(file, 0, SEEK_END) == 0); long n = ftell(file); CHECK(n >= 0);
  *len = (size_t)n; CHECK(fseek(file, 0, SEEK_SET) == 0);
  uint8_t *data = malloc(*len); CHECK(data != NULL);
  CHECK(fread(data, 1, *len, file) == *len); CHECK(fclose(file) == 0); return data;
}
static void absent(const char *path) {
  FILE *file = fopen(path, "rb"); CHECK(file == NULL);
}
static void frame(dml_txn *txn, dml_record_type type, const dml_object_id *id, const char *path) {
  OK(dml_txn_export_record_file(txn, type, id, path, NULL));
  size_t n; uint8_t *data = bytes(path, &n); dml_buffer packed = {0};
  if (type == DML_REC_DATUM) OK(dml_txn_get_datum(txn, id, &packed, NULL));
  else OK(dml_txn_get_object(txn, type, id, &packed, NULL));
  CHECK(n == packed.len + 24 && data[0] == type && data[1] == 0 && data[2] == 0 && data[3] == 0);
  uint32_t length = (uint32_t)data[4] | (uint32_t)data[5] << 8 | (uint32_t)data[6] << 16 | (uint32_t)data[7] << 24;
  CHECK(length == packed.len && memcmp(data + 8, id->bytes, 16) == 0);
  CHECK(memcmp(data + 24, packed.data, packed.len) == 0);
  CHECK(dml_txn_export_record_file(txn, type, id, path, NULL) == DML_STORAGE_ERROR);
  size_t after_n; uint8_t *after = bytes(path, &after_n);
  CHECK(after_n == n && memcmp(after, data, n) == 0);
  free(after); free(data); dml_buffer_free(&packed);
}
static size_t count(dml_repo *repo, size_t refs) {
  dml_txn *txn = NULL; dml_repo_integrity report;
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  CHECK(report.refs == refs && report.invalid_entries == 0 && report.invalid_objects == 0);
  CHECK(report.broken_refs == 0 && report.broken_reachable_edges == 0 && report.broken_unreachable_edges == 0);
  dml_txn_abort(&txn); return report.reachable_objects + report.intact_unreachable_objects;
}
static void alter_native(const char *path, dml_record_type type, const dml_object_id *id, bool remove_record) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_set_mapsize(env, 128u << 20) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &db) == MDB_SUCCESS);
  char key[64]; const char *prefix = type == DML_REC_DATUM ? "objects/datums/" : "objects/nodes/";
  size_t prefix_size = strlen(prefix); memcpy(key, prefix, prefix_size);
  OK(dml_object_id_format(id, key + prefix_size, NULL));
  MDB_val k = {prefix_size + 32, key}, value;
  CHECK(mdb_get(txn, db, &k, &value) == MDB_SUCCESS);
  if (remove_record) CHECK(mdb_del(txn, db, &k, NULL) == MDB_SUCCESS);
  else {
    uint8_t *copy = malloc(value.mv_size); CHECK(copy != NULL);
    memcpy(copy, value.mv_data, value.mv_size); copy[value.mv_size - 1] ^= 1;
    MDB_val replacement = {value.mv_size, copy}; CHECK(mdb_put(txn, db, &k, &replacement, 0) == MDB_SUCCESS);
    free(copy);
  }
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS); mdb_env_close(env);
}
static void check_receipt(const char *path, const dml_object_id *root, const uint8_t *digest) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, MDB_RDONLY, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, MDB_RDONLY, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &db) == MDB_SUCCESS);
  const char key[] = "meta/push-receipts/incremental";
  MDB_val k = {sizeof(key) - 1, (void *)key}, value;
  CHECK(mdb_get(txn, db, &k, &value) == MDB_SUCCESS);
  /* Independent version-1 layout: absent expectation, root, digest, head. */
  uint8_t expected[74] = {'D', 'M', 'L', 'P', 1, 0};
  memcpy(expected + 22, root->bytes, 16); memcpy(expected + 38, digest, 32);
  memcpy(expected + 70, "main", 4);
  CHECK(value.mv_size == sizeof(expected) && memcmp(value.mv_data, expected, sizeof(expected)) == 0);
  mdb_txn_abort(txn); mdb_env_close(env);
}
static void receipt_version(const char *path, uint8_t version) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &db) == MDB_SUCCESS);
  const char key[] = "meta/push-receipts/incremental";
  MDB_val k = {sizeof(key) - 1, (void *)key}, value;
  CHECK(mdb_get(txn, db, &k, &value) == MDB_SUCCESS);
  uint8_t *copy = malloc(value.mv_size); CHECK(copy != NULL);
  memcpy(copy, value.mv_data, value.mv_size); copy[4] = version;
  MDB_val replacement = {value.mv_size, copy};
  CHECK(mdb_put(txn, db, &k, &replacement, 0) == MDB_SUCCESS); free(copy);
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS); mdb_env_close(env);
}
static void sentinel(const dml_object_id *id) {
  for (size_t i = 0; i < sizeof(id->bytes); ++i) CHECK(id->bytes[i] == 0xa5);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  char source[4096], dest[4096], wire[4096], scratch[4096], output[4096], oversized[4096];
  path(source, sizeof(source), argv[1], "source"); path(dest, sizeof(dest), argv[1], "dest");
  path(wire, sizeof(wire), argv[1], "wire"); path(scratch, sizeof(scratch), argv[1], "scratch");
  path(output, sizeof(output), argv[1], "frame"); path(oversized, sizeof(oversized), argv[1], "oversized");
  dml_repo *a = open_repo(source), *b = open_repo(dest); dml_txn *txn = NULL;
  OK(dml_txn_begin(a, DML_TXN_WRITE, &txn, NULL));
  dml_buffer packed = {0}; dml_object_id ids[5];
  const dml_datum_input datum = {.kind = DML_DATUM_I64, .value.i64 = 42};
  OK(dml_datum_encode(&datum, &packed, NULL));
  OK(dml_txn_put_datum(txn, packed.data, packed.len, &ids[0], NULL)); dml_buffer_free(&packed);
  ids[1] = object(txn, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, ids[0]}});
  ids[2] = object(txn, (dml_object_input){.type = DML_REC_DAG, .value.dag.root = ids[1]});
  dml_tree_entry entry = {{(const uint8_t *)"value", 5}, ids[2]};
  ids[3] = object(txn, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  ids[4] = object(txn, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = ids[3]});
  OK(dml_txn_ref_create(txn, head, &ids[4], NULL));
  CHECK(dml_txn_export_record_file(txn, DML_REC_DATUM, &ids[0], output, NULL) == DML_INVALID_STATE);
  absent(output); OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_record_file(NULL, DML_REC_DATUM, &ids[0], output, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_export_record_file(txn, DML_REC_META, &ids[0], output, NULL) == DML_INVALID_KIND);
  CHECK(dml_txn_export_record_file(txn, DML_REC_DATUM, NULL, output, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_export_record_file(txn, DML_REC_DATUM, &ids[0], "", NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_export_record_file(txn, DML_REC_NODE, &ids[0], output, NULL) == DML_NOT_FOUND);
  absent(output);
  for (size_t i = 0; i < 5; ++i) {
    frame(txn, (dml_record_type)(DML_REC_DATUM + i), &ids[i], output); CHECK(remove(output) == 0);
  }
  dml_txn_abort(&txn);
  dml_object_id selected;
  OK(example_export_stream(a, &ids[4], wire, NULL));
  /* Pin one old read snapshot, then collect in a writer on the same handle.
   * Materialization still sees its own snapshot; completed files outlive it. */
  OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  dml_txn *writer = NULL; size_t removed;
  OK(dml_txn_begin(a, DML_TXN_WRITE, &writer, NULL));
  OK(dml_txn_ref_delete_expected(writer, head, &ids[4], NULL));
  OK(dml_txn_collect_garbage(writer, &removed, NULL)); CHECK(removed == 5);
  OK(dml_txn_commit(&writer, NULL));
  frame(txn, DML_REC_DATUM, &ids[0], output); dml_txn_abort(&txn);
  OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_record_file(txn, DML_REC_DATUM, &ids[0], oversized, NULL) == DML_NOT_FOUND);
  absent(oversized); dml_txn_abort(&txn); CHECK(count(a, 0) == 0);
  size_t frame_size; uint8_t *saved_frame = bytes(output, &frame_size); CHECK(frame_size > 24); free(saved_frame);
  /* A legitimate oversized native record is refused before copying, and a
   * small parent can be exported record-locally without visiting that child. */
  OK(dml_txn_begin(a, DML_TXN_WRITE, &txn, NULL));
  uint8_t *payload = calloc((16u << 20) + 1, 1); CHECK(payload != NULL);
  const dml_datum_input huge = {.kind = DML_DATUM_BYTES, .value.bytes = {payload, (16u << 20) + 1}};
  OK(dml_datum_encode(&huge, &packed, NULL)); free(payload); dml_object_id huge_id;
  OK(dml_txn_put_datum(txn, packed.data, packed.len, &huge_id, NULL)); dml_buffer_free(&packed);
  dml_object_id parent = object(txn, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, huge_id}});
  OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_record_file(txn, DML_REC_DATUM, &huge_id, oversized, NULL) == DML_INVALID_BOUNDS);
  absent(oversized); OK(dml_txn_export_record_file(txn, DML_REC_NODE, &parent, oversized, NULL));
  CHECK(remove(oversized) == 0); dml_txn_abort(&txn);
  OK(dml_repo_close(&a, NULL));
  alter_native(source, DML_REC_DATUM, &huge_id, true);
  a = open_repo(source); OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_export_record_file(txn, DML_REC_NODE, &parent, oversized, NULL));
  CHECK(dml_txn_get_object(txn, DML_REC_NODE, &parent, &packed, NULL) == DML_NOT_FOUND);
  CHECK(remove(oversized) == 0); dml_txn_abort(&txn); OK(dml_repo_close(&a, NULL));
  alter_native(source, DML_REC_NODE, &parent, false);
  a = open_repo(source); OK(dml_txn_begin(a, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_export_record_file(txn, DML_REC_NODE, &parent, oversized, NULL) == DML_INTEGRITY_ERROR);
  absent(oversized); dml_txn_abort(&txn);
  /* DMLP version 1 binds the exact guarded intent and survives object collection. */
  size_t n; uint8_t *stream = bytes(wire, &n); uint8_t hash[DML_SHA256_SIZE]; dml_sha256(stream, n, hash); free(stream);
  const dml_bytes digest = {hash, sizeof(hash)};
  OK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, &selected, NULL));
  CHECK(count(b, 1) == 5);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, &selected, NULL));
  memset(&selected, 0xa5, sizeof(selected));
  CHECK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, &ids[4], operation, &selected, NULL) == DML_INVALID_STATE); sentinel(&selected);
  OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_ref_delete_expected(txn, head, &ids[4], NULL));
  OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 5); OK(dml_txn_commit(&txn, NULL));
  CHECK(count(b, 0) == 0);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, &selected, NULL));
  OK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, &selected, NULL));
  CHECK(count(b, 0) == 0);
  OK(dml_repo_close(&a, NULL)); OK(dml_repo_close(&b, NULL));
  check_receipt(dest, &ids[4], hash);
  const uint8_t unsupported[] = {0, 2, 3, 4};
  for (size_t i = 0; i < sizeof(unsupported); ++i) {
    receipt_version(dest, unsupported[i]); b = open_repo(dest);
    memset(&selected, 0xa5, sizeof(selected));
    CHECK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    CHECK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    dml_repo_integrity report;
    OK(dml_txn_begin(b, DML_TXN_READ, &txn, NULL));
    OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
    CHECK(report.invalid_entries == 1); dml_txn_abort(&txn);
    OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL)); removed = 123456789;
    CHECK(dml_txn_collect_garbage(txn, &removed, NULL) == DML_INTEGRITY_ERROR);
    CHECK(removed == 123456789); dml_txn_abort(&txn); OK(dml_repo_close(&b, NULL));
  }
  receipt_version(dest, 1); b = open_repo(dest); CHECK(count(b, 0) == 0);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, &selected, NULL));
  CHECK(memcmp(selected.bytes, ids[4].bytes, sizeof(selected.bytes)) == 0);
  OK(dml_repo_close(&b, NULL));
  check_receipt(dest, &ids[4], hash);
  puts("bounded typed-frame export, snapshot/GC race, durable external bytes and version-1-only DMLP receipts passed");
  return 0;
}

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
  const char *prefixes[] = {"objects/datums/", "objects/nodes/", "objects/dags/", "objects/trees/", "objects/commits/"};
  CHECK(type >= DML_REC_DATUM && type <= DML_REC_COMMIT);
  char key[64]; const char *prefix = prefixes[type - DML_REC_DATUM];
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
/* Independent DMLP v1 fixture: one main descriptor, not the production codec. */
static void golden_receipt(uint8_t expected[122], const dml_object_id *root, const uint8_t *digest) {
  memset(expected, 0, 122); memcpy(expected, "DMLP\1\1", 6); expected[6] = 1;
  memcpy(expected + 48, digest, 32); expected[82] = 4; memcpy(expected + 84, "main", 4);
  expected[105] = 1; memcpy(expected + 106, root->bytes, 16);
  dml_sha256(expected + 80, 42, expected + 16);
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
  uint8_t expected[122]; golden_receipt(expected, root, digest);
  CHECK(value.mv_size == sizeof(expected) && memcmp(value.mv_data, expected, sizeof(expected)) == 0);
  mdb_txn_abort(txn); mdb_env_close(env);
}
static void malformed_receipt_key(const char *path, const char *suffix, bool add) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &db) == MDB_SUCCESS);
  char key[256]; int length = snprintf(key, sizeof(key), "meta/push-receipts/%s", suffix);
  CHECK(length > 0 && (size_t)length < sizeof(key)); MDB_val bad = {(size_t)length, key};
  if (add) {
    const char source[] = "meta/push-receipts/incremental2";
    MDB_val k = {sizeof(source) - 1, (void *)source}, value;
    CHECK(mdb_get(txn, db, &k, &value) == MDB_SUCCESS);
    CHECK(mdb_put(txn, db, &bad, &value, 0) == MDB_SUCCESS);
  } else CHECK(mdb_del(txn, db, &bad, NULL) == MDB_SUCCESS);
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS); mdb_env_close(env);
}
static void receipt_byte(const char *path, size_t offset, uint8_t byte) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &db) == MDB_SUCCESS);
  const char key[] = "meta/push-receipts/incremental";
  MDB_val k = {sizeof(key) - 1, (void *)key}, value;
  CHECK(mdb_get(txn, db, &k, &value) == MDB_SUCCESS);
  uint8_t *copy = malloc(value.mv_size); CHECK(copy != NULL);
  CHECK(offset < value.mv_size); memcpy(copy, value.mv_data, value.mv_size); copy[offset] = byte;
  if (offset >= 80) dml_sha256(copy + 80, value.mv_size - 80, copy + 16);
  MDB_val replacement = {value.mv_size, copy};
  CHECK(mdb_put(txn, db, &k, &replacement, 0) == MDB_SUCCESS); free(copy);
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS); mdb_env_close(env);
}
static void receipt_version(const char *path, uint8_t version) { receipt_byte(path, 4, version); }
typedef struct { size_t count; dml_status stop; } receipt_visits;
static dml_status visit_receipt(void *context, dml_bytes id, dml_bytes receipt, dml_error *error) {
  receipt_visits *visits = context;
  CHECK(id.len >= operation.len && memcmp(id.data, operation.data, operation.len) == 0);
  CHECK(receipt.len == 122 && memcmp(receipt.data, "DMLP\1\1", 6) == 0);
  ++visits->count;
  if (visits->stop != DML_OK && error != NULL) *error = (dml_error){.code = visits->stop, .native_code = 123};
  return visits->stop;
}
static void receipt_admin(dml_repo *repo, const char *wire, const char *scratch,
                           const dml_object_id *root, dml_bytes digest) {
  const dml_bytes neighbor = {(const uint8_t *)"incremental2", 12};
  const dml_bytes missing = {(const uint8_t *)"missing", 7};
  dml_object_id out; dml_buffer a = {0}, b = {0}; dml_txn *txn = NULL, *reader = NULL;
  receipt_visits visits = {0}; dml_error error = {0};
  CHECK(dml_txn_push_receipt_get(NULL, operation, &a, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_push_receipt_list(NULL, visit_receipt, &visits, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_push_receipt_delete_expected(NULL, operation, (dml_bytes){0}, NULL) == DML_INVALID_STATE);
  /* Create an adjacent ID through the real API, then remove all graph state. */
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, NULL, neighbor, false, 0, 0, &out, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); size_t removed;
  OK(dml_txn_ref_delete_expected(txn, head, root, NULL));
  OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 5); OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_push_receipt_get(txn, operation, NULL, NULL) == DML_INVALID_ARGUMENT);
  dml_buffer occupied = {(uint8_t *)"owned", 5};
  CHECK(dml_txn_push_receipt_get(txn, operation, &occupied, NULL) == DML_INVALID_ARGUMENT);
  CHECK(occupied.len == 5 && memcmp(occupied.data, "owned", 5) == 0);
  CHECK(dml_txn_push_receipt_get(txn, (dml_bytes){(const uint8_t *)"bad/name", 8}, &a, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_push_receipt_get(txn, missing, &a, NULL) == DML_NOT_FOUND && a.data == NULL && a.len == 0);
  CHECK(dml_txn_push_receipt_list(txn, NULL, &visits, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_push_receipt_get(txn, operation, &a, NULL));
  OK(dml_txn_push_receipt_get(txn, neighbor, &b, NULL));
  CHECK(a.len == b.len && memcmp(a.data, b.data, a.len) == 0);
  OK(dml_txn_push_receipt_list(txn, visit_receipt, &visits, NULL)); CHECK(visits.count == 2);
  visits = (receipt_visits){.stop = DML_STORAGE_ERROR};
  CHECK(dml_txn_push_receipt_list(txn, visit_receipt, &visits, &error) == DML_STORAGE_ERROR);
  CHECK(visits.count == 1 && error.native_code == 123);
  OK(dml_txn_commit(&txn, NULL)); /* Failed reads must not poison writes. */
  const dml_bytes guard = {a.data, a.len};
  OK(dml_txn_begin(repo, DML_TXN_READ, &reader, NULL));
  CHECK(dml_txn_push_receipt_delete_expected(reader, operation, guard, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_delete_expected(txn, operation, guard, NULL));
  dml_buffer absent_value = {0};
  CHECK(dml_txn_push_receipt_get(txn, operation, &absent_value, NULL) == DML_NOT_FOUND);
  dml_txn_abort(&txn); /* Explicit abort restores the receipt. */
  for (size_t which = 0; which < 3; ++which) {
    OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
    OK(dml_txn_push_receipt_delete_expected(txn, operation, guard, NULL));
    b.data[48] ^= 1; /* Different valid stream identity. */
    dml_status status = dml_txn_push_receipt_delete_expected(txn, which == 2 ? missing : neighbor,
      which == 0 ? (dml_bytes){0} : (dml_bytes){b.data, b.len}, NULL);
    CHECK(status == (which == 0 ? DML_INVALID_ARGUMENT : which == 1 ? DML_INVALID_STATE : DML_NOT_FOUND));
    b.data[48] ^= 1;
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, operation, head, NULL, root, digest, false, &out, NULL) == DML_INVALID_STATE);
    /* Lookup is blocked by the active read snapshot, not by metadata state. */
  }
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_delete_expected(txn, operation, guard, NULL)); OK(dml_txn_commit(&txn, NULL));
  OK(dml_txn_push_receipt_get(reader, operation, &absent_value, NULL));
  CHECK(absent_value.len == a.len && memcmp(absent_value.data, a.data, a.len) == 0);
  dml_buffer_free(&absent_value); dml_txn_abort(&reader);
  CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, operation, head, NULL, root, digest, false, &out, NULL) == DML_NOT_FOUND);
  OK(dml_repo_lookup_incremental_file_push_receipt(repo, neighbor, head, NULL, root, digest, false, &out, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); visits = (receipt_visits){0};
  OK(dml_txn_push_receipt_list(txn, visit_receipt, &visits, NULL)); CHECK(visits.count == 1);
  dml_txn_abort(&txn); CHECK(count(repo, 0) == 0);
  /* Copies survive transaction lifetime and committed deletion. */
  CHECK(a.len == 122 && memcmp(a.data, "DMLP\1\1", 6) == 0);
  dml_buffer_free(&a); dml_buffer_free(&b);
}
static void sentinel(const dml_object_id *id) {
  for (size_t i = 0; i < sizeof(id->bytes); ++i) CHECK(id->bytes[i] == 0xa5);
}
static void force_and_expiry(const char *directory, const char *wire, const char *scratch,
                              const dml_object_id *root, dml_bytes digest) {
  char destination[4096]; path(destination, sizeof(destination), directory, "force-expiry");
  dml_repo *repo = open_repo(destination); dml_txn *txn = NULL; dml_object_id out;
  const dml_bytes force_id = {(const uint8_t *)"force", 5}, next = {(const uint8_t *)"next", 4};
  const dml_bytes zero = {(const uint8_t *)"zero", 4}, maximum = {(const uint8_t *)"max", 3};
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_object_id tree = object(txn, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id old = object(txn, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree});
  CHECK(memcmp(old.bytes, root->bytes, 16) != 0);
  OK(dml_txn_ref_create(txn, head, &old, NULL)); OK(dml_txn_commit(&txn, NULL));
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_expected_force(repo, wire, scratch, head, NULL, &out, NULL) == DML_INVALID_ARGUMENT); sentinel(&out);
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, NULL, force_id, true, 10, 0, &out, NULL) == DML_INVALID_ARGUMENT); sentinel(&out);
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, &old, force_id, false, 10, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, root, force_id, true, 10, 0, &out, NULL) == DML_INVALID_STATE); sentinel(&out);
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, &old, force_id, true, 10, 0, &out, NULL));
  CHECK(memcmp(out.bytes, root->bytes, 16) == 0);
  CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, force_id, head, &old, root, digest, false, &out, NULL) == DML_INVALID_STATE);
  OK(dml_repo_lookup_incremental_file_push_receipt(repo, force_id, head, &old, root, digest, true, &out, NULL));
  /* Strict TTL boundary and timestamp-independent retry preserve original bytes. */
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, &old, force_id, true, 20, 10, &out, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); dml_buffer receipt = {0};
  OK(dml_txn_push_receipt_get(txn, force_id, &receipt, NULL));
  CHECK(receipt.len == 122 && receipt.data[81] == 1 && receipt.data[8] == 10);
  receipt.data[8] = 11;
  CHECK(dml_txn_push_receipt_delete_expected(txn, force_id, (dml_bytes){receipt.data, receipt.len}, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE); receipt.data[8] = 10;
  /* Expiry and publication failure are one rollback unit. */
  CHECK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, &old, force_id, true, 21, 10, &out, NULL) == DML_INVALID_STATE);
  OK(dml_repo_lookup_incremental_file_push_receipt(repo, force_id, head, &old, root, digest, true, &out, NULL));
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, root, next, true, 21, 10, &out, NULL));
  CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, force_id, head, &old, root, digest, true, &out, NULL) == DML_NOT_FOUND);
  size_t removed = 99; CHECK(dml_txn_push_receipt_prune_older_than(NULL, 0, &removed, NULL) == DML_INVALID_STATE && removed == 99);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_push_receipt_prune_older_than(txn, UINT64_MAX, &removed, NULL) == DML_INVALID_STATE && removed == 99); dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_prune_older_than(txn, 20, &removed, NULL)); CHECK(removed == 0);
  OK(dml_txn_push_receipt_prune_older_than(txn, 21, &removed, NULL)); CHECK(removed == 1); dml_txn_abort(&txn);
  OK(dml_repo_lookup_incremental_file_push_receipt(repo, next, head, root, root, digest, true, &out, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_prune_older_than(txn, 21, &removed, NULL)); CHECK(removed == 1); OK(dml_txn_commit(&txn, NULL));
  CHECK(dml_repo_lookup_incremental_file_push_receipt(repo, next, head, root, root, digest, true, &out, NULL) == DML_NOT_FOUND);
  /* Unsigned boundary arithmetic never wraps and never expires the new receipt. */
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, root, zero, false, 0, 1, &out, NULL));
  OK(dml_repo_import_incremental_file_expected_receipt(repo, wire, scratch, head, root, maximum, false, UINT64_MAX, UINT64_MAX, &out, NULL));
  OK(dml_repo_lookup_incremental_file_push_receipt(repo, zero, head, root, root, digest, false, &out, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_push_receipt_prune_older_than(txn, UINT64_MAX, &removed, NULL)); CHECK(removed == 2); OK(dml_txn_commit(&txn, NULL));
  dml_buffer_free(&receipt); OK(dml_repo_close(&repo, NULL));
  /* Force cannot replace a structurally damaged old tip outside the stream. */
  path(destination, sizeof(destination), directory, "force-damaged"); repo = open_repo(destination);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  tree = object(txn, (dml_object_input){.type = DML_REC_TREE});
  old = object(txn, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree});
  OK(dml_txn_ref_create(txn, head, &old, NULL)); OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_close(&repo, NULL));
  alter_native(destination, DML_REC_TREE, &tree, true); repo = open_repo(destination);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_expected_force(repo, wire, scratch, head, &old, &out, NULL) == DML_INTEGRITY_ERROR); sentinel(&out);
  OK(dml_repo_close(&repo, NULL));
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
  /* DMLP v1 binds the exact guarded intent and survives object collection. */
  size_t n; uint8_t *stream = bytes(wire, &n); uint8_t hash[DML_SHA256_SIZE]; dml_sha256(stream, n, hash); free(stream);
  const dml_bytes digest = {hash, sizeof(hash)};
  OK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, false, 0, 0, &selected, NULL));
  CHECK(count(b, 1) == 5);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, false, &selected, NULL));
  memset(&selected, 0xa5, sizeof(selected));
  CHECK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, &ids[4], operation, false, 0, 0, &selected, NULL) == DML_INVALID_STATE); sentinel(&selected);
  OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_ref_delete_expected(txn, head, &ids[4], NULL));
  OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 5); OK(dml_txn_commit(&txn, NULL));
  CHECK(count(b, 0) == 0);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, false, &selected, NULL));
  OK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, false, 20, 0, &selected, NULL));
  dml_ref_update historical = {DML_REF_HEAD, head, DML_REF_PUT, NULL, &ids[4]};
  OK(dml_repo_lookup_batch_push_receipt(b, operation, &historical, 1, digest, NULL));
  OK(dml_repo_apply_batch_file_receipt(b, wire, scratch, &historical, 1, operation, 30, 0, NULL));
  CHECK(count(b, 0) == 0); /* Scalar and batch-one are the same historical identity. */
  OK(dml_repo_close(&a, NULL)); OK(dml_repo_close(&b, NULL));
  check_receipt(dest, &ids[4], hash);
  const uint8_t unsupported[] = {0, 2, 3, 4, 5, 6};
  for (size_t i = 0; i < sizeof(unsupported); ++i) {
    receipt_version(dest, unsupported[i]); b = open_repo(dest);
    memset(&selected, 0xa5, sizeof(selected));
    CHECK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, false, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    CHECK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, NULL, operation, false, 0, 0, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    dml_repo_integrity report;
    OK(dml_txn_begin(b, DML_TXN_READ, &txn, NULL));
    OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
    CHECK(report.invalid_entries == 1);
    dml_buffer invalid_receipt = {0}; receipt_visits invalid_visits = {0};
    CHECK(dml_txn_push_receipt_get(txn, operation, &invalid_receipt, NULL) == DML_INTEGRITY_ERROR);
    CHECK(invalid_receipt.data == NULL && invalid_receipt.len == 0);
    CHECK(dml_txn_push_receipt_list(txn, visit_receipt, &invalid_visits, NULL) == DML_INTEGRITY_ERROR);
    CHECK(invalid_visits.count == 0); dml_txn_abort(&txn);
    uint8_t valid_guard[122]; golden_receipt(valid_guard, &ids[4], hash);
    OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL));
    CHECK(dml_txn_push_receipt_delete_expected(txn, operation, (dml_bytes){valid_guard, sizeof(valid_guard)}, NULL) == DML_INTEGRITY_ERROR);
    CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL)); removed = 123456789;
    CHECK(dml_txn_collect_garbage(txn, &removed, NULL) == DML_INTEGRITY_ERROR);
    CHECK(removed == 123456789); dml_txn_abort(&txn); OK(dml_repo_close(&b, NULL));
  }
  /* Operation/count/digest and descriptor kind/op/presence/absent-slot damage.
   * Descriptor mutations recompute the digest, testing shape independently. */
  receipt_version(dest, 1);
  const struct { size_t offset; uint8_t bad, good; } damage[] = {
    {5, 0, 1}, {6, 0, 1}, {7, 2, 0}, {16, 0, 0}, {80, 2, 0},
    {81, 1, 0}, {88, 2, 0}, {89, 1, 0}, {105, 0, 1}
  };
  uint8_t golden[122]; golden_receipt(golden, &ids[4], hash);
  for (size_t i = 0; i < sizeof(damage) / sizeof(*damage); ++i) {
    uint8_t bad = damage[i].offset == 16 ? (uint8_t)(golden[16] ^ 1) : damage[i].bad;
    receipt_byte(dest, damage[i].offset, bad); b = open_repo(dest); memset(&selected, 0xa5, sizeof(selected));
    CHECK(dml_repo_lookup_incremental_file_tag_push_receipt(b, operation, head, &ids[4], digest, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    CHECK(dml_repo_import_incremental_file_tag_receipt(b, wire, scratch, head, operation, 0, 0, &selected, NULL) == DML_INTEGRITY_ERROR);
    sentinel(&selected);
    size_t unchanged = 99; OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL));
    CHECK(dml_txn_push_receipt_prune_older_than(txn, UINT64_MAX, &unchanged, NULL) == DML_INTEGRITY_ERROR);
    CHECK(unchanged == 99 && dml_txn_commit(&txn, NULL) == DML_INVALID_STATE);
    OK(dml_repo_close(&b, NULL));
    receipt_byte(dest, damage[i].offset, damage[i].offset == 16 ? golden[16] : damage[i].good);
  }
  receipt_byte(dest, 80, 1); b = open_repo(dest);
  OK(dml_repo_lookup_incremental_file_tag_push_receipt(b, operation, head, &ids[4], digest, &selected, NULL));
  CHECK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, false, &selected, NULL) == DML_INVALID_STATE);
  OK(dml_repo_close(&b, NULL));
  receipt_byte(dest, 80, 0); b = open_repo(dest); CHECK(count(b, 0) == 0);
  OK(dml_repo_lookup_incremental_file_push_receipt(b, operation, head, NULL, &ids[4], digest, false, &selected, NULL));
  CHECK(memcmp(selected.bytes, ids[4].bytes, sizeof(selected.bytes)) == 0);
  receipt_admin(b, wire, scratch, &ids[4], digest);
  OK(dml_repo_close(&b, NULL));
  const char *bad_suffixes[] = {"", "bad/name", "bad\xff"};
  for (size_t i = 0; i < sizeof(bad_suffixes) / sizeof(*bad_suffixes); ++i) {
    malformed_receipt_key(dest, bad_suffixes[i], true); b = open_repo(dest);
    OK(dml_txn_begin(b, DML_TXN_WRITE, &txn, NULL)); receipt_visits visits = {0};
    CHECK(dml_txn_push_receipt_list(txn, visit_receipt, &visits, NULL) == DML_INTEGRITY_ERROR);
    dml_buffer unchanged = {0};
    const dml_bytes bad_id = {(const uint8_t *)bad_suffixes[i], strlen(bad_suffixes[i])};
    CHECK(dml_txn_push_receipt_get(txn, bad_id, &unchanged, NULL) == DML_INVALID_ARGUMENT);
    CHECK(unchanged.data == NULL && unchanged.len == 0);
    OK(dml_txn_commit(&txn, NULL)); /* Even malformed-key read failure is nonpoisoning. */
    OK(dml_repo_close(&b, NULL)); malformed_receipt_key(dest, bad_suffixes[i], false);
  }
  force_and_expiry(argv[1], wire, scratch, &ids[4], digest);
  puts("bounded typed-frame export, snapshot/GC race, force leases, DMLP v1 expiry and rollback passed");
  return 0;
}

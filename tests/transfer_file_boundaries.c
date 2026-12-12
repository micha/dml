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
static dml_object_id object(dml_txn *t, dml_object_input input) {
  dml_buffer b = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &b, NULL));
  OK(dml_txn_put_object(t, input.type, b.data, b.len, &id, NULL)); dml_buffer_free(&b); return id;
}
static dml_repo *open_repo(const char *path, bool create, size_t size) {
  dml_repo *r = NULL; const dml_repo_options options = {.create = create, .map_size = size};
  OK(dml_repo_open(path, &options, &r, NULL)); return r;
}
static dml_object_id seed(dml_repo *r) {
  dml_txn *t = NULL; OK(dml_txn_begin(r, DML_TXN_WRITE, &t, NULL));
  uint8_t *bytes = calloc(2 * 1024 * 1024, 1); CHECK(bytes != NULL);
  dml_buffer packed = {0}; dml_object_id datum;
  const dml_datum_input input = {.kind = DML_DATUM_BYTES, .value.bytes = {bytes, 2 * 1024 * 1024}};
  OK(dml_datum_encode(&input, &packed, NULL)); free(bytes);
  OK(dml_txn_put_datum(t, packed.data, packed.len, &datum, NULL));
  dml_object_id members[2] = {datum, datum};
  packed.data[packed.len - 1] = 1;
  OK(dml_txn_put_datum(t, packed.data, packed.len, &members[1], NULL)); dml_buffer_free(&packed);
  const dml_datum_input list = {.kind = DML_DATUM_LIST, .value.ids = {members, 2}};
  OK(dml_datum_encode(&list, &packed, NULL));
  OK(dml_txn_put_datum(t, packed.data, packed.len, &datum, NULL)); dml_buffer_free(&packed);
  dml_object_id node = object(t, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, datum}});
  dml_object_id dag = object(t, (dml_object_input){.type = DML_REC_DAG, .value.dag.root = node});
  dml_tree_entry entry = {{(const uint8_t *)"data", 4}, dag};
  dml_object_id tree = object(t, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  dml_object_id root = object(t, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree});
  OK(dml_txn_ref_create(t, head, &root, NULL)); OK(dml_txn_commit(&t, NULL)); return root;
}
static void write_file(const char *path, const uint8_t *data, size_t len) {
  FILE *f = fopen(path, "wb"); CHECK(f != NULL); CHECK(fwrite(data, 1, len, f) == len); CHECK(fclose(f) == 0);
}
static uint8_t *read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb"); CHECK(f != NULL); CHECK(fseek(f, 0, SEEK_END) == 0);
  long n = ftell(f); CHECK(n > 0); *len = (size_t)n; CHECK(fseek(f, 0, SEEK_SET) == 0);
  uint8_t *data = malloc(*len + 1); CHECK(data != NULL); CHECK(fread(data, 1, *len, f) == *len); CHECK(fclose(f) == 0); return data;
}
static size_t rows(dml_repo *r, size_t expected_refs) {
  dml_txn *t = NULL; dml_repo_integrity report;
  OK(dml_txn_begin(r, DML_TXN_READ, &t, NULL)); OK(dml_txn_check_integrity(t, &report, NULL, NULL, NULL));
  CHECK(report.refs == expected_refs); CHECK(report.broken_refs == 0); CHECK(report.invalid_entries == 0);
  CHECK(report.invalid_objects == 0); CHECK(report.broken_reachable_edges == 0);
  CHECK(report.broken_unreachable_edges == 0); CHECK(report.broken_unreachable_objects == 0);
  dml_txn_abort(&t); return report.reachable_objects + report.intact_unreachable_objects;
}
static void reject(dml_repo *r, const char *path, const char *scratch, dml_status expected) {
  dml_object_id out; memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_expected(r, path, scratch, head, NULL, &out, NULL) == expected);
  for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
  CHECK(rows(r, 0) == 0);
}
static uint32_t u32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void write32(uint8_t *p, uint32_t n) { for (size_t i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (8*i)); }
static void path(char *out, size_t cap, const char *base, const char *name) {
  CHECK(snprintf(out, cap, "%s/%s", base, name) > 0);
}
int main(int argc, char **argv) {
  CHECK(argc == 2); char source[4096], dest[4096], tiny[4096], wire[4096], bad[4096], scratch[4096];
  path(source, sizeof(source), argv[1], "source"); path(dest, sizeof(dest), argv[1], "dest");
  path(tiny, sizeof(tiny), argv[1], "tiny"); path(wire, sizeof(wire), argv[1], "wire");
  path(bad, sizeof(bad), argv[1], "bad"); path(scratch, sizeof(scratch), argv[1], "scratch");
  dml_repo *a = open_repo(source, true, 32 * 1024 * 1024), *b = open_repo(dest, true, 32 * 1024 * 1024);
  dml_object_id root = seed(a), out;
  OK(example_export_stream(a, &root, wire, NULL));
  dml_txn *active = NULL; OK(dml_txn_begin(b, DML_TXN_READ, &active, NULL));
  CHECK(dml_repo_import_file_staged(b, wire, scratch, head, &out, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&active);
  size_t len; uint8_t *data = read_file(wire, &len);
  write_file(bad, data, 23); reject(b, bad, scratch, DML_INVALID_BOUNDS);
  write_file(bad, data, 39); reject(b, bad, scratch, DML_INVALID_BOUNDS);
  /* Only the multi-root header shape at version 1 is current. */
  data[4] = 2; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_HEADER); data[4] = 1;
  data[12] = 1; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_HEADER); data[12] = 0;
  write32(data + 8, 257); write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_BOUNDS); write32(data + 8, 1);
  write32(data + 16, 16777217); write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_BOUNDS); write32(data + 16, 7);
  data[8] = 0; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_BOUNDS); data[8] = 1;
  write_file(bad, data, len - 1); reject(b, bad, scratch, DML_INVALID_BOUNDS);
  data[len] = 1; write_file(bad, data, len + 1); reject(b, bad, scratch, DML_INVALID_BOUNDS);
  data[0] ^= 1; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_HEADER); data[0] ^= 1;
  data[42] = 1; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_HEADER); data[42] = 0;
  data[48] ^= 1; write_file(bad, data, len); reject(b, bad, scratch, DML_INTEGRITY_ERROR); data[48] ^= 1;
  data[40] = 6; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_KIND); data[40] = 2;
  data[16] = 0; write_file(bad, data, len); reject(b, bad, scratch, DML_INVALID_BOUNDS); data[16] = 7;
  uint8_t roots_header[56]; memcpy(roots_header, data, 40); roots_header[8] = 2;
  memcpy(roots_header + 40, root.bytes, 16);
  write_file(bad, roots_header, sizeof(roots_header)); reject(b, bad, scratch, DML_INVALID_PAYLOAD);
  memset(roots_header + 24, 0xff, 16); memset(roots_header + 40, 0, 16);
  write_file(bad, roots_header, sizeof(roots_header)); reject(b, bad, scratch, DML_INVALID_PAYLOAD);
  /* Full formerly-valid single-root bytes, not merely a truncated old header. */
  uint8_t *obsolete = calloc(len - 8, 1); CHECK(obsolete != NULL);
  memcpy(obsolete, "DMLL\1", 5); memcpy(obsolete + 8, root.bytes, 16); obsolete[24] = 7;
  memcpy(obsolete + 32, data + 40, len - 40);
  write_file(bad, obsolete, len - 8); free(obsolete); memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_expected(b, bad, scratch, head, NULL, &out, NULL) != DML_OK);
  for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
  CHECK(rows(b, 0) == 0);
  /* First overflow datum fits and is forced to spill; the second runs out of
   * map. Abort must hide the already-written unpublished pages, and retry in
   * a reopened larger map must be clean. */
  size_t first = 24 + u32(data + 44);
  uint8_t *variant = malloc(len + first); CHECK(variant != NULL);
  memcpy(variant, data, 40 + first); memcpy(variant + 40 + first, data + 40, len - 40);
  variant[16] = 8; write_file(bad, variant, len + first); reject(b, bad, scratch, DML_INVALID_PAYLOAD);
  memcpy(variant, data, 40); memcpy(variant + 40, data + 40 + first, len - 40 - first);
  variant[16] = 6; write_file(bad, variant, len - first); reject(b, bad, scratch, DML_INVALID_PAYLOAD);
  /* A structurally valid unrelated datum must not hitchhike into the receiver. */
  dml_buffer extra = {0}; dml_object_id extra_id;
  const dml_datum_input extra_input = {.kind = DML_DATUM_I64, .value.i64 = 123};
  OK(dml_datum_encode(&extra_input, &extra, NULL));
  OK(dml_object_id_compute(extra.data, extra.len, &extra_id, NULL));
  size_t extra_frame = 24 + extra.len;
  memcpy(variant, data, 40); variant[16] = 8;
  memset(variant + 40, 0, 24); variant[40] = DML_REC_DATUM;
  write32(variant + 44, (uint32_t)extra.len); memcpy(variant + 48, extra_id.bytes, 16);
  memcpy(variant + 64, extra.data, extra.len); memcpy(variant + 40 + extra_frame, data + 40, len - 40);
  write_file(bad, variant, len + extra_frame); reject(b, bad, scratch, DML_INVALID_PAYLOAD);
  dml_buffer_free(&extra); free(variant);
  dml_repo *small = open_repo(tiny, true, 3 * 1024 * 1024);
  reject(small, wire, scratch, DML_MAP_FULL);
  /* Real capacity exhaustion after the first 2-MiB overflow datum spills must
   * roll back both new typed tag destinations and the optional receipt. */
  const dml_bytes remote = {(const uint8_t *)"origin", 6};
  const dml_bytes tag_operation = {(const uint8_t *)"tag-map-full", 12};
  for (size_t kind = 0; kind < 2; ++kind) {
    memset(&out, 0xa5, sizeof(out));
    dml_status status = kind == 0 ?
      dml_repo_import_incremental_file_tag_receipt(small, wire, scratch, head, tag_operation, 0, 0, &out, NULL) :
      dml_repo_import_file_tracking_tag(small, wire, scratch, remote, head, NULL, &out, NULL);
    CHECK(status == DML_MAP_FULL);
    for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
    CHECK(rows(small, 0) == 0);
    dml_txn *txn = NULL; dml_repo_stats stats;
    OK(dml_txn_begin(small, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &stats, NULL));
    CHECK(stats.tags == 0 && stats.index == 0 && stats.tracking == 0 && stats.push_receipts == 0);
    dml_txn_abort(&txn);
  }
  OK(dml_repo_close(&small, NULL));
  small = open_repo(tiny, false, 32 * 1024 * 1024); CHECK(rows(small, 0) == 0);
  OK(dml_repo_import_file_expected(small, wire, scratch, head, NULL, &out, NULL));
  CHECK(rows(small, 1) == 7); OK(dml_repo_close(&small, NULL));
  OK(dml_repo_import_file_expected(b, wire, scratch, head, NULL, &out, NULL)); CHECK(rows(b, 1) == 7);
  CHECK(dml_repo_import_file_expected(b, wire, scratch, head, NULL, &out, NULL) == DML_INVALID_STATE);
  OK(dml_repo_import_file_expected(b, wire, scratch, head, &root, &out, NULL));
  CHECK(dml_repo_import_file_staged(b, wire, scratch, head, &out, NULL) == DML_INVALID_STATE);
  OK(dml_repo_import_incremental_file_expected_receipt(b, wire, scratch, head, &root,
    (dml_bytes){(const uint8_t *)"file-receipt", 12}, false, 0, 0, &out, NULL)); CHECK(rows(b, 1) == 7);
  uint8_t digest[DML_SHA256_SIZE]; dml_sha256(data, len, digest);
  const dml_bytes receipt = {(const uint8_t *)"file-receipt", 12};
  OK(dml_repo_lookup_incremental_file_push_receipt(b, receipt, head, &root, &root,
    (dml_bytes){digest, sizeof(digest)}, false, &out, NULL));
  /* Independent datum frames may be swapped without changing the root graph.
   * Receipt identity still binds their exact stream order, not only the root. */
  size_t second = 24 + u32(data + 40 + first + 4);
  uint8_t *reordered = malloc(len); CHECK(reordered != NULL);
  memcpy(reordered, data, 40);
  memcpy(reordered + 40, data + 40 + first, second);
  memcpy(reordered + 40 + second, data + 40, first);
  memcpy(reordered + 40 + first + second, data + 40 + first + second, len - 40 - first - second);
  write_file(bad, reordered, len); free(reordered);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_incremental_file_expected_receipt(b, bad, scratch, head, &root, receipt, false, 0, 0, &out, NULL) == DML_INVALID_STATE);
  for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
  CHECK(rows(b, 1) == 7);
  /* The reordered closure itself is valid; only its saved receipt collides. */
  OK(dml_repo_import_file_expected(b, bad, scratch, head, &root, &out, NULL));
  OK(dml_repo_close(&b, NULL)); b = open_repo(dest, false, 32 * 1024 * 1024); CHECK(rows(b, 1) == 7);
  OK(dml_repo_import_file_tracking_tag(b, wire, scratch, remote, head, NULL, &out, NULL));
  CHECK(rows(b, 2) == 7);
  OK(dml_repo_close(&b, NULL)); OK(dml_repo_close(&a, NULL));
  /* Damage the stored deep datum, not its ref or direct commit dependency.
   * Even a byte-correct incoming same-tip stream must not silently repair it. */
  MDB_env *env = NULL; MDB_txn *t = NULL; MDB_dbi db;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS); CHECK(mdb_env_open(env, dest, 0, 0600) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &t) == MDB_SUCCESS); CHECK(mdb_dbi_open(t, NULL, 0, &db) == MDB_SUCCESS);
  char key[64] = "objects/datums/"; static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < 16; ++i) { key[15 + 2*i] = hex[data[48+i] >> 4]; key[16 + 2*i] = hex[data[48+i] & 15]; }
  MDB_val k = {47, key}; CHECK(mdb_del(t, db, &k, NULL) == MDB_SUCCESS);
  CHECK(mdb_txn_commit(t) == MDB_SUCCESS); mdb_env_close(env);
  b = open_repo(dest, false, 32 * 1024 * 1024);
  CHECK(dml_repo_import_file_expected(b, wire, scratch, head, &root, &out, NULL) == DML_INTEGRITY_ERROR);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_repo_import_file_tracking_tag(b, wire, scratch, remote, head, &root, &out, NULL) == DML_INTEGRITY_ERROR);
  for (size_t i = 0; i < sizeof(out.bytes); ++i) CHECK(out.bytes[i] == 0xa5);
  OK(dml_repo_close(&b, NULL)); free(data);
  puts("native DMLL boundaries, map rollback, reopened retention and no-repair guard passed"); return 0;
}

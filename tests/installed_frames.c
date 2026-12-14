/* External consumer: only installed transfer/repository headers and libdml. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/transfer.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_frames:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static const dml_bytes origin = {(const uint8_t *)"origin", 6};
static const dml_bytes main_name = {(const uint8_t *)"main", 4};
static const char *ids[] = {"3d59a6a9e972e506439764c073478164", "d371ef52cac51307726f79c02f367a56", "964f70d29d2e06523c0fded8f1d94528"};
static const char *packed[] = {
  "444d4c310100050018000000000000000000000000000000",
  "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
  "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56"};
static void unhex(const char *text, uint8_t *out) {
  for (size_t i = 0; i < strlen(text) / 2; ++i) {
    unsigned byte; CHECK(sscanf(text + 2*i, "%2x", &byte) == 1); out[i] = (uint8_t)byte;
  }
}
static void fixture(const char *path, size_t first, size_t count, bool trailing) {
  FILE *f = fopen(path, "wb"); CHECK(f != NULL);
  uint8_t header[16] = {'D','M','L','F',1}; header[8] = (uint8_t)count;
  CHECK(fwrite(header, 1, sizeof(header), f) == sizeof(header));
  for (size_t i = first; i < first + count; ++i) {
    size_t which = i % 3, len = strlen(packed[which]) / 2;
    uint8_t frame[24] = {0}, body[56]; frame[0] = which == 0 ? DML_REC_TREE : DML_REC_COMMIT;
    frame[4] = (uint8_t)len; unhex(ids[which], frame + 8); unhex(packed[which], body);
    CHECK(fwrite(frame, 1, 24, f) == 24 && fwrite(body, 1, len, f) == len);
  }
  if (trailing) CHECK(fputc(0, f) == 0);
  CHECK(fclose(f) == 0);
}
static void stats(dml_repo *repo, size_t trees, size_t commits, size_t tracking) {
  dml_txn *txn = NULL; dml_repo_stats out;
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &out, NULL));
  CHECK(out.trees == trees && out.commits == commits && out.tracking == tracking);
  CHECK(out.heads == 0 && out.tags == 0 && out.push_receipts == 0); dml_txn_abort(&txn);
}
int main(int argc, char **argv) {
  CHECK(argc == 2); char file[4096]; int n = snprintf(file, sizeof(file), "%s.dmlf", argv[1]);
  CHECK(n > 0 && (size_t)n < sizeof(file));
  dml_repo *repo = NULL; dml_txn *txn = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL));
  fixture(file, 0, 0, false);
  CHECK(dml_txn_import_frames_file(NULL, file, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_import_frames_file(txn, file, NULL) == DML_INVALID_STATE);
  dml_repo_stats out; OK(dml_txn_stats(txn, &out, NULL)); dml_txn_abort(&txn);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); OK(dml_txn_import_frames_file(txn, file, NULL));
  OK(dml_txn_commit(&txn, NULL)); stats(repo, 0, 0, 0);
  fixture(file, 0, 1, false);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); OK(dml_txn_import_frames_file(txn, file, NULL));
  OK(dml_txn_commit(&txn, NULL)); stats(repo, 1, 0, 0);
  /* Two new records refer to one already local record; no whole-repo stream. */
  fixture(file, 1, 2, false);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_remote_create(txn, origin, (dml_bytes){(const uint8_t *)"filesystem", 10},
    (dml_bytes){(const uint8_t *)"A", 1}, NULL));
  OK(dml_txn_import_frames_file(txn, file, NULL));
  dml_remote_expected expected = {true, {(const uint8_t *)"filesystem", 10}, {(const uint8_t *)"A", 1}};
  dml_tracking_update row = {.kind = DML_REF_HEAD, .name = main_name, .action = DML_TRACKING_PUT};
  unhex(ids[2], row.target.bytes);
  OK(dml_txn_remote_apply_expected(txn, origin, &expected, DML_REMOTE_KEEP, NULL, &row, 1, NULL));
  OK(dml_txn_commit(&txn, NULL)); stats(repo, 1, 2, 1);
  fixture(file, 0, 6, false); /* exact repeated existing frames */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); OK(dml_txn_import_frames_file(txn, file, NULL));
  OK(dml_txn_commit(&txn, NULL)); stats(repo, 1, 2, 1);
  fixture(file, 0, 3, true);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  row.expected.present = true; row.expected.id = row.target; row.action = DML_TRACKING_DELETE;
  OK(dml_txn_remote_apply_expected(txn, origin, &expected, DML_REMOTE_KEEP, NULL, &row, 1, NULL));
  CHECK(dml_txn_import_frames_file(txn, file, NULL) == DML_INVALID_BOUNDS);
  CHECK(dml_txn_import_frames_file(txn, "missing", NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&txn, NULL) == DML_INVALID_STATE); stats(repo, 1, 2, 1);
  OK(dml_repo_close(&repo, NULL)); CHECK(remove(file) == 0);
  puts("Installed caller-writer DMLF import, typed reuse and atomic tracking rollback passed"); return 0;
}

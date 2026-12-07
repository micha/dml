/* Standalone consumer: compile using ONLY installed headers and libdml.a. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_maintenance:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
int main(int argc, char **argv) {
  CHECK(argc == 2);
  char source[4096], destination[4096];
  CHECK(snprintf(source, sizeof(source), "%s/source", argv[1]) > 0);
  CHECK(snprintf(destination, sizeof(destination), "%s/clone", argv[1]) > 0);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_buffer packed = {0}; dml_object_id id;
  dml_repo_stats before, after;
  OK(dml_repo_open(source, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_datum_input input = {.kind = DML_DATUM_I64, .value.i64 = 42};
  OK(dml_datum_encode(&input, &packed, NULL)); OK(dml_txn_put_datum(txn, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); OK(dml_txn_stats(txn, &before, NULL));
  CHECK(before.entries == 2 && before.schema == 1 && before.datums == 1);
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INVALID_STATE);
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_compact(repo, destination, NULL));
  OK(dml_repo_close(&repo, NULL)); OK(dml_repo_open_readonly(destination, &repo, NULL));
  CHECK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.entries == before.entries && after.datums == before.datums);
  OK(dml_txn_get_datum(txn, &id, &packed, NULL)); dml_buffer_free(&packed);
  dml_repo_integrity report; OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  CHECK(report.intact_unreachable_objects == 1 && report.invalid_objects == 0 && report.invalid_entries == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL));
  puts("installed maintenance consumer: passed"); return 0;
}

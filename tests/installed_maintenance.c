/* Standalone consumer: compile using ONLY installed headers and libdml.a. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_maintenance:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
typedef struct { dml_object_id target; size_t count; } tag_visits;
static dml_status visit_tag(void *context, dml_bytes name, const dml_object_id *target,
                           dml_error *error) {
  (void)error; tag_visits *visits = context;
  CHECK(name.len == 2 && memcmp(name.data, "v0", 2) == 0);
  CHECK(memcmp(target, &visits->target, sizeof(*target)) == 0);
  visits->count++;
  return DML_OK;
}
static dml_status visit_tracking(void *context, dml_bytes remote, dml_bytes name,
                                 const dml_object_id *target, dml_error *error) {
  CHECK(remote.len == 6 && memcmp(remote.data, "origin", 6) == 0);
  return visit_tag(context, name, target, error);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  char source[4096], destination[4096];
  CHECK(snprintf(source, sizeof(source), "%s/source", argv[1]) > 0);
  CHECK(snprintf(destination, sizeof(destination), "%s/clone", argv[1]) > 0);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_buffer packed = {0}; dml_object_id id;
  dml_repo_stats before, after;
  OK(dml_repo_open(source, &(dml_repo_options){.create = true}, &repo, NULL));
  uint32_t schema = 0; OK(dml_repo_schema(repo, &schema, NULL)); CHECK(schema == 2 && schema == DML_SCHEMA_VERSION);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  dml_datum_input input = {.kind = DML_DATUM_I64, .value.i64 = 42};
  OK(dml_datum_encode(&input, &packed, NULL)); OK(dml_txn_put_datum(txn, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); OK(dml_txn_stats(txn, &before, NULL));
  CHECK(before.entries == 2 && before.schema == 1 && before.datums == 1 && before.tags == 0);
  dml_object_id tree, commit, selected;
  dml_object_input object = {.type = DML_REC_TREE};
  OK(dml_object_encode(&object, &packed, NULL));
  OK(dml_txn_put_object(txn, DML_REC_TREE, packed.data, packed.len, &tree, NULL));
  dml_buffer_free(&packed);
  object = (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree};
  OK(dml_object_encode(&object, &packed, NULL));
  OK(dml_txn_put_object(txn, DML_REC_COMMIT, packed.data, packed.len, &commit, NULL));
  dml_buffer_free(&packed);
  dml_bytes tag = {(const uint8_t *)"v0", 2};
  OK(dml_txn_tag_create(txn, tag, &commit, NULL));
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  tag_visits visits = {.target = commit};
  OK(dml_txn_tag_list(txn, visit_tag, &visits, NULL)); CHECK(visits.count == 1);
  dml_bytes remote = {(const uint8_t *)"origin", 6};
  OK(dml_txn_tracking_ref_advance_expected(txn, remote, tag, &commit, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, NULL, NULL));
  OK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, &commit, NULL));
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0; OK(dml_txn_tracking_ref_list(txn, &remote, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  visits.count = 0; OK(dml_txn_tracking_tag_list(txn, &remote, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  OK(dml_txn_stats(txn, &before, NULL)); CHECK(before.tags == 1 && before.heads == 0 && before.tracking == 2 && before.entries == 7);
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INVALID_STATE);
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_compact(repo, destination, NULL));
  OK(dml_repo_close(&repo, NULL)); OK(dml_repo_open_readonly(destination, &repo, NULL));
  CHECK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL) == DML_INVALID_STATE);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.entries == before.entries && after.datums == before.datums && after.tags == 1 && after.tracking == 2);
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0;
  OK(dml_txn_tag_list(txn, visit_tag, &visits, NULL)); CHECK(visits.count == 1);
  CHECK(dml_txn_tag_delete_expected(txn, tag, &commit, NULL) == DML_INVALID_STATE);
  OK(dml_txn_tracking_ref_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  visits.count = 0; OK(dml_txn_tracking_tag_list(txn, NULL, visit_tracking, &visits, NULL)); CHECK(visits.count == 1);
  CHECK(dml_txn_tracking_tag_advance_expected(txn, remote, tag, &commit, &commit, NULL) == DML_INVALID_STATE);
  OK(dml_txn_get_datum(txn, &id, &packed, NULL)); dml_buffer_free(&packed);
  dml_repo_integrity report; OK(dml_txn_check_integrity(txn, &report, NULL, NULL, NULL));
  CHECK(report.refs == 3 && report.reachable_objects == 2 && report.broken_refs == 0);
  CHECK(report.intact_unreachable_objects == 1 && report.invalid_objects == 0 && report.invalid_entries == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open(destination, NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  OK(dml_txn_tag_delete_expected(txn, tag, &commit, NULL));
  OK(dml_txn_tracking_ref_delete_expected(txn, remote, tag, &commit, NULL));
  OK(dml_txn_tracking_tag_delete_expected(txn, remote, tag, &commit, NULL));
  size_t removed = 0; OK(dml_txn_collect_garbage(txn, &removed, NULL)); CHECK(removed == 3);
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(source, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_tag_get(txn, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  OK(dml_txn_tracking_tag_get(txn, remote, tag, &selected, NULL)); CHECK(memcmp(&selected, &commit, sizeof(commit)) == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL));
  puts("installed maintenance consumer: passed"); return 0;
}

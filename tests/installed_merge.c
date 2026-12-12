/* Independent installed public-C merge consumer; no private headers or LMDB. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_merge:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define SERVICE(c) CHECK((c) == DML_SERVICE_OK)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s) - 1})
static dml_object_id put(dml_txn *tx, dml_object_input input) {
  dml_buffer b = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &b, NULL));
  OK(dml_txn_put_object(tx, input.type, b.data, b.len, &id, NULL));
  dml_buffer_free(&b); return id;
}
static dml_object_id commit(dml_txn *tx, dml_object_id tree, const dml_object_id *parents, size_t n) {
  return put(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {parents, n}}});
}
static dml_merge_plan *plan(dml_txn *tx, dml_ref_kind kind, dml_object_id ours, dml_object_id theirs, bool strict) {
  dml_merge_plan *p = NULL; dml_service_error e = {0};
  dml_service_code s = dml_merge_plan_create(tx, kind, B("main"), &(dml_ref_expected){true, ours},
      &theirs, &(dml_merge_options){.strict = strict}, &p, &e);
  if (s != DML_SERVICE_OK) fprintf(stderr, "%s/%s %s: %s\n", dml_service_code_name(s), dml_status_name(e.cause), e.stage, e.detail);
  SERVICE(s); return p;
}
static bool same(dml_object_id a, dml_object_id b) { return memcmp(&a, &b, sizeof(a)) == 0; }
static void check_tip(dml_txn *tx, dml_ref_kind kind, dml_object_id wanted) {
  bool present; dml_object_id actual;
  OK(dml_txn_ref_read_raw(tx, kind, NULL, B("main"), &present, &actual, NULL));
  CHECK(present && same(actual, wanted));
}
#ifdef DML_MERGE_NATIVE_TEST
static void native_checks(dml_repo *, dml_object_id, dml_object_id, dml_object_id, dml_object_id);
#endif
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true, .map_size = 64u * 1024u * 1024u}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id empty = put(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = commit(tx, empty, NULL, 0);
  dml_object_id a = commit(tx, empty, &root, 1), b = commit(tx, empty, &a, 1);
  dml_object_id c = commit(tx, empty, &root, 1);
  /* Distinguish the other branch without application objects. */
  dml_object_id cp[] = {root, a}; c = commit(tx, empty, cp, 2);
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, B("main"), &a, &(dml_ref_expected){0}, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_INDEX, B("main"), &a, &(dml_ref_expected){0}, NULL));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_merge_plan *p = plan(tx, DML_REF_HEAD, a, b, true);
  dml_merge_result info = {0}; SERVICE(dml_merge_plan_get(p, &info, NULL));
  CHECK(info.outcome == DML_MERGE_FAST_FORWARD && same(info.new, b) && info.parent_count == 1 && same(info.parents[0], a));
  dml_merge_result_free(&info); dml_txn_abort(&tx);
  OK(dml_repo_close(&repo, NULL)); /* The plan retains no snapshot/repository. */
  OK(dml_repo_open(argv[1], NULL, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_merge_apply(tx, p, &info, NULL));
  check_tip(tx, DML_REF_HEAD, b); check_tip(tx, DML_REF_INDEX, a);
  OK(dml_txn_commit(&tx, NULL)); dml_merge_plan_free(p);
  CHECK(same(info.parents[0], a)); dml_merge_result_free(&info);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  p = plan(tx, DML_REF_HEAD, b, root, false);
  SERVICE(dml_merge_apply(tx, p, &info, NULL)); CHECK(info.outcome == DML_MERGE_NOOP && same(info.new, b));
  dml_merge_plan_free(p); dml_merge_result_free(&info); OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  p = plan(tx, DML_REF_HEAD, b, c, true);
  SERVICE(dml_merge_plan_get(p, &info, NULL));
  CHECK(info.outcome == DML_MERGE_MERGED && info.base_count == 1 && same(info.bases[0], a));
  CHECK(info.parent_count == 2 && same(info.parents[0], b) && same(info.parents[1], c));
  dml_merge_result_free(&info); dml_txn_abort(&tx);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  SERVICE(dml_merge_apply(tx, p, &info, NULL));
  check_tip(tx, DML_REF_HEAD, info.new); dml_merge_result_free(&info); dml_merge_plan_free(p);
  dml_txn_abort(&tx); /* Explicit abort rolls back both merge objects and ref. */
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL)); check_tip(tx, DML_REF_HEAD, b);
  dml_merge_options options = {.ff_only = true}; dml_ref_expected expected = {true, b};
  p = NULL; dml_service_error error = {0};
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &c, &options, &p, &error) == DML_SERVICE_UNSUPPORTED_PROFILE);
  CHECK(p == NULL && strcmp(error.stage, "merge.policy") == 0);
  expected.id = root;
  dml_object_id missing = {{255}};
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &missing, &options, &p, &error) == DML_SERVICE_CONFLICT);
  CHECK(p == NULL && error.cause == DML_INVALID_STATE);
  CHECK(dml_merge_plan_create(tx, DML_REF_TAG, B("main"), &expected, &c, &options, &p, &error) == DML_SERVICE_INVALID_ARGUMENT);
  expected.id = b;
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &c, NULL, &p, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_merge_plan_get(NULL, &info, &error) == DML_SERVICE_INVALID_ARGUMENT);
  dml_txn_abort(&tx);
  /* Two genuine incomparable LCAs, independent of parent-order distance. */
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id xy[] = {b, c}, yx[] = {c, b};
  dml_object_id x = commit(tx, empty, xy, 2), y = commit(tx, empty, yx, 2);
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, B("main"), &x, &(dml_ref_expected){true, b}, NULL));
  p = NULL; expected = (dml_ref_expected){true, x}; options = (dml_merge_options){.strict = true};
  CHECK(dml_merge_plan_create(tx, DML_REF_HEAD, B("main"), &expected, &y, &options, &p, &error) == DML_SERVICE_UNSUPPORTED_PROFILE && p == NULL);
  p = plan(tx, DML_REF_HEAD, x, y, false);
  SERVICE(dml_merge_apply(tx, p, &info, NULL));
  CHECK(info.outcome == DML_MERGE_MERGED && info.base_count == 2);
  CHECK((same(info.bases[0], b) && same(info.bases[1], c)) || (same(info.bases[0], c) && same(info.bases[1], b)));
  dml_merge_plan_free(p); dml_merge_result_free(&info); dml_txn_abort(&tx);
#ifdef DML_MERGE_NATIVE_TEST
  native_checks(repo, root, a, b, c);
#endif
  OK(dml_repo_close(&repo, NULL));
  dml_merge_plan_free(NULL); dml_merge_result_free(NULL);
  puts("Installed native merge plan/apply consumer passed."); return 0;
}

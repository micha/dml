/* External public-header consumer: no private headers, LMDB or Python. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "installed_guarded_refs:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s) - 1})
static dml_object_id put(dml_txn *tx, dml_object_input input) {
  dml_buffer bytes = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &bytes, NULL));
  OK(dml_txn_put_object(tx, input.type, bytes.data, bytes.len, &id, NULL));
  dml_buffer_free(&bytes); return id;
}
static void tip(dml_txn *tx, dml_ref_kind kind, const dml_bytes *remote, dml_bytes name,
                const dml_object_id *expected) {
  bool present = false; dml_object_id id = {0};
  OK(dml_txn_ref_read_raw(tx, kind, remote, name, &present, &id, NULL));
  CHECK(present == (expected != NULL));
  if (expected != NULL) CHECK(memcmp(&id, expected, sizeof(id)) == 0);
}
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  dml_bytes remote = B("origin"), name = B("same");
  dml_ref_expected absent = {0};
  dml_remote_expected definition = {true, B("filesystem"), B("A")};
  dml_remote_expected replacement = {true, B("filesystem"), B("B")};
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = put(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = put(tx, (dml_object_input){.type = DML_REC_COMMIT,
    .value.commit = {.tree = tree}});
  dml_object_id next = put(tx, (dml_object_input){.type = DML_REC_COMMIT,
    .value.commit = {tree, {&root, 1}}});
  OK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, name, &absent, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, name, &root, &absent, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_INDEX, name, &next, &absent, NULL));
  OK(dml_txn_tag_create(tx, name, &next, NULL));
  OK(dml_txn_remote_create(tx, remote, definition.backend, definition.target, NULL));
  dml_tracking_update rows[] = {
    {DML_REF_HEAD, name, {0}, DML_TRACKING_PUT, root},
    {DML_REF_TAG, name, {0}, DML_TRACKING_PUT, next}
  };
  OK(dml_txn_remote_apply_expected(tx, remote, &definition, DML_REMOTE_KEEP, NULL, rows, 2, NULL));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  tip(tx, DML_REF_HEAD, NULL, name, &root); tip(tx, DML_REF_TAG, NULL, name, &next);
  tip(tx, DML_REF_INDEX, NULL, name, &next); tip(tx, DML_REF_HEAD, &remote, name, &root);
  tip(tx, DML_REF_TAG, &remote, name, &next);
  dml_ref_expected root_guard = {true, root};
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, name, &next, &root_guard, NULL));
  rows[0].expected = root_guard; rows[0].target = next;
  rows[1].expected = root_guard; /* Stale final tag guard must undo the prior head write. */
  CHECK(dml_txn_remote_apply_expected(tx, remote, &definition, DML_REMOTE_KEEP, NULL, rows, 2, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_commit(&tx, NULL) == DML_INVALID_STATE); CHECK(tx == NULL);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  tip(tx, DML_REF_HEAD, NULL, name, &root); tip(tx, DML_REF_HEAD, &remote, name, &root);
  rows[0].action = rows[1].action = DML_TRACKING_DELETE;
  rows[1].expected = (dml_ref_expected){true, next};
  OK(dml_txn_remote_apply_expected(tx, remote, &definition, DML_REMOTE_REPLACE, &replacement, rows, 2, NULL));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  tip(tx, DML_REF_HEAD, &remote, name, NULL); tip(tx, DML_REF_TAG, &remote, name, NULL);
  dml_buffer backend = {0}, target = {0};
  OK(dml_txn_remote_get(tx, remote, &backend, &target, NULL));
  CHECK(target.len == 1 && target.data[0] == 'B');
  dml_buffer_free(&backend); dml_buffer_free(&target);
  bool present = true; dml_object_id dirty; memset(&dirty, 0xa5, sizeof(dirty));
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_INDEX, &remote, name, &present, &dirty, NULL) == DML_INVALID_ARGUMENT);
  CHECK(!present); for (size_t i = 0; i < sizeof(dirty.bytes); ++i) CHECK(dirty.bytes[i] == 0);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  puts("Installed guarded ref and atomic definition/tracking consumer passed."); return 0;
}

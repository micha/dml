/* External consumer: only installed public headers and the one libdml archive. */
#include <dml/history.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "installed_history:%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) CHECK((x) == DML_OK)
#define SERVICE(x) CHECK((x) == DML_SERVICE_OK)
static int same(dml_object_id a, dml_object_id b) { return memcmp(a.bytes, b.bytes, 16) == 0; }
static dml_object_id put(dml_txn *tx, dml_object_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(tx, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id commit(dml_txn *tx, dml_object_id tree, dml_object_id *parents, size_t count) {
  dml_object_input input = {.type = DML_REC_COMMIT};
  input.value.commit.tree = tree; input.value.commit.parents = (dml_id_array){parents, count};
  return put(tx, input);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  dml_repo *repo = NULL; dml_txn *tx = NULL;
  dml_repo_options ro = {.create = true};
  OK(dml_repo_open(argv[1], &ro, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = put(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = commit(tx, tree, NULL, 0), first = commit(tx, tree, &root, 1);
  dml_object_id side = commit(tx, tree, &first, 1), parents[] = {first, side};
  dml_object_id merge = commit(tx, tree, parents, 2), expected[] = {merge, first, root, side};
  OK(dml_txn_commit(&tx, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  dml_history_row saved = {0};
  for (unsigned mode = 0; mode < 2; ++mode) {
    dml_history_cursor *cursor = NULL;
    dml_history_options options = {.mode = mode ? DML_HISTORY_ALL_PARENTS : DML_HISTORY_FIRST_PARENT, .limit = UINT64_MAX};
    SERVICE(dml_history_open(tx, &merge, &options, &cursor, NULL));
    for (size_t i = 0; i < (mode ? 4u : 3u); ++i) {
      dml_history_row row = {0}; dml_history_state state = DML_HISTORY_END;
      SERVICE(dml_history_next(cursor, &row, &state, NULL));
      CHECK(state == DML_HISTORY_ROW && same(row.id, expected[i]) && same(row.tree, tree));
      if (i == 0) {
        CHECK(row.parent_count == 2 && same(row.parents[0], first) && same(row.parents[1], side));
        if (mode) { saved = row; memset(&row, 0, sizeof(row)); }
      }
      dml_history_row_free(&row);
    }
    for (unsigned i = 0; i < 2; ++i) {
      dml_history_row row = {0}; dml_history_state state = DML_HISTORY_ROW;
      SERVICE(dml_history_next(cursor, &row, &state, NULL)); CHECK(state == DML_HISTORY_END && row.parents == NULL);
    }
    SERVICE(dml_history_close(&cursor, NULL)); CHECK(cursor == NULL); SERVICE(dml_history_close(&cursor, NULL));
  }
  for (uint64_t limit = 0; limit <= 4; ++limit) {
    dml_history_cursor *cursor = NULL;
    dml_history_options options = {DML_HISTORY_ALL_PARENTS, limit};
    SERVICE(dml_history_open(tx, &merge, &options, &cursor, NULL));
    for (uint64_t i = 0; i <= limit; ++i) {
      dml_history_row row = {0}; dml_history_state state = DML_HISTORY_END;
      SERVICE(dml_history_next(cursor, &row, &state, NULL));
      CHECK(i < limit ? state == DML_HISTORY_ROW && same(row.id, expected[i]) : state == DML_HISTORY_LIMIT);
      dml_history_row_free(&row);
    }
    SERVICE(dml_history_close(&cursor, NULL));
  }
  dml_history_cursor *cursor = NULL;
  dml_history_options options = {DML_HISTORY_FIRST_PARENT, UINT64_MAX};
  dml_service_error error = {0};
  CHECK(dml_history_open(tx, &merge, NULL, &cursor, &error) == DML_SERVICE_INVALID_ARGUMENT && cursor == NULL);
  CHECK(error.code == DML_SERVICE_INVALID_ARGUMENT && strcmp(dml_service_code_name(error.code), "invalid_argument") == 0);
  options.mode = (dml_history_mode)99;
  CHECK(dml_history_open(tx, &merge, &options, &cursor, NULL) == DML_SERVICE_INVALID_ARGUMENT && cursor == NULL);
  dml_txn_abort(&tx); OK(dml_repo_close(&repo, NULL));
  CHECK(same(saved.id, merge) && same(saved.tree, tree) && saved.parent_count == 2 && same(saved.parents[1], side));
  dml_history_row_free(&saved); CHECK(saved.parents == NULL && saved.parent_count == 0);
  puts("Installed history first/all order, dedup, copied rows, zero/finite/unbounded and errors passed.");
  return 0;
}

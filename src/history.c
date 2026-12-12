#include <stdlib.h>
#include <string.h>

#include "dml/history.h"
#include "commit_graph.h"
#include "encoding.h"
#include "repo_internal.h"
#include "service_internal.h"
#include "repo_storage.h"

#ifndef DML_HISTORY_BYTE_LIMIT
#define DML_HISTORY_BYTE_LIMIT (UINT64_C(1) << 40)
#endif
#ifndef DML_HISTORY_VISIT_LIMIT
#define DML_HISTORY_VISIT_LIMIT DML_HISTORY_MAX_COUNT
#endif
#ifndef DML_HISTORY_EDGE_LIMIT
#define DML_HISTORY_EDGE_LIMIT DML_HISTORY_MAX_COUNT
#endif

struct dml_history_cursor {
  dml_txn *txn;
  dml_history_options options;
  dml_commit_graph graph;
  uint64_t emitted, edges, bytes;
  dml_object_id deferred_id;
  dml_bytes deferred_record; /* Borrowed only while the caller snapshot is live. */
  dml_history_state terminal;
  bool finished;
  dml_service_error failure;
};

static bool overlaps(const void *a, size_t alen, const void *b, size_t blen) {
  if (a == NULL || b == NULL || alen == 0 || blen == 0) return false;
  uintptr_t left = (uintptr_t)a, right = (uintptr_t)b;
  return left <= right ? right - left < alen : left - right < blen;
}
static bool zero_id(const dml_object_id *id) {
  static const dml_object_id zero;
  return memcmp(id, &zero, sizeof(*id)) == 0;
}
static bool empty_row(const dml_history_row *row) {
  return row->parents == NULL && row->parent_count == 0 && zero_id(&row->id) && zero_id(&row->tree);
}
static dml_service_code invalid(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, 0,
      "history.arguments", detail);
}
static dml_service_code bounds(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
      "history.bounds", detail);
}
static dml_service_code cursor_failure(dml_history_cursor *cursor,
    const dml_service_error *failure, dml_service_error *error) {
  cursor->failure = *failure;
  cursor->deferred_record = (dml_bytes){0};
  (void)dml_graph_close(&cursor->graph, &cursor->failure);
  if (error != NULL) *error = cursor->failure;
  return cursor->failure.code;
}

void dml_history_row_free(dml_history_row *row) {
  if (row == NULL) return;
  free(row->parents);
  *row = (dml_history_row){0};
}
static dml_service_code cleanup_failure(dml_service_error *error) {
  error->code = DML_SERVICE_RESOURCE_ERROR;
  error->cause = DML_STORAGE_ERROR;
  error->native_code = error->cleanup_native_code;
  memcpy(error->stage, "history.cleanup", sizeof("history.cleanup"));
  memcpy(error->detail, "private history scratch cleanup failed", sizeof("private history scratch cleanup failed"));
  return error->code;
}

dml_service_code dml_history_close(dml_history_cursor **slot, dml_service_error *error) {
  if (overlaps(error, sizeof(*error), slot, slot == NULL ? 0 : sizeof(*slot)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (slot == NULL || *slot == NULL) { dml_service_error_clear(error); return DML_SERVICE_OK; }
  dml_history_cursor *cursor = *slot;
  if (overlaps(error, sizeof(*error), cursor, sizeof(*cursor)) ||
      overlaps(error, sizeof(*error), cursor->txn, sizeof(*cursor->txn)) ||
      overlaps(error, sizeof(*error), cursor->txn->repo, sizeof(*cursor->txn->repo)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (overlaps(slot, sizeof(*slot), cursor, sizeof(*cursor)) ||
      overlaps(slot, sizeof(*slot), cursor->txn, sizeof(*cursor->txn)) ||
      overlaps(slot, sizeof(*slot), cursor->txn->repo, sizeof(*cursor->txn->repo)))
    return invalid(error, "history close slot overlaps owned or borrowed state");
  dml_service_error local = {0};
  int code = dml_graph_close(&cursor->graph, &local);
  free(cursor);
  *slot = NULL;
  if (code != 0) cleanup_failure(&local);
  if (error != NULL) *error = local;
  return local.code;
}

dml_service_code dml_history_open(dml_txn *txn, const dml_object_id *root,
    const dml_history_options *options, dml_history_cursor **out, dml_service_error *error) {
  /* Reject aliases before clearing error or dereferencing a possibly aliased
   * output slot. Invalid overlaps never modify the overlapping error storage. */
  if (overlaps(error, sizeof(*error), txn, txn == NULL ? 0 : sizeof(*txn)) ||
      overlaps(error, sizeof(*error), txn == NULL ? NULL : txn->repo,
          txn == NULL ? 0 : sizeof(*txn->repo)) ||
      overlaps(error, sizeof(*error), out, out == NULL ? 0 : sizeof(*out)) ||
      overlaps(error, sizeof(*error), root, root == NULL ? 0 : sizeof(*root)) ||
      overlaps(error, sizeof(*error), options, options == NULL ? 0 : sizeof(*options)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (txn == NULL || root == NULL || options == NULL || out == NULL)
    return invalid(error, "history requires read transaction, root, options and output");
  if (overlaps(out, sizeof(*out), txn, sizeof(*txn)) ||
      overlaps(out, sizeof(*out), txn->repo, sizeof(*txn->repo)) ||
      overlaps(root, sizeof(*root), txn, sizeof(*txn)) ||
      overlaps(root, sizeof(*root), txn->repo, sizeof(*txn->repo)) ||
      overlaps(options, sizeof(*options), txn, sizeof(*txn)) ||
      overlaps(options, sizeof(*options), txn->repo, sizeof(*txn->repo)) ||
      overlaps(out, sizeof(*out), root, sizeof(*root)) ||
      overlaps(out, sizeof(*out), options, sizeof(*options)) ||
      overlaps(root, sizeof(*root), options, sizeof(*options)) || *out != NULL)
    return invalid(error, "history output must be empty and separate from inputs");
  if (!dml_txn_is_read(txn)) return invalid(error, "history requires a read transaction");
  if (options->mode != DML_HISTORY_FIRST_PARENT && options->mode != DML_HISTORY_ALL_PARENTS)
    return invalid(error, "unsupported history parent mode");
  if (options->limit != DML_HISTORY_NO_LIMIT && options->limit > DML_HISTORY_MAX_COUNT)
    return bounds(error, "history limit exceeds the visit ceiling");
  dml_history_cursor *cursor = calloc(1, sizeof(*cursor));
  if (cursor == NULL) return dml_service_fail(error, DML_SERVICE_RESOURCE_ERROR,
      DML_OUT_OF_MEMORY, 0, "history.open", "allocating history cursor");
  cursor->txn = txn;
  cursor->options = *options;
  dml_service_error local = {0};
  dml_service_code status = dml_graph_open(&cursor->graph, &local);
  if (status == DML_SERVICE_OK)
    status = dml_graph_push(&cursor->graph, (dml_graph_task){.id = *root}, &local);
  if (status == DML_SERVICE_OK) status = dml_graph_flush(&cursor->graph, &local);
  if (status != DML_SERVICE_OK) {
    (void)dml_graph_close(&cursor->graph, &local);
    free(cursor);
    if (error != NULL) *error = local;
    return status;
  }
  *out = cursor;
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}

static dml_service_code expand_deferred(dml_history_cursor *cursor, dml_service_error *error) {
  if (cursor->deferred_record.data == NULL) return DML_SERVICE_OK;
  size_t count = dml_read_u32_le(cursor->deferred_record.data + 36);
  if (cursor->options.mode == DML_HISTORY_FIRST_PARENT && count > 1) count = 1;
  if (count > DML_HISTORY_EDGE_LIMIT - cursor->edges)
    return bounds(error, "history parent-edge ceiling exceeded");
  cursor->edges += count;
  dml_service_code status = dml_graph_push(&cursor->graph,
      (dml_graph_task){.id = cursor->deferred_id, .exit = 1}, error);
  for (size_t i = count; status == DML_SERVICE_OK && i != 0; i--) {
    dml_graph_task parent = {0};
    memcpy(parent.id.bytes, cursor->deferred_record.data + 40 + (i - 1) * 16, 16);
    status = dml_graph_push(&cursor->graph, parent, error);
  }
  cursor->deferred_record = (dml_bytes){0};
  return status;
}

dml_service_code dml_history_next(dml_history_cursor *cursor, dml_history_row *row,
    dml_history_state *state, dml_service_error *error) {
  if (overlaps(error, sizeof(*error), cursor == NULL ? NULL : cursor->txn,
          cursor == NULL ? 0 : sizeof(*cursor->txn)) ||
      overlaps(error, sizeof(*error), cursor == NULL ? NULL : cursor->txn->repo,
          cursor == NULL ? 0 : sizeof(*cursor->txn->repo)) ||
      overlaps(error, sizeof(*error), cursor, cursor == NULL ? 0 : sizeof(*cursor)) ||
      overlaps(error, sizeof(*error), row, row == NULL ? 0 : sizeof(*row)) ||
      overlaps(error, sizeof(*error), state, state == NULL ? 0 : sizeof(*state)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (cursor == NULL || row == NULL || state == NULL)
    return invalid(error, "history requires cursor, empty row and state output");
  if (overlaps(row, sizeof(*row), state, sizeof(*state)) ||
      overlaps(row, sizeof(*row), cursor, sizeof(*cursor)) ||
      overlaps(state, sizeof(*state), cursor, sizeof(*cursor)) ||
      overlaps(row, sizeof(*row), cursor->txn, sizeof(*cursor->txn)) ||
      overlaps(state, sizeof(*state), cursor->txn, sizeof(*cursor->txn)) ||
      overlaps(row, sizeof(*row), cursor->txn->repo, sizeof(*cursor->txn->repo)) ||
      overlaps(state, sizeof(*state), cursor->txn->repo, sizeof(*cursor->txn->repo)) || !empty_row(row))
    return invalid(error, "history row must be empty and outputs separate from state");
  if (cursor->failure.code != DML_SERVICE_OK) {
    if (error != NULL) *error = cursor->failure;
    return cursor->failure.code;
  }
  if (cursor->finished) {
    *state = cursor->terminal;
    dml_service_error_clear(error);
    return DML_SERVICE_OK;
  }
  /* Deliberately before expanding the last row, inspecting pending work or
   * resolving any parent. An exact-last-row limit is still only a limit. */
  if (cursor->emitted >= cursor->options.limit) {
    cursor->finished = true;
    cursor->terminal = DML_HISTORY_LIMIT;
    cursor->deferred_record = (dml_bytes){0};
    dml_service_error cleanup = {0};
    if (dml_graph_close(&cursor->graph, &cleanup) != 0) {
      cleanup_failure(&cleanup);
      return cursor_failure(cursor, &cleanup, error);
    }
    *state = cursor->terminal;
    dml_service_error_clear(error);
    return DML_SERVICE_OK;
  }
  dml_service_error local = {0};
  dml_service_code status = expand_deferred(cursor, &local);
  while (status == DML_SERVICE_OK && cursor->graph.pending != 0) {
    dml_graph_task task;
    status = dml_graph_pop(&cursor->graph, &task, &local);
    if (status != DML_SERVICE_OK) break;
    if (task.exit) {
      status = dml_graph_mark(&cursor->graph, &task.id, 2, &local);
      continue;
    }
    uint8_t prior;
    status = dml_graph_state(&cursor->graph, &task.id, &prior, &local);
    if (status != DML_SERVICE_OK) break;
    if (prior == 2) continue;
    if (prior == 1) {
      status = dml_service_fail(&local, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0,
          "history.walk", "cycle in visited commit history");
      break;
    }
    if (cursor->emitted >= DML_HISTORY_VISIT_LIMIT) {
      status = bounds(&local, "history visit ceiling exceeded");
      break;
    }
    dml_bytes packed = {0};
    dml_error core = {0};
    dml_status cause = dml_txn_borrow_object(cursor->txn, DML_REC_COMMIT, &task.id,
        DML_HISTORY_MAX_RECORD, &packed, &core);
    if (cause != DML_OK) {
      status = dml_service_from_core(&local, &core, "history.read", cursor->emitted != 0);
      break;
    }
    if (packed.len > DML_HISTORY_BYTE_LIMIT - cursor->bytes) {
      status = bounds(&local, "history visited-byte ceiling exceeded");
      break;
    }
    /* borrow_object already checked envelope, commit type/body and identity.
     * Copy only this visited commit; do not inspect its tree or parent targets. */
    dml_history_row result = {.id = task.id, .parent_count = dml_read_u32_le(packed.data + 36)};
    memcpy(result.tree.bytes, packed.data + 20, 16);
    if (result.parent_count != 0) {
      result.parents = malloc(result.parent_count * sizeof(*result.parents));
      if (result.parents == NULL) {
        status = dml_service_fail(&local, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY,
            0, "history.row", "copying commit parents");
        break;
      }
      memcpy(result.parents, packed.data + 40, result.parent_count * sizeof(*result.parents));
    }
    status = dml_graph_mark(&cursor->graph, &task.id, 1, &local);
    if (status == DML_SERVICE_OK) status = dml_graph_flush(&cursor->graph, &local);
    if (status != DML_SERVICE_OK) { dml_history_row_free(&result); break; }
    cursor->emitted++;
    cursor->bytes += packed.len;
    cursor->deferred_id = task.id;
    cursor->deferred_record = packed;
    *row = result;
    *state = DML_HISTORY_ROW;
    dml_service_error_clear(error);
    return DML_SERVICE_OK;
  }
  if (status != DML_SERVICE_OK) return cursor_failure(cursor, &local, error);
  cursor->finished = true;
  cursor->terminal = DML_HISTORY_END;
  if (dml_graph_close(&cursor->graph, &local) != 0) {
    cleanup_failure(&local);
    return cursor_failure(cursor, &local, error);
  }
  *state = cursor->terminal;
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}

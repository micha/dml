#include <stdlib.h>
#include <string.h>
#include <xxhash.h>

#include "dml/transfer.h"
#include "encoding.h"
#include "error_internal.h"
#include "object_internal.h"
#include "repo_internal.h"

/* Local apply validates the complete tracking closure without any wire-format
 * limits. This index is only a transaction-local traversal, never a transfer. */
typedef struct { dml_object_id id; dml_record_type type; bool finished; } entry;
typedef struct { size_t entry; dml_object_refs refs; } frame;
typedef struct {
  entry *entries;
  size_t count, capacity;
  size_t *slots, slot_count;
  frame *stack;
  size_t depth, stack_capacity;
} closure;

static dml_status fail(dml_error *error, dml_status status, const char *detail) {
  return dml_set_error(error, status, 0, detail);
}
static bool equal(const dml_object_id *a, const dml_object_id *b) {
  return memcmp(a->bytes, b->bytes, DML_OBJECT_ID_SIZE) == 0;
}
static size_t slot(const closure *c, dml_record_type type, const dml_object_id *id) {
  size_t at = (size_t)XXH64(id->bytes, DML_OBJECT_ID_SIZE, type) & (c->slot_count - 1);
  while (c->slots[at] != 0) {
    const entry *e = &c->entries[c->slots[at] - 1];
    if (e->type == type && equal(&e->id, id)) break;
    at = (at + 1) & (c->slot_count - 1);
  }
  return at;
}
static size_t find(const closure *c, dml_record_type type, const dml_object_id *id) {
  if (c->slot_count == 0) return SIZE_MAX;
  size_t found = c->slots[slot(c, type, id)];
  return found == 0 ? SIZE_MAX : found - 1;
}
static void *grow(void *data, size_t *capacity, size_t width) {
  if (*capacity > SIZE_MAX / 2) return NULL;
  size_t next = *capacity == 0 ? 16 : *capacity * 2, bytes;
  if (!dml_size_mul(next, width, &bytes)) return NULL;
  void *result = realloc(data, bytes);
  if (result != NULL) *capacity = next;
  return result;
}
static dml_status push(dml_txn *txn, closure *c, dml_record_type type,
                        const dml_object_id *id, dml_error *error) {
  dml_bytes record;
  dml_status status = dml_txn_borrow_object(txn, type, id, SIZE_MAX, &record, error);
  if (status != DML_OK) return status;
  if (type == DML_REC_NODE && dml_read_u32_le(record.data + 20) == DML_NODE_ERROR) {
    dml_object_id target; memcpy(target.bytes, record.data + 24, DML_OBJECT_ID_SIZE);
    dml_bytes datum;
    status = dml_txn_borrow_object(txn, DML_REC_DATUM, &target, SIZE_MAX, &datum, error);
    if (status != DML_OK) return status;
    if (dml_read_u32_le(datum.data + 20) != DML_DATUM_ERROR)
      return fail(error, DML_INVALID_KIND, "error node target is not an error datum");
  }
  if (c->count == c->capacity) {
    entry *grown = grow(c->entries, &c->capacity, sizeof(*grown));
    if (grown == NULL) return fail(error, DML_OUT_OF_MEMORY, "growing closure entries");
    c->entries = grown;
  }
  if (c->depth == c->stack_capacity) {
    frame *grown = grow(c->stack, &c->stack_capacity, sizeof(*grown));
    if (grown == NULL) return fail(error, DML_OUT_OF_MEMORY, "growing closure stack");
    c->stack = grown;
  }
  if (c->count == c->slot_count / 2) {
    if (c->slot_count > SIZE_MAX / 2) return fail(error, DML_OUT_OF_MEMORY, "growing closure index");
    size_t count = c->slot_count == 0 ? 32 : c->slot_count * 2;
    size_t *slots = calloc(count, sizeof(*slots));
    if (slots == NULL) return fail(error, DML_OUT_OF_MEMORY, "growing closure index");
    free(c->slots); c->slots = slots; c->slot_count = count;
    for (size_t i = 0; i < c->count; ++i)
      c->slots[slot(c, c->entries[i].type, &c->entries[i].id)] = i + 1;
  }
  c->entries[c->count] = (entry){.type = type, .id = *id};
  c->slots[slot(c, type, id)] = c->count + 1;
  frame *f = &c->stack[c->depth++]; f->entry = c->count++;
  dml_object_refs_init(&f->refs, record.data, type);
  return DML_OK;
}
static dml_status walk(dml_txn *txn, closure *c, const dml_object_id *root, dml_error *error) {
  dml_status status = push(txn, c, DML_REC_COMMIT, root, error);
  while (status == DML_OK && c->depth != 0) {
    frame *f = &c->stack[c->depth - 1];
    dml_record_type type; dml_object_id id;
    if (!dml_object_refs_next(&f->refs, &type, &id)) {
      c->entries[f->entry].finished = true; --c->depth;
    } else {
      size_t old = find(c, type, &id);
      if (old == SIZE_MAX) status = push(txn, c, type, &id, error);
      else if (!c->entries[old].finished) status = fail(error, DML_INTEGRITY_ERROR, "cycle in tracking closure");
    }
  }
  return status;
}
static dml_status check_refs(dml_txn *txn, dml_bytes remote, dml_bytes tracking_name,
                              const dml_object_id *expected_tracking, dml_bytes head_name,
                              const dml_object_id *expected_head, dml_error *error) {
  dml_object_id actual;
  dml_status status = dml_txn_read_ref_id(txn, &remote, tracking_name, &actual, error);
  if (status != DML_OK) return status;
  if (!equal(&actual, expected_tracking)) return fail(error, DML_INVALID_STATE, "tracking ref differs from expectation");
  status = dml_txn_read_ref_id(txn, NULL, head_name, &actual, error);
  if (status == DML_NOT_FOUND && expected_head == NULL) { dml_error_clear(error); return DML_OK; }
  if (status == DML_NOT_FOUND || (status == DML_OK &&
      (expected_head == NULL || !equal(&actual, expected_head))))
    return fail(error, DML_INVALID_STATE, "head differs from expectation");
  return status;
}
dml_status dml_repo_apply_tracking(dml_repo *repo, dml_bytes remote, dml_bytes tracking_name,
                                   const dml_object_id *expected_tracking, dml_bytes head_name,
                                   const dml_object_id *expected_head, dml_error *error) {
  if (expected_tracking == NULL) return fail(error, DML_INVALID_ARGUMENT, "expected tracking ID is required");
  dml_error_clear(error);
  dml_status status = dml_repo_transfer_ready(repo, error);
  if (status == DML_OK) status = dml_name_validate(remote, error);
  if (status == DML_OK) status = dml_name_validate(tracking_name, error);
  if (status == DML_OK) status = dml_name_validate(head_name, error);
  if (status != DML_OK) return status;
  dml_txn *txn = NULL;
  status = dml_txn_begin(repo, DML_TXN_WRITE, &txn, error);
  if (status == DML_OK) status = check_refs(txn, remote, tracking_name, expected_tracking, head_name, expected_head, error);
  closure c = {0};
  if (status == DML_OK) {
    status = walk(txn, &c, expected_tracking, error);
    if (status == DML_NOT_FOUND) status = fail(error, DML_INTEGRITY_ERROR, "tracking closure is missing an object");
    if (status == DML_OK && expected_head != NULL && find(&c, DML_REC_COMMIT, expected_head) == SIZE_MAX)
      status = fail(error, DML_INVALID_STATE, "head would not fast-forward");
  }
  free(c.stack); free(c.slots); free(c.entries);
  bool same = expected_head != NULL && equal(expected_head, expected_tracking);
  if (status == DML_OK && !same) {
    status = dml_txn_write_ref(txn, NULL, head_name, expected_tracking, expected_head == NULL, error);
    if (status == DML_OK) return dml_txn_commit(&txn, error);
  }
  dml_txn_abort(&txn);
  return status;
}

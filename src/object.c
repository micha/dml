#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dml/object.h"
#include "encoding.h"
#include "error_internal.h"
#include "object_internal.h"
#include "record_internal.h"

static int alphanumeric(uint8_t byte) {
  return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
         (byte >= '0' && byte <= '9');
}

dml_status dml_name_validate(dml_bytes name, dml_error *error) {
  if (name.data == NULL || name.len == 0 || name.len > DML_NAME_MAX_SIZE) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "name must contain 1..128 ASCII bytes");
  }
  for (size_t i = 0; i < name.len; i++) {
    uint8_t byte = name.data[i];
    if (!alphanumeric(byte) && (i == 0 || (byte != '.' && byte != '_' && byte != '-'))) {
      return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "name is outside the ASCII name profile");
    }
  }
  return DML_OK;
}

static int compare_names(dml_bytes left, dml_bytes right) {
  size_t common = left.len < right.len ? left.len : right.len;
  int order = memcmp(left.data, right.data, common);
  if (order != 0) return order;
  return (left.len > right.len) - (left.len < right.len);
}

static int compare_entries(const void *left, const void *right) {
  return compare_names(((const dml_tree_entry *)left)->name,
                       ((const dml_tree_entry *)right)->name);
}

static dml_status invalid(dml_error *error, dml_status status, const char *detail) {
  return dml_set_error(error, status, 0, detail);
}

static dml_status named_error(dml_error *error, dml_status status, uint16_t type,
                               const char *reason) {
  char detail[128];
  snprintf(detail, sizeof(detail), "record_type=%s;detail=%s",
           type == DML_REC_DAG ? "dag" : "tree", reason);
  return invalid(error, status, detail);
}

static int compare_parent_ids(const void *left, const void *right) {
  return memcmp(left, right, DML_OBJECT_ID_SIZE);
}

static dml_status validate_parents(const uint8_t *parents, size_t count, dml_error *error) {
  bool duplicate = false;
  if (count <= 32) {
    for (size_t i = 1; i < count && !duplicate; i++) {
      for (size_t j = 0; j < i; j++) {
        if (compare_parent_ids(parents + i * DML_OBJECT_ID_SIZE,
                               parents + j * DML_OBJECT_ID_SIZE) == 0) {
          duplicate = true;
          break;
        }
      }
    }
  } else {
    /* Keep the packed parent order. Sort a copy rather than checking every pair. */
    size_t bytes = count * DML_OBJECT_ID_SIZE;
    uint8_t *sorted = malloc(bytes);
    if (sorted == NULL) return invalid(error, DML_OUT_OF_MEMORY, "copying commit parents");
    memcpy(sorted, parents, bytes);
    qsort(sorted, count, DML_OBJECT_ID_SIZE, compare_parent_ids);
    for (size_t i = 1; i < count; i++) {
      if (compare_parent_ids(sorted + (i - 1) * DML_OBJECT_ID_SIZE,
                             sorted + i * DML_OBJECT_ID_SIZE) == 0) {
        duplicate = true;
        break;
      }
    }
    free(sorted);
  }
  return duplicate ? invalid(error, DML_INVALID_PAYLOAD, "record_type=commit;detail=duplicate_parent")
                   : DML_OK;
}

/* Only called after envelope validation. Bounds are checked before each load. */
dml_status dml_validate_object(const uint8_t *data, size_t len, uint16_t type,
                                 dml_error *error) {
  if (type == DML_REC_NODE) {
    if (len != 40) return invalid(error, DML_INVALID_BOUNDS, "record_type=node;detail=size");
    uint32_t kind = dml_read_u32_le(data + 20);
    if (kind != DML_NODE_LITERAL && kind != DML_NODE_SUBDAG && kind != DML_NODE_ERROR) {
      return invalid(error, DML_INVALID_KIND, "record_type=node;detail=unsupported_kind");
    }
    return DML_OK;
  }
  if (type == DML_REC_COMMIT) {
    if (len < 40) return invalid(error, DML_INVALID_BOUNDS, "record_type=commit;detail=size");
    size_t count = dml_read_u32_le(data + 36);
    if (count != (len - 40) / 16 || (len - 40) % 16 != 0) {
      return invalid(error, DML_INVALID_BOUNDS, "record_type=commit;detail=parent_count");
    }
    return validate_parents(data + 40, count, error);
  }
  size_t base = type == DML_REC_DAG ? 40 : 24;
  if (len < base) return named_error(error, DML_INVALID_BOUNDS, type, "size");
  size_t count = dml_read_u32_le(data + base - 4);
  size_t offset = base;
  dml_bytes previous = {0};
  /* Minimum entry size is 4 + 1 + 16, so oversized counts fail immediately. */
  if (count > (len - offset) / 21) {
    return named_error(error, DML_INVALID_BOUNDS, type, "entry_count");
  }
  for (size_t i = 0; i < count; i++) {
    if (len - offset < 4) {
      return named_error(error, DML_INVALID_BOUNDS, type, "name_length");
    }
    size_t name_len = dml_read_u32_le(data + offset);
    offset += 4;
    if (len - offset < 16 || name_len > len - offset - 16) {
      return named_error(error, DML_INVALID_BOUNDS, type, "entry_bounds");
    }
    dml_bytes name = {data + offset, name_len};
    if (dml_name_validate(name, NULL) != DML_OK) {
      return named_error(error, DML_INVALID_PAYLOAD, type, "name_profile");
    }
    if (i != 0 && compare_names(previous, name) >= 0) {
      return named_error(error, DML_INVALID_PAYLOAD, type, "names_not_strictly_sorted");
    }
    previous = name;
    offset += name_len + 16;
  }
  return offset == len ? DML_OK : named_error(error, DML_INVALID_BOUNDS, type, "trailing_bytes");
}

void dml_object_refs_init(dml_object_refs *refs, const uint8_t *data, dml_record_type type) {
  *refs = (dml_object_refs){.record_type = type};
  switch (type) {
    case DML_REC_DATUM: {
      uint32_t kind = dml_read_u32_le(data + 20);
      if (kind == DML_DATUM_ERROR) {
        refs->type = DML_REC_DATUM;
        refs->remaining = 1;
        refs->next = data + DML_DATUM_PREFIX_SIZE;
      } else if (kind >= DML_DATUM_LIST) {
        refs->type = DML_REC_DATUM;
        refs->remaining = (size_t)dml_read_u32_le(data + DML_DATUM_PREFIX_SIZE) *
                          (kind == DML_DATUM_MAP ? 2 : 1);
        refs->next = data + DML_DATUM_PREFIX_SIZE + 4;
      }
      break;
    }
    case DML_REC_NODE:
      refs->type = dml_read_u32_le(data + 20) == DML_NODE_SUBDAG ? DML_REC_DAG : DML_REC_DATUM;
      refs->next = data + 24;
      refs->remaining = 1;
      break;
    case DML_REC_DAG:
    case DML_REC_COMMIT:
      refs->type = type == DML_REC_DAG ? DML_REC_NODE : DML_REC_TREE;
      refs->next = data + 20;
      refs->remaining = (size_t)dml_read_u32_le(data + 36) + 1;
      refs->first = true;
      break;
    case DML_REC_TREE:
      refs->type = DML_REC_DAG;
      refs->next = data + 24;
      refs->remaining = dml_read_u32_le(data + 20);
      break;
    default:
      break;
  }
}

bool dml_object_refs_next(dml_object_refs *refs, dml_record_type *type, dml_object_id *id) {
  if (refs->remaining == 0) return false;
  *type = refs->type;
  refs->remaining--;
  if (refs->first) {
    memcpy(id->bytes, refs->next, DML_OBJECT_ID_SIZE);
    refs->next += DML_OBJECT_ID_SIZE + 4; /* Skip the count after the leading ID. */
    refs->first = false;
    if (refs->record_type == DML_REC_COMMIT) refs->type = DML_REC_COMMIT;
  } else if (refs->record_type == DML_REC_DAG || refs->record_type == DML_REC_TREE) {
    dml_bytes name;
    dml_named_entry_next(&refs->next, &name, id);
  } else {
    memcpy(id->bytes, refs->next, DML_OBJECT_ID_SIZE);
    refs->next += DML_OBJECT_ID_SIZE;
  }
  return true;
}

struct dml_dependency_cursor {
  dml_bytes packed;
  dml_object_refs refs;
};

/* Subtract addresses rather than adding lengths, so even rejected oversized
 * spans cannot wrap an endpoint. Callers still supply valid output objects. */
static bool overlaps(const void *left, size_t left_len, const void *right, size_t right_len) {
  if (left_len == 0 || right_len == 0) return false;
  uintptr_t a = (uintptr_t)left, b = (uintptr_t)right;
  return a <= b ? b - a < left_len : a - b < right_len;
}

dml_status dml_dependencies_open(dml_bytes packed, dml_dependency_cursor **out,
                                  dml_error *error) {
  if (out == NULL ||
      (packed.len <= UINT32_MAX && overlaps(out, sizeof(*out), packed.data, packed.len)) ||
      *out != NULL) {
    return invalid(error, DML_INVALID_ARGUMENT, "dependency output must be empty and separate from input");
  }
  dml_status status = dml_record_validate(packed.data, packed.len, error);
  if (status != DML_OK) return status;
  dml_record_type type = (dml_record_type)dml_read_u16_le(packed.data + 6);
  if (type < DML_REC_DATUM || type > DML_REC_COMMIT) {
    return invalid(error, DML_INVALID_KIND, "record is not immutable");
  }
  dml_dependency_cursor *cursor = malloc(sizeof(*cursor));
  if (cursor == NULL) return invalid(error, DML_OUT_OF_MEMORY, "allocating dependency cursor");
  cursor->packed = packed;
  dml_object_refs_init(&cursor->refs, packed.data, type);
  *out = cursor;
  return DML_OK;
}

dml_status dml_dependencies_next(dml_dependency_cursor *cursor, bool *has_value,
                                  dml_record_type *kind, dml_object_id *id,
                                  dml_error *error) {
  if (cursor == NULL || has_value == NULL || kind == NULL || id == NULL) {
    return invalid(error, DML_INVALID_ARGUMENT, "invalid dependency cursor or outputs");
  }
  const void *outputs[] = {has_value, kind, id};
  const size_t sizes[] = {sizeof(*has_value), sizeof(*kind), sizeof(*id)};
  for (size_t i = 0; i < 3; i++) {
    if (overlaps(outputs[i], sizes[i], cursor, sizeof(*cursor)) ||
        overlaps(outputs[i], sizes[i], cursor->packed.data, cursor->packed.len)) {
      return invalid(error, DML_INVALID_ARGUMENT, "dependency outputs overlap borrowed state");
    }
    for (size_t j = 0; j < i; j++) {
      if (overlaps(outputs[i], sizes[i], outputs[j], sizes[j])) {
        return invalid(error, DML_INVALID_ARGUMENT, "dependency outputs overlap");
      }
    }
  }
  dml_error_clear(error);
  *has_value = dml_object_refs_next(&cursor->refs, kind, id);
  return DML_OK;
}

void dml_dependencies_close(dml_dependency_cursor *cursor) {
  free(cursor);
}

dml_status dml_object_decode(const uint8_t *data, size_t len, dml_object_view *out,
                              dml_error *error) {
  if (out == NULL) return invalid(error, DML_INVALID_ARGUMENT, "object view is null");
  memset(out, 0, sizeof(*out));
  dml_status status = dml_record_validate(data, len, error);
  if (status != DML_OK) return status;
  uint16_t type = dml_read_u16_le(data + 6);
  if (type < DML_REC_NODE || type > DML_REC_COMMIT) { /* LCOV_EXCL_BR_LINE: validate() permits only META..COMMIT. */
    return invalid(error, DML_INVALID_KIND, "record is not a node/DAG/tree/commit");
  }
  out->record = data;
  out->record_len = len;
  out->type = (dml_record_type)type;
  if (type != DML_REC_TREE) memcpy(out->reference.bytes, data + (type == DML_REC_NODE ? 24 : 20), 16);
  if (type == DML_REC_NODE) out->node_kind = dml_read_u32_le(data + 20);
  if (type == DML_REC_TREE) out->count = dml_read_u32_le(data + 20);
  if (type == DML_REC_DAG || type == DML_REC_COMMIT) out->count = dml_read_u32_le(data + 36);
  return DML_OK;
}

dml_status dml_object_view_entry(const dml_object_view *view, size_t index,
                                  dml_tree_entry *out, dml_error *error) {
  if (view == NULL || out == NULL || view->type != DML_REC_TREE || index >= view->count) {
    return invalid(error, DML_INVALID_ARGUMENT, "invalid tree entry access");
  }
  const uint8_t *cursor = dml_named_entries_begin(view);
  for (size_t i = 0; i < index; i++) cursor += 20 + dml_read_u32_le(cursor);
  dml_named_entry_next(&cursor, &out->name, &out->dag);
  return DML_OK;
}

dml_status dml_object_view_binding(const dml_object_view *view, size_t index,
                                    dml_dag_binding *out, dml_error *error) {
  if (view == NULL || out == NULL || view->type != DML_REC_DAG || index >= view->count) {
    return invalid(error, DML_INVALID_ARGUMENT, "invalid DAG binding access");
  }
  const uint8_t *cursor = dml_named_entries_begin(view);
  for (size_t i = 0; i < index; i++) cursor += 20 + dml_read_u32_le(cursor);
  dml_named_entry_next(&cursor, &out->name, &out->node);
  return DML_OK;
}

dml_status dml_object_view_parent(const dml_object_view *view, size_t index,
                                   dml_object_id *out, dml_error *error) {
  if (view == NULL || out == NULL || view->type != DML_REC_COMMIT || index >= view->count) {
    return invalid(error, DML_INVALID_ARGUMENT, "invalid commit parent access");
  }
  memcpy(out->bytes, view->record + 40 + index * 16, 16);
  return DML_OK;
}

dml_status dml_object_encode(const dml_object_input *input, dml_buffer *out,
                              dml_error *error) {
  if (input == NULL || out == NULL || out->data != NULL || out->len != 0) {
    return invalid(error, DML_INVALID_ARGUMENT, "invalid object encode arguments");
  }
  dml_error_clear(error);
  size_t len;
  dml_tree_entry *sorted = NULL;
  switch (input->type) {
    case DML_REC_NODE:
      if (input->value.node.kind != DML_NODE_LITERAL && input->value.node.kind != DML_NODE_SUBDAG &&
          input->value.node.kind != DML_NODE_ERROR) {
        return invalid(error, DML_INVALID_KIND, "record_type=node;detail=unsupported_kind");
      }
      len = 40;
      break;
    case DML_REC_COMMIT: {
      dml_id_array parents = input->value.commit.parents;
      if (parents.items == NULL && parents.count != 0) {
        return invalid(error, DML_INVALID_ARGUMENT, "invalid parent array");
      }
      if (!dml_size_mul(parents.count, 16, &len) || !dml_size_add(len, 40, &len) || len > UINT32_MAX) {
        return invalid(error, DML_INVALID_BOUNDS, "commit is too large");
      }
      break;
    }
    case DML_REC_DAG:
    case DML_REC_TREE: {
      int dag = input->type == DML_REC_DAG;
      size_t count = dag ? input->value.dag.count : input->value.tree.count;
      const void *items = dag ? (const void *)input->value.dag.items : input->value.tree.items;
      if (items == NULL && count != 0) return named_error(error, DML_INVALID_ARGUMENT, input->type, "invalid_array");
      len = dag ? 40 : 24;
      if (count > (UINT32_MAX - len) / 21) return named_error(error, DML_INVALID_BOUNDS, input->type, "too_large");
      for (size_t i = 0; i < count; i++) {
        dml_bytes name = dag ? input->value.dag.items[i].name : input->value.tree.items[i].name;
        dml_status status = dml_name_validate(name, error);
        if (status != DML_OK) return named_error(error, status, input->type, "name_profile");
        /* No-value multi-GiB repetition of checked arithmetic; see tests/coverage-exclusions.md. */
        if (!dml_size_add(len, 20 + name.len, &len) || len > UINT32_MAX) { /* LCOV_EXCL_BR_LINE */
          return named_error(error, DML_INVALID_BOUNDS, input->type, "too_large"); /* LCOV_EXCL_LINE */
        }
      }
      if (count != 0) {
        size_t allocation;
        /* Valid u32-bounded counts cannot overflow allocation size on supported 64-bit hosts. */
        if (!dml_size_mul(count, sizeof(*sorted), &allocation)) { /* LCOV_EXCL_BR_LINE */
          return named_error(error, DML_INVALID_BOUNDS, input->type, "array_too_large"); /* LCOV_EXCL_LINE */
        }
        sorted = malloc(allocation);
        if (sorted == NULL) return named_error(error, DML_OUT_OF_MEMORY, input->type, "allocating_entries");
        for (size_t i = 0; i < count; i++) {
          sorted[i].name = dag ? input->value.dag.items[i].name : input->value.tree.items[i].name;
          sorted[i].dag = dag ? input->value.dag.items[i].node : input->value.tree.items[i].dag;
        }
        qsort(sorted, count, sizeof(*sorted), compare_entries);
      }
      break;
    }
    default: return invalid(error, DML_INVALID_KIND, "unsupported object type");
  }
  uint8_t *data = malloc(len);
  if (data == NULL) {
    free(sorted);
    return invalid(error, DML_OUT_OF_MEMORY, "allocating object record");
  }
  dml_encode_header(data, input->type, (uint32_t)len);
  switch (input->type) { /* LCOV_EXCL_BR_LINE: exhaustive after the first switch; cases tested. */
    case DML_REC_NODE:
      dml_write_u32_le(data + 20, input->value.node.kind);
      memcpy(data + 24, input->value.node.target.bytes, 16);
      break;
    case DML_REC_COMMIT:
      memcpy(data + 20, input->value.commit.tree.bytes, 16);
      dml_write_u32_le(data + 36, (uint32_t)input->value.commit.parents.count);
      if (input->value.commit.parents.count != 0) {
        memcpy(data + 40, input->value.commit.parents.items, input->value.commit.parents.count * 16);
      }
      break;
    case DML_REC_DAG:
    case DML_REC_TREE: {
      int dag = input->type == DML_REC_DAG;
      size_t count = dag ? input->value.dag.count : input->value.tree.count;
      size_t offset = dag ? 40 : 24;
      if (dag) memcpy(data + 20, input->value.dag.root.bytes, 16);
      dml_write_u32_le(data + offset - 4, (uint32_t)count);
      for (size_t i = 0; i < count; i++) {
        dml_write_u32_le(data + offset, (uint32_t)sorted[i].name.len);
        memcpy(data + offset + 4, sorted[i].name.data, sorted[i].name.len);
        memcpy(data + offset + 4 + sorted[i].name.len, sorted[i].dag.bytes, 16);
        offset += 20 + sorted[i].name.len;
      }
      break;
    }
    default: break; /* LCOV_EXCL_LINE: Type checked above. */
  }
  free(sorted);
  dml_status status = dml_validate_object(data, len, input->type, error);
  if (status != DML_OK) {
    free(data);
    return status;
  }
  out->data = data;
  out->len = len;
  return DML_OK;
}

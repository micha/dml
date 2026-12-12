#ifndef DML_OBJECT_H
#define DML_OBJECT_H

#include "dml/record.h"

#define DML_NODE_LITERAL 1
#define DML_NODE_SUBDAG 2
#define DML_NODE_ERROR 3
#define DML_NAME_MAX_SIZE 128

typedef struct {
  dml_bytes name;
  dml_object_id dag;
} dml_tree_entry;

typedef struct {
  dml_bytes name;
  dml_object_id node;
} dml_dag_binding;

typedef struct {
  dml_record_type type;
  union {
    struct { uint32_t kind; dml_object_id target; } node;
    struct { dml_object_id root; const dml_dag_binding *items; size_t count; } dag;
    struct { const dml_tree_entry *items; size_t count; } tree;
    struct { dml_object_id tree; dml_id_array parents; } commit;
  } value;
} dml_object_input;

typedef struct {
  const uint8_t *record;
  size_t record_len;
  dml_record_type type;
  uint32_t node_kind; /* Zero except for nodes. */
  /* Datum/DAG target for a node, root for a DAG, tree for a commit; zero for a tree. */
  dml_object_id reference;
  size_t count; /* DAG bindings, tree entries or commit parents. */
} dml_object_view;

/* Names: 1..128 ASCII bytes, alphanumeric first, then alphanumeric, '.', '_' or '-'. */
dml_status dml_name_validate(dml_bytes name, dml_error *error);

typedef struct dml_dependency_cursor dml_dependency_cursor;

/* Checked, nonrecursive typed dependencies of one immutable packed record.
 * Open validates the complete datum/node/DAG/tree/commit before allocating;
 * *out must be null and remains unchanged on failure. The cursor borrows packed
 * bytes, which the caller must retain unchanged until close. Optional error
 * storage must be separate from input, output and cursor state on all calls.
 * No repository or transaction is used. Cursor state is constant-sized; validation may allocate.
 * Order is packed semantic order, including map keys then values, DAG root then
 * bindings, and commit tree then every ordered parent. Repeats are preserved. */
dml_status dml_dependencies_open(dml_bytes packed, dml_dependency_cursor **out,
                                  dml_error *error);
/* All outputs are required and must not overlap each other, cursor state or
 * borrowed bytes. Failure leaves outputs and position unchanged. IDs are copied.
 * EOF is repeatable DML_OK with *has_value=false and kind/id unchanged. */
dml_status dml_dependencies_next(dml_dependency_cursor *cursor, bool *has_value,
                                  dml_record_type *kind, dml_object_id *id,
                                  dml_error *error);
/* Accepts null. Invalid/freed pointers remain caller misuse. */
void dml_dependencies_close(dml_dependency_cursor *cursor);
/* Encodes node/DAG/tree/commit. Output must be empty; failures leave it empty. */
dml_status dml_object_encode(const dml_object_input *input, dml_buffer *out,
                              dml_error *error);
/* Views and tree-entry names borrow the original packed bytes. */
dml_status dml_object_decode(const uint8_t *data, size_t len, dml_object_view *out,
                              dml_error *error);
dml_status dml_object_view_entry(const dml_object_view *view, size_t index,
                                  dml_tree_entry *out, dml_error *error);
dml_status dml_object_view_binding(const dml_object_view *view, size_t index,
                                    dml_dag_binding *out, dml_error *error);
dml_status dml_object_view_parent(const dml_object_view *view, size_t index,
                                   dml_object_id *out, dml_error *error);
/* Immutable datum/node/DAG/tree/commit only; excludes metadata and refs. */
dml_status dml_object_id_compute(const uint8_t *data, size_t len, dml_object_id *out,
                                  dml_error *error);

#endif

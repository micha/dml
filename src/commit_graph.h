#ifndef DML_COMMIT_GRAPH_H
#define DML_COMMIT_GRAPH_H

#include <lmdb.h>
#include "dml/object.h"
#include "dml/service.h"

#define DML_GRAPH_MAX_COUNT UINT64_C(16777216)

typedef struct {
  MDB_env *env;
  MDB_txn *txn;
  MDB_dbi dbi;
  char *directory, *path;
  bool owned;
  unsigned dirty;
  uint64_t pending;
} dml_commit_graph;
typedef struct { dml_object_id id; uint8_t exit; } dml_graph_task;

dml_service_code dml_graph_open(dml_commit_graph *graph, dml_service_error *error);
/* Always releases handles/state. Records secondary cleanup diagnostics without
 * replacing an existing operation error; returns the first native cleanup code. */
int dml_graph_close(dml_commit_graph *graph, dml_service_error *error);
dml_service_code dml_graph_flush(dml_commit_graph *graph, dml_service_error *error);
dml_service_code dml_graph_state(dml_commit_graph *graph, const dml_object_id *id,
    uint8_t *state, dml_service_error *error);
dml_service_code dml_graph_mark(dml_commit_graph *graph, const dml_object_id *id,
    uint8_t state, dml_service_error *error);
dml_service_code dml_graph_push(dml_commit_graph *graph, dml_graph_task task,
    dml_service_error *error);
dml_service_code dml_graph_pop(dml_commit_graph *graph, dml_graph_task *task,
    dml_service_error *error);

#endif

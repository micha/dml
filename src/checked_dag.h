#ifndef DML_CHECKED_DAG_H
#define DML_CHECKED_DAG_H

#include "dml/profile.h"
#include "commit_graph.h"
#include "object_internal.h"

/* Policy-free checked typed DAG access. Views borrow the caller's read snapshot;
 * nothing here recognizes porcelain or builtin roles. Callers copy results.
 * Typed rows, active/done marks, DFS frames and postorder use private bounded
 * disk scratch. Only a fixed-size cache is resident. */
typedef struct {
  dml_record_type type;
  dml_object_id id;
  dml_bytes packed;
  uint8_t state;
} dml_checked_row;
typedef struct {
  dml_txn *txn;
  dml_commit_graph scratch;
  dml_checked_row cache[8];
  unsigned next_cache;
  size_t count, order_count;
  size_t visit_limit; /* Zero selects the shared ceiling; policy may reduce it. */
  uint64_t edges, bytes;
  bool opened;
  dml_service_error failure;
} dml_checked_dag;

int dml_checked_dag_close(dml_checked_dag *graph, dml_service_error *error);
dml_service_code dml_checked_dag_require(dml_checked_dag *graph,
    dml_record_type type, const dml_object_id *id, dml_service_error *error);
/* Access after require. A scratch failure is sticky in graph->failure; callers
 * must check it before publishing results. Returned cache rows are short-lived. */
const dml_checked_row *dml_checked_dag_row(dml_checked_dag *graph,
    dml_record_type type, const dml_object_id *id);
const dml_checked_row *dml_checked_dag_order(dml_checked_dag *graph, size_t index);

#endif

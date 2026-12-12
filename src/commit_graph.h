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
/* Private newly-owned directory under parent (NULL: system temporary root).
 * Prefix is an internal short literal, not caller input. */
dml_service_code dml_graph_open_at(dml_commit_graph *graph, const char *parent,
    const char *prefix, dml_service_error *error);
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

/* Private typed-key index primitives shared by merge; scan copies one row and
 * can be resumed after writes/flushes using its previous key. */
dml_service_code dml_graph_get(dml_commit_graph *graph, const uint8_t *key,
    size_t keylen, void *out, size_t len, bool *found, dml_service_error *error);
dml_service_code dml_graph_put(dml_commit_graph *graph, const uint8_t *key,
    size_t keylen, const void *data, size_t len, dml_service_error *error);
dml_service_code dml_graph_scan(dml_commit_graph *graph, uint8_t prefix,
    uint8_t *key, size_t *keylen, size_t keycap, void *out, size_t len,
    bool *found, dml_service_error *error);

#endif

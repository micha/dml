#ifndef DML_CALLS_H
#define DML_CALLS_H

#include "dml/builtin.h"

#define DML_CALLS_MAX_CAPTURES 16u
#define DML_CALLS_CLOSURE_ROLE "implementation-call-closure-v1"
typedef struct { dml_builtin_limits builtin; size_t captures; } dml_calls_limits;
#define DML_CALLS_LIMITS_DEFAULT {DML_BUILTIN_LIMITS_DEFAULT, DML_CALLS_MAX_CAPTURES}
typedef struct dml_calls_recorder dml_calls_recorder;
typedef struct {
  uint64_t scope;
  dml_object_id dag, datum;
  uint32_t node_kind;
  dml_buffer packed;
} dml_calls_node;
typedef struct { dml_bytes key; const dml_calls_node *source; } dml_calls_argument;
typedef struct { dml_bytes name; dml_object_id dag; } dml_calls_capture;
typedef struct { dml_buffer name; dml_object_id dag; } dml_calls_owned_capture;
typedef struct {
  dml_object_id dag;
  dml_buffer intent, implementation;
  dml_calls_owned_capture *captures;
  size_t capture_count;
} dml_calls_closure;

/* Detached, externally synchronized state: no transaction, repository, borrowed
 * input or application callback is retained. Limits are required and may only
 * reduce the public ceilings. *out starts NULL. A recorder is single-use;
 * finish closes it and poison makes failure sticky. Neither ends a transaction.
 * Previously successful operations are not rolled back by a later failure. */
dml_service_code dml_calls_recorder_new(const dml_calls_limits *limits,
    dml_calls_recorder **out, dml_service_error *error);
void dml_calls_recorder_poison(dml_calls_recorder *recorder);
dml_service_code dml_calls_recorder_finish(dml_calls_recorder *recorder,
    dml_service_error *error);
void dml_calls_recorder_free(dml_calls_recorder *recorder);
void dml_calls_node_free(dml_calls_node *node);
/* Every operation uses only the supplied live snapshot. Authoring requires an
 * unpoisoned caller WRITE transaction; load/dag/supports also accept READ. Any failure
 * poisons the recorder and a supplied valid writer (except unsafe aliases,
 * which leave all operands unchanged). No commit, refs or nested writer.
 * Nodes own copied packed values and IDs and survive transaction close. Only
 * nodes associated with this active recorder can be appended. Copied IDs do
 * not pin storage: callers retain dependencies against GC between snapshots.
 * Output storage
 * starts zeroed; failure leaves it unchanged. Inputs, outputs, state, transaction,
 * repository and error storage must be separate; immutable inputs may overlap. */
dml_service_code dml_calls_load(dml_calls_recorder *recorder, dml_txn *txn,
    const dml_object_id *dag, dml_calls_node *out, dml_service_error *error);
dml_service_code dml_calls_literal(dml_calls_recorder *recorder, dml_txn *txn,
    dml_bytes packed, dml_calls_node *out, dml_service_error *error);
dml_service_code dml_calls_source(dml_calls_recorder *recorder, dml_txn *txn,
    const dml_object_id *source_dag, dml_bytes name, dml_calls_node *out,
    dml_service_error *error);
dml_service_code dml_calls_arguments(dml_calls_recorder *recorder, dml_txn *txn,
    const dml_calls_argument *entries, size_t count, dml_calls_node *out,
    dml_service_error *error);
dml_service_code dml_calls_call(dml_calls_recorder *recorder, dml_txn *txn,
    dml_bytes func, const dml_object_id *binding, const dml_calls_node *arguments,
    dml_calls_node *out, dml_service_error *error);
/* Validate and charge a prepared binding without appending a call position. */
dml_service_code dml_calls_supports(dml_calls_recorder *recorder, dml_txn *txn,
    dml_bytes func, const dml_object_id *binding, dml_service_error *error);
dml_service_code dml_calls_trace(dml_calls_recorder *recorder, dml_txn *txn,
    dml_object_id *out, dml_service_error *error);
dml_service_code dml_calls_returned(dml_calls_recorder *recorder, dml_txn *txn,
    const dml_calls_node *returned, const dml_calls_node *inputs,
    dml_calls_node *out, dml_service_error *error);
dml_service_code dml_calls_dag(dml_calls_recorder *recorder, dml_txn *txn,
    const dml_calls_node *node, dml_object_id *out, dml_service_error *error);

/* Structural binding/closure authoring uses caller WRITE transactions and
 * poisons them on failure. Inspection accepts READ or WRITE, never poisons, and
 * checks the complete typed closure before semantic shape. Capture names must
 * be distinct valid native names other than role/intent/implementation; inspect
 * requires exactly the supplied slots. Returned names/URIs/IDs are copied and
 * captures are sorted by name. No execution or dependency-specific semantics. */
dml_service_code dml_calls_binding_put(dml_txn *txn, dml_bytes source_uri,
    const dml_calls_limits *limits, dml_object_id *out, dml_service_error *error);
dml_service_code dml_calls_closure_put(dml_txn *txn, dml_bytes intent,
    dml_bytes implementation, const dml_calls_capture *captures, size_t count,
    const dml_calls_limits *limits, dml_object_id *out, dml_service_error *error);
dml_service_code dml_calls_closure_inspect(dml_txn *txn, const dml_object_id *dag,
    const dml_bytes *names, size_t count, const dml_calls_limits *limits,
    dml_calls_closure *out, dml_service_error *error);
void dml_calls_closure_free(dml_calls_closure *closure);

#endif

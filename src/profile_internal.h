#ifndef DML_PROFILE_INTERNAL_H
#define DML_PROFILE_INTERNAL_H

#include "dml/profile.h"
#include "checked_dag.h"
/* Reuse exact porcelain recognition for authoring in the caller's writer;
 * unlike public read queries this returns no borrowed/copied query result. */
dml_service_code dml_profile_validate_authored(dml_txn *txn,
    const dml_object_id *dag, dml_profile_role expected, dml_service_error *error);

/* Batch validation shares one final snapshot closure, after all staged puts. */
dml_service_code dml_profile_validate_roots(dml_txn *txn,
    const dml_object_id *nodes, const dml_profile_role *roles, size_t count,
    dml_service_error *error);
dml_service_code dml_profile_validate_checked_source(dml_checked_dag *graph,
    dml_record_type type, const dml_object_id *id, dml_service_error *error);
/* Writer-compatible checked root resolution for staged source adoption. */
dml_service_code dml_profile_validate_source(dml_txn *txn,
    dml_record_type type, const dml_object_id *id, dml_service_error *error);
/* Writer-compatible complete checked resolution; copies only a failed root's
 * terminal ERROR datum identity, never a page/query view. */
dml_service_code dml_profile_require_error(dml_txn *txn,
    const dml_object_id *node, dml_object_id *datum, dml_service_error *error);
#endif

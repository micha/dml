#ifndef DML_PROFILE_INTERNAL_H
#define DML_PROFILE_INTERNAL_H

#include "dml/profile.h"
/* Reuse exact porcelain recognition for authoring in the caller's writer;
 * unlike public read queries this returns no borrowed/copied query result. */
dml_service_code dml_profile_validate_authored(dml_txn *txn,
    const dml_object_id *dag, dml_profile_role expected, dml_service_error *error);

#endif

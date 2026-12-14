#ifndef DML_ADMIN_INTERNAL_H
#define DML_ADMIN_INTERNAL_H
#include "dml/operation.h"
/* Private closed packed data-directory scan: no envelope, inflation or LMDB.
 * Missing planned files are resumable; unknown or damaged bytes reject. */
dml_service_code dml_admin_packed_data_validate(const char *directory,
    dml_bytes intent, dml_service_error *error);
#endif

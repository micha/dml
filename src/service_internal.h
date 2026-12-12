#ifndef DML_SERVICE_INTERNAL_H
#define DML_SERVICE_INTERNAL_H

#include <stdbool.h>
#include "dml/service.h"

dml_service_code dml_service_fail(dml_service_error *error, dml_service_code code,
    dml_status cause, int native_code, const char *stage, const char *detail);
dml_service_code dml_service_from_core(dml_service_error *error,
    const dml_error *cause, const char *stage, bool reachable);

#endif

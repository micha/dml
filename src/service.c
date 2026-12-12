#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "service_internal.h"

const char *dml_service_code_name(dml_service_code code) {
  switch (code) {
    case DML_SERVICE_OK: return "ok";
    case DML_SERVICE_INVALID_ARGUMENT: return "invalid_argument";
    case DML_SERVICE_INVALID_BOUNDS: return "invalid_bounds";
    case DML_SERVICE_UNSUPPORTED_PROFILE: return "unsupported_profile";
    case DML_SERVICE_CONFLICT: return "conflict";
    case DML_SERVICE_NOT_FOUND: return "not_found";
    case DML_SERVICE_INTEGRITY_ERROR: return "integrity_error";
    case DML_SERVICE_RESOURCE_ERROR: return "resource_error";
    case DML_SERVICE_TRANSPORT_ERROR: return "transport_error";
    case DML_SERVICE_PROTOCOL_ERROR: return "protocol_error";
    case DML_SERVICE_PERMISSION_DENIED: return "permission_denied";
    case DML_SERVICE_CANCELLED: return "cancelled";
    case DML_SERVICE_CORE_ERROR: return "core_error";
  }
  return "unknown";
}

void dml_service_error_clear(dml_service_error *error) {
  if (error != NULL) memset(error, 0, sizeof(*error));
}

dml_service_code dml_service_fail(dml_service_error *error, dml_service_code code,
    dml_status cause, int native_code, const char *stage, const char *detail) {
  if (error != NULL) {
    *error = (dml_service_error){.code = code, .cause = cause, .native_code = native_code};
    if (stage != NULL) snprintf(error->stage, sizeof(error->stage), "%s", stage);
    if (detail != NULL) snprintf(error->detail, sizeof(error->detail), "%s", detail);
  }
  return code;
}

dml_service_code dml_service_from_core(dml_service_error *error,
    const dml_error *cause, const char *stage, bool reachable) {
  dml_service_code code = DML_SERVICE_CORE_ERROR;
  switch (cause->code) {
    case DML_OUT_OF_MEMORY:
    case DML_MAP_FULL: code = DML_SERVICE_RESOURCE_ERROR; break;
    case DML_NOT_FOUND:
      code = reachable ? DML_SERVICE_INTEGRITY_ERROR : DML_SERVICE_NOT_FOUND; break;
    case DML_INVALID_BOUNDS:
    case DML_INVALID_HEADER:
    case DML_INVALID_KIND:
    case DML_INVALID_PAYLOAD:
    case DML_INVALID_UTF8:
    case DML_INTEGRITY_ERROR: code = DML_SERVICE_INTEGRITY_ERROR; break;
    default: break;
  }
  return dml_service_fail(error, code, cause->code, cause->native_code, stage, cause->detail);
}

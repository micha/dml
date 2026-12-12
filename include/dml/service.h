#ifndef DML_SERVICE_H
#define DML_SERVICE_H

#include "dml/error.h"

/* Shared semantic-service errors; dml_status remains the low-level contract. */
typedef enum {
  DML_SERVICE_OK = 0,
  DML_SERVICE_INVALID_ARGUMENT,
  DML_SERVICE_INVALID_BOUNDS,
  DML_SERVICE_UNSUPPORTED_PROFILE,
  DML_SERVICE_CONFLICT,
  DML_SERVICE_NOT_FOUND,
  DML_SERVICE_INTEGRITY_ERROR,
  DML_SERVICE_RESOURCE_ERROR,
  DML_SERVICE_TRANSPORT_ERROR,
  DML_SERVICE_PROTOCOL_ERROR,
  DML_SERVICE_PERMISSION_DENIED,
  DML_SERVICE_CANCELLED,
  DML_SERVICE_CORE_ERROR
} dml_service_code;

typedef struct {
  dml_service_code code;
  dml_status cause; /* DML_OK when there is no low-level cause. */
  int native_code;
  char stage[32];
  char detail[128];
  int cleanup_native_code; /* Secondary failure; never replaces a primary error. */
  char cleanup_detail[128];
} dml_service_error;

const char *dml_service_code_name(dml_service_code code);
void dml_service_error_clear(dml_service_error *error);

#endif

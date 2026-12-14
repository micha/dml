#ifndef DML_SYNC_PACKED_INTERNAL_H
#define DML_SYNC_PACKED_INTERNAL_H
#include "dml/sync.h"
typedef struct dml_packed_sync dml_packed_sync;
dml_service_code dml_packed_sync_create(const dml_sync_options *options,
    dml_packed_sync **out,dml_service_error *error);
dml_service_code dml_packed_sync_next(dml_packed_sync *sync,
    dml_sync_action *out,dml_service_error *error);
dml_service_code dml_packed_sync_event(dml_packed_sync *sync,
    const dml_sync_event *event,dml_service_error *error);
void dml_packed_sync_destroy(dml_packed_sync *sync);
#endif

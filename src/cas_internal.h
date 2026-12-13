#ifndef DML_CAS_INTERNAL_H
#define DML_CAS_INTERNAL_H
#include "dml/cas.h"
bool dml_cas_snapshot_alias(const dml_cas_snapshot *snapshot,const void *storage,size_t size);
typedef dml_service_code (*dml_cas_checked_fn)(dml_repo *repository,
    const char *directory, void *context, dml_service_error *error);
/* Private continuation runs after every old closure was independently assembled
 * and imported. No transaction remains open, including across nested callbacks. */
dml_service_code dml_cas_validate_then(dml_cas_snapshot *snapshot,
    dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, void *context,
    const char *scratch_parent, size_t import_map_size,
    dml_cas_checked_fn checked, void *checked_context, dml_service_error *error);
char *dml_cas_private_join(const char *parent, const char *name);
char *dml_cas_private_object_path(const char *directory, const uint8_t digest[32]);
void dml_cas_private_remove(const char *path, bool directory,
    dml_service_code *code, dml_service_error *error);
#endif

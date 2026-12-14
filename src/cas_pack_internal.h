#ifndef DML_CAS_PACK_INTERNAL_H
#define DML_CAS_PACK_INTERNAL_H
#include "dml/cas.h"
/* Missing or invalid cache is a miss. Resource/I/O failures remain errors.
 * NULL override selects repository/.dml-pack-cache; NULL repository and override
 * selects no persistent cache. Never write on lookup. */
dml_service_code dml_cas_pack_cache_open(const char *repository,
    const char *override, const dml_cas_pack_info *expected,
    const char *scratch_parent, dml_cas_pack_index **out, bool *found,
    dml_service_error *error);
/* Verify exact tail before exclusive temporary write + fsync + atomic replace.
 * The caller's tail and existing cache are unchanged on prepublication failure. */
dml_service_code dml_cas_pack_cache_store(const char *repository,
    const char *override, const char *tail_path,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_service_error *error);
#endif

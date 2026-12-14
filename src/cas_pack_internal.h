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
/* Install already validated whole bytes across filesystems: bounded copy,
 * verify copied SHA, fsync, atomic no-replace. Existing destination is verified,
 * never overwritten. A post-install durability error may leave complete bytes. */
dml_service_code dml_cas_pack_install(const char *source, const char *destination,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_service_error *error);
/* Private verified-body readers. complete_descriptor binds the footer to the
 * metadata descriptor; callers validate the complete body before extraction. */
dml_service_code dml_cas_pack_complete_descriptor(const char *path,
    const dml_cas_pack_info *expected, dml_cas_pack_info *out,
    dml_service_error *error);
dml_service_code dml_cas_pack_compare(const char *path,
    const dml_cas_pack_info *expected, const dml_cas_pack_entry *entry,
    dml_bytes frame, dml_service_error *error);
dml_service_code dml_cas_pack_extract(const char *path,
    const dml_cas_pack_info *expected, const dml_cas_pack_entry *entry,
    dml_buffer *frame, dml_service_error *error);
#endif

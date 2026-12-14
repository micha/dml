#ifndef DML_CAS_INTERNAL_H
#define DML_CAS_INTERNAL_H
#include "dml/cas.h"
#include "commit_graph.h"
bool dml_cas_snapshot_alias(const dml_cas_snapshot *snapshot,const void *storage,size_t size);
char *dml_cas_private_join(const char *parent, const char *name);
char *dml_cas_private_object_path(const char *directory, const uint8_t digest[32]);
void dml_cas_private_clean(const char *path, dml_service_code *code,
    dml_service_error *error);
void dml_cas_private_remove(const char *path, bool directory,
    dml_service_code *code, dml_service_error *error);
/* Metadata-bound membership and graph work are disk-backed. No transaction
 * remains open when a callback is invoked. catalog never owns snapshot. */
typedef struct {
  dml_commit_graph graph;
  const dml_cas_snapshot *snapshot;
  const char *cache_repository, *cache_override, *parent;
  uint64_t entries;
} dml_cas_catalog;
typedef struct {
  dml_cas_pack_info pack;
  dml_cas_pack_entry entry;
} dml_cas_member;
dml_service_code dml_cas_catalog_open(dml_cas_catalog *catalog,
    const dml_cas_snapshot *snapshot, const char *repository,
    const char *pack_cache, const char *scratch_parent, dml_service_error *error);
dml_service_code dml_cas_catalog_index(dml_cas_catalog *catalog,
    const dml_cas_pack_info *pack, dml_cas_pack_index *index,
    dml_service_error *error);
dml_service_code dml_cas_catalog_load(dml_cas_catalog *catalog,
    dml_cas_fetch_fn fetch, void *context, dml_service_error *error);
dml_service_code dml_cas_catalog_member(dml_cas_catalog *catalog,
    dml_record_type type, const dml_object_id *id, dml_cas_member *member,
    bool *found, dml_service_error *error);
dml_service_code dml_cas_catalog_roots(dml_cas_catalog *catalog,
    dml_service_error *error);
dml_service_code dml_cas_catalog_add_pack(dml_cas_catalog *catalog,
    const dml_cas_pack_info *pack, const char *path,dml_service_error *error);
dml_service_code dml_cas_catalog_body(dml_cas_catalog *catalog,
    const dml_cas_pack_info *pack, dml_cas_fetch_fn fetch, void *context,
    dml_cas_pack_info *complete, char **path, dml_service_error *error);
/* Emit only records missing locally, validating each complete selected closure.
 * all_roots selects metadata heads/tags for independent deep validation. */
dml_service_code dml_cas_catalog_frames(dml_cas_catalog *catalog,
    dml_repo *local, const dml_object_id *roots, size_t count, bool all_roots,
    dml_cas_fetch_fn fetch, void *context, const char *path,
    dml_service_error *error);
dml_service_code dml_cas_catalog_source_frames(dml_cas_catalog *catalog,
    dml_repo *source, const dml_object_id *roots, size_t count,
    const char *path, dml_service_error *error);
dml_service_code dml_cas_catalog_validate_deep(dml_cas_catalog *catalog,
    dml_cas_fetch_fn fetch, void *context, size_t map_size,
    dml_service_error *error);
/* Canonical caller progress cache. Rows use prefix+SHA keys and copied
 * dml_cas_pack_info values, never record-count-sized heap arrays. Missing
 * declared artifacts are resumable; all present artifacts are fully verified. */
dml_service_code dml_cas_plan_load(const char *directory, dml_bytes intent,
    bool push, const char *scratch_parent, dml_commit_graph *rows, uint8_t prefix,
    bool *found, bool *complete, dml_service_error *error);
dml_service_code dml_cas_plan_save(const char *directory, dml_bytes intent,
    dml_bytes metadata, bool push, dml_commit_graph *rows, uint8_t prefix,
    dml_service_error *error);
dml_service_code dml_cas_publication_preflight(dml_cas_publication *publication,
    dml_service_error *error);
/* After preflight: a verified-plan fallback has no repository default cache. */
bool dml_cas_publication_has_source(const dml_cas_publication *publication);
/* Driver-only read continuation: discard owned unfinished local preparation,
 * retaining verified caller plan/original snapshot; never resets a mutation. */
dml_service_code dml_cas_publication_continue_prepare(dml_cas_publication *publication,
    dml_service_error *error);
dml_service_code dml_cas_publication_pack_resumed(dml_cas_publication *publication,
    const dml_cas_pack_info *pack,bool *out,dml_service_error *error);
dml_bytes dml_cas_publication_candidate_bytes(const dml_cas_publication *publication);
int dml_cas_catalog_close(dml_cas_catalog *catalog,dml_service_error *error);
#endif

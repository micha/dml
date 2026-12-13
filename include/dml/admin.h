#ifndef DML_ADMIN_H
#define DML_ADMIN_H

#include "dml/operation.h"

#define DML_ADMIN_MAX_ENTRIES 100000u
#define DML_ADMIN_MAX_METADATA_BYTES (64u * 1024u * 1024u)
#define DML_ADMIN_MAX_DEPTH 256u

typedef enum { DML_ADMIN_STAGING = 0, DML_ADMIN_CALLER_STATE } dml_admin_kind;
typedef struct dml_admin_handle dml_admin_handle;
typedef struct {
  uint64_t removed_states, removed_files, removed_directories, removed_bytes;
  bool reinspection_required;
} dml_admin_cleanup_result;

/* Offline native administration. Never opens an LMDB environment, reads the
 * repository data file, invokes callbacks, retries publication or cancels an
 * operation. STAGING selects repository/.dml-incremental-sync-v1; CALLER_STATE
 * selects one saved operation or a parent of operations. Paths are UTF-8.
 * Traversal rejects symlinks/reparse points in ancestors, never enters unknown
 * directories, and never reads unknown files. Recognized files must have one
 * link. Classification uses only current canonical operation/DMLM v1 grammar.
 *
 * Inspection owns opened directories, identities, classified deletion plan and
 * exact token. Limits are entries, aggregate metadata/path allocation, 256 path
 * components, and the current 1-TiB artifact byte ceiling. Report is canonical
 * JSON using the dml-external-staging-admin-v1/dml-caller-state-admin-v1 shapes.
 * Outputs initially NULL/empty and remain so on failure; storage is disjoint.
 * No synchronization/security boundary is provided: all users must be stopped
 * and path entries kept stable throughout inspection and cleanup. */
dml_service_code dml_admin_inspect(const char *path, dml_admin_kind kind,
    dml_admin_handle **out, dml_service_error *error);
dml_service_code dml_admin_report_copy(const dml_admin_handle *inspection,
    dml_buffer *out, dml_service_error *error);
/* Immutable canonical JSON {"files":[relative paths],"directories":[relative
 * paths]} in actual deletion order, available before and after cleanup. Plan
 * exposure is not authorization; cleanup still requires every native guard.
 * Cleanup result counts identify the exact confirmed leading prefix of each
 * array, including partial failures. All files precede all directories. */
dml_service_code dml_admin_plan_copy(const dml_admin_handle *inspection,
    dml_buffer *out, dml_service_error *error);
void dml_admin_destroy(dml_admin_handle *inspection);

/* Reinspect and compare the exact lowercase SHA256 expected token and original
 * inspection before mutation. Staging additionally requires quiescent=true;
 * unresolved caller states require include_unresolved=true. Unknown/corrupt
 * entries always prohibit deletion. Handle/path/file identities are rechecked
 * at each mutation. Cleanup never removes unrelated entries or resources.
 *
 * result starts zero. On failure it reports the confirmed deleted subset;
 * reinspection_required means mutation started and this handle is consumed.
 * Partial failure is never retried implicitly. The original report remains
 * available. Successful state cleanup removes a single state directory, or
 * leaves an empty parent. Staging keeps its root/pieces/manifests directories. */
dml_service_code dml_admin_cleanup(dml_admin_handle *inspection,
    const char *expected, bool quiescent, bool include_unresolved,
    dml_admin_cleanup_result *result, dml_service_error *error);

#endif

#ifndef DML_PROFILE_H
#define DML_PROFILE_H

#include "dml/repo.h"
#include "dml/service.h"

/* Per-query ceilings. Private test builds may reduce, never install, hooks. */
#define DML_PROFILE_MAX_VISITS 1048576u
#define DML_PROFILE_MAX_EDGES 4194304u
#define DML_PROFILE_MAX_DEPTH 4096u
#define DML_PROFILE_MAX_PROVENANCE 4096u
#define DML_PROFILE_MAX_BYTES (UINT64_C(256) * 1024u * 1024u)
#define DML_PROFILE_MAX_RECORD (16u * 1024u * 1024u)

typedef enum {
  DML_PROFILE_ORDINARY = 0, DML_PROFILE_INCOMPLETE,
  DML_PROFILE_VALID, DML_PROFILE_FAILED
} dml_profile_class;
typedef enum {
  DML_PROFILE_NONE = 0, DML_PROFILE_LIST, DML_PROFILE_SET, DML_PROFILE_MAP,
  DML_PROFILE_LIST_GET, DML_PROFILE_SET_GET, DML_PROFILE_MAP_GET,
  DML_PROFILE_MAP_KEY, DML_PROFILE_WIP, DML_PROFILE_MAP_INSERT,
  DML_PROFILE_MULTISET, DML_PROFILE_MULTISET_GET
} dml_profile_role;
typedef struct { char name[DML_NAME_MAX_SIZE + 1]; dml_object_id node; } dml_profile_binding;
typedef struct {
  dml_profile_class classification;
  dml_profile_role role;
  uint32_t node_kind; /* Literal versus failed NODE_ERROR, never datum kind. */
  dml_object_id node_id, datum_id, dag_id;
  dml_buffer datum; /* Copied packed terminal datum; empty for incomplete WIP. */
  dml_profile_binding *bindings; /* Exact recognized operation, including role/value. */
  size_t binding_count;
} dml_profile_result;
typedef struct { dml_object_id id; size_t index; } dml_profile_selection;
typedef struct { dml_object_id id; dml_buffer packed; } dml_profile_datum;
typedef struct { dml_profile_datum *items; size_t count; } dml_profile_datum_graph;
typedef struct { dml_object_id node_id; uint32_t node_kind; } dml_profile_source;
typedef struct { dml_profile_source *items; size_t count; } dml_profile_sources;

const char *dml_profile_role_name(dml_profile_role role);
/* All transaction queries require a caller-owned READ transaction. They never
 * pin, write or evaluate. The complete required typed dependency closure is
 * checked, including non-profile/unused bindings. Unknown or near-match roles
 * are ordinary; damaged records, missing dependencies and cycles are errors.
 * Root kind NODE_ERROR is failed; a literal ERROR datum is ordinary data.
 * Outputs must be completely zeroed. Inputs, outputs, transaction/repository
 * state and optional error storage must not overlap. Failures leave outputs
 * unchanged (in particular empty). Every returned byte/name/ID is owned and
 * survives transaction/repository close; free with the matching function.
 * Bounds count unique typed objects, dependency edges, active closure depth,
 * total checked packed bytes, total root steps (MAX_EDGES), and pending
 * provenance selectors (MAX_PROVENANCE). No recursion is used. Scratch uses
 * private bounded LMDB, 8 GiB on 64-bit POSIX, 256 MiB Windows/32-bit; no growth.
 */
dml_service_code dml_profile_recognize(dml_txn *txn, const dml_object_id *dag,
    dml_profile_result *out, dml_service_error *error);
dml_service_code dml_profile_resolve(dml_txn *txn, dml_record_type type,
    const dml_object_id *id, dml_profile_result *out, dml_service_error *error);
/* Finds the first exact operation along nested roots, retaining its own DAG
 * identity. A user boundary is not erased by the caller's wrapper. */
dml_service_code dml_profile_operation(dml_txn *txn, dml_record_type type,
    const dml_object_id *id, dml_profile_result *out, dml_service_error *error);
/* Pure selection over independently validated packed datums, without storage.
 * LIST uses an I64 (negative indices accepted), MULTISET a nonnegative I64
 * occurrence ordinal, SET exact member ID, MAP exact key ID. map_key is only legal for MAP. Returns the packed member position.
 * Wrong container/selector kind: UNSUPPORTED_PROFILE; absent key: NOT_FOUND;
 * out-of-range index: INVALID_BOUNDS. Malformed input: INTEGRITY_ERROR.
 * The two immutable input spans may overlap; output/error storage may not. */
dml_service_code dml_profile_select(dml_bytes container, dml_bytes selector,
    bool map_key, dml_profile_selection *out, dml_service_error *error);
/* Follows exact collection/projection/insertion provenance to the selected source node.
 * If no exact source is available, succeeds with an ordinary empty result.
 * Failed source nodes are reported as FAILED, unlike literal ERROR-as-data.
 * MULTISET occurrences traverse datum IDs, then full source node IDs on ties,
 * preserving repeated edges. Ordinals do not confer sequence semantics.
 * The selector is a packed datum; no publication or construction is performed. */
dml_service_code dml_profile_provenance(dml_txn *txn, dml_record_type type,
    const dml_object_id *id, dml_bytes selector, bool map_key,
    dml_profile_result *out, dml_service_error *error);
/* Resolves every member association in one checked snapshot. Output follows
 * canonical datum member order (MAP flattened key,item), preserving MULTISET
 * repetitions. Each item owns the full source NODE ID and terminal node kind;
 * zero ID/kind means no exact provenance. Requires a complete collection;
 * incomplete/scalar roots return UNSUPPORTED_PROFILE. Query-local native
 * indices are discarded on return, not validity caches across operations. */
dml_service_code dml_profile_members(dml_txn *txn, dml_record_type type,
    const dml_object_id *id, dml_profile_sources *out, dml_service_error *error);
void dml_profile_sources_free(dml_profile_sources *sources);
/* Copies the complete datum closure in dependency-first order. Generic ERROR
 * payload validity is native record validity, not the porcelain Error schema. */
dml_service_code dml_profile_datums(dml_txn *txn, const dml_object_id *id,
    dml_profile_datum_graph *out, dml_service_error *error);
void dml_profile_result_free(dml_profile_result *result);
void dml_profile_datum_graph_free(dml_profile_datum_graph *graph);

#endif

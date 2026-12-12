#ifndef DML_AUTHOR_H
#define DML_AUTHOR_H

#include "dml/profile.h"

#define DML_AUTHOR_MAX_VALUES 1048576u
#define DML_AUTHOR_MAX_MEMBERS 4194304u
#define DML_AUTHOR_MAX_DEPTH 4096u
#define DML_AUTHOR_MAX_BYTES (UINT64_C(256) * 1024u * 1024u)
#define DML_AUTHOR_MAX_RECORD (16u * 1024u * 1024u)
#define DML_AUTHOR_ABSENT SIZE_MAX

typedef enum {
  DML_AUTHOR_SCALAR = 0, DML_AUTHOR_ID, DML_AUTHOR_LIST, DML_AUTHOR_SET,
  DML_AUTHOR_MAP, DML_AUTHOR_ERROR, DML_AUTHOR_RAW_ERROR
} dml_author_kind;
typedef struct {
  dml_author_kind kind;
  union {
    dml_datum_input scalar; /* Only NULL through URI. */
    dml_object_id id; /* Already stored datum; checked by write. */
    struct { const size_t *items; size_t count; } children;
    struct {
      dml_bytes type, message, traceback;
      size_t cause, context; /* ERROR value indices, or DML_AUTHOR_ABSENT. */
    } error;
    size_t raw_error; /* Any datum value index; generic native ERROR-as-data. */
  } value;
} dml_author_value;
typedef struct dml_author_plan dml_author_plan;
/* Pure native construction. Child indices may point in either direction;
 * unreachable operands, cycles, duplicate SET members/MAP keys and malformed
 * scalars are rejected. MAP children alternate key,value. Canonical Error field
 * names/schema are native-owned. All inputs are borrowed only for this call.
 * *out must be NULL and stays NULL on failure. The returned plan owns canonical
 * copied packed bytes and IDs. It neither opens nor retains a repository txn. */
dml_service_code dml_author_plan_create(const dml_author_value *values,
    size_t count, size_t root, dml_author_plan **out, dml_service_error *error);
void dml_author_plan_free(dml_author_plan *plan);
/* Borrow until plan_free. Rows are unique, dependency-first constructed datums;
 * externally supplied IDs have no row. ID addresses survive transaction close. */
const dml_object_id *dml_author_plan_root(const dml_author_plan *plan);
const dml_profile_datum_graph *dml_author_plan_datums(const dml_author_plan *plan);
const dml_object_id *dml_author_plan_value_id(const dml_author_plan *plan, size_t index);
dml_bytes dml_author_plan_value_packed(const dml_author_plan *plan, size_t index);
/* Native-owned edge labels: collection index is semantic order; projection
 * index 0/1 is container/selector; WIP index is pin order. Returns false for
 * invalid roles/indices. Name output requires DML_NAME_MAX_SIZE+1 bytes. */
bool dml_author_profile_source_name(dml_profile_role role, size_t index,
    char out[DML_NAME_MAX_SIZE + 1]);
/* Caller owns the writer and durability. No callbacks/commit/nested writer.
 * Validates external typed closures before writes. Any failure poisons a valid
 * writer, including validation/allocation failure; output must be zeroed and
 * stays unchanged. */
dml_service_code dml_author_plan_write(dml_txn *txn, const dml_author_plan *plan,
    dml_object_id *out, dml_service_error *error);

typedef struct { dml_object_id node_id, dag_id; } dml_author_profile_result;
/* Exact porcelain profile construction. Collection sources are in semantic
 * order (MAP alternating key,item); projections take container,selector; WIP
 * takes caller-ordered pin IDs. Native owns field names, role/value nodes,
 * record assembly and exact consistency checks. value is the terminal datum
 * ID; node_kind is LITERAL or ERROR. Failure poisons the caller writer and
 * leaves a zeroed output empty; no publication/ref/lifecycle policy. */
dml_service_code dml_author_profile_build(dml_txn *txn, dml_profile_role role,
    uint32_t node_kind, const dml_object_id *value,
    const dml_object_id *sources, size_t source_count,
    dml_author_profile_result *out, dml_service_error *error);

typedef struct {
  bool canonical;
  dml_buffer type, message, traceback;
  bool has_cause, has_context;
  dml_object_id cause, context;
} dml_author_error_result;
/* Pure Error-schema inspection over copied datum rows (e.g. profile_datums).
 * Generic, valid noncanonical ERROR payloads succeed with canonical=false.
 * Canonical string fields are copied; optional ERROR identities are copied.
 * Missing/damaged required rows are errors, never noncanonical fallback.
 * Consumed row IDs are checked against their packed records. This is not a
 * general graph-integrity query: use profile_datums for a checked full closure.
 * Output must be zeroed. */
dml_service_code dml_author_error_inspect(const dml_profile_datum_graph *graph,
    const dml_object_id *id, dml_author_error_result *out, dml_service_error *error);
void dml_author_error_result_free(dml_author_error_result *result);

#endif

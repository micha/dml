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
  DML_AUTHOR_MAP, DML_AUTHOR_ERROR, DML_AUTHOR_RAW_ERROR, DML_AUTHOR_MULTISET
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
/* Native-owned edge labels: collection index is construction-edge order; projection
 * index 0/1 is container/selector; insertion is container/key/item; WIP index
 * is pin order. Returns false for invalid roles/indices. Name output requires
 * DML_NAME_MAX_SIZE+1 bytes. */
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
 * order (MAP alternating key,item); MULTISET sources are sorted by full node
 * ID with repetition, independently of result datum order. Projections take container,selector;
 * insertion takes container,key,item; WIP takes caller-ordered pin IDs.
 * Native owns field names, role/value nodes, record assembly and exact
 * consistency checks. value is the terminal datum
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

/* Frozen staged provenance, separate from M08 datum construction. Existing
 * NODE/DAG targets are checked in the caller repository; DATUM/PROFILE targets
 * are terminal datum IDs. PROFILE sources index this same array in semantic
 * order. All rows must be reachable from root; cycles are rejected. Inputs and
 * M08 datum plans are copied; they may be freed immediately after create. */
typedef enum {
  DML_AUTHOR_NODE_STORED = 0, DML_AUTHOR_NODE_DAG,
  DML_AUTHOR_NODE_DATUM, DML_AUTHOR_NODE_PROFILE
} dml_author_node_kind;
typedef struct {
  dml_author_node_kind kind;
  dml_object_id target;
  uint32_t node_kind;
  dml_profile_role role;
  const size_t *sources;
  size_t source_count;
} dml_author_node;
typedef struct dml_author_nodes_plan dml_author_nodes_plan;
typedef struct { dml_object_id root; dml_object_id *ids; size_t count; } dml_author_nodes_result;
dml_service_code dml_author_nodes_plan_create(const dml_author_node *nodes,
    size_t count, size_t root, const dml_author_plan *const *datums,
    size_t datum_count, dml_author_nodes_plan **out, dml_service_error *error);
/* Explicit forest: all rows must be reachable from at least one listed root.
 * The first root is result.root and the named/finalized WIP root. All result IDs
 * are retained by WIP append, including other roots. No aggregate is persisted.
 * Root indices are consumed during create; repeats are accepted. */
dml_service_code dml_author_nodes_plan_create_many(const dml_author_node *nodes,
    size_t count, const size_t *roots, size_t root_count,
    const dml_author_plan *const *datums, size_t datum_count,
    dml_author_nodes_plan **out, dml_service_error *error);
size_t dml_author_nodes_plan_count(const dml_author_nodes_plan *plan);
void dml_author_nodes_plan_free(dml_author_nodes_plan *plan);
/* Writes all copied datums and staged nodes; validates complete typed closures
 * and exact profiles. Every failure poisons a valid writer. Result IDs follow
 * original input order, own their storage and survive txn close. No refs move. */
dml_service_code dml_author_nodes_write(dml_txn *txn,
    const dml_author_nodes_plan *plan, dml_author_nodes_result *out,
    dml_service_error *error);
void dml_author_nodes_result_free(dml_author_nodes_result *result);

/* Immutable repository-instance-bound captured authoring state. Creation uses
 * a READ or unpoisoned WRITE snapshot; it validates original HEAD and absent
 * INDEX guards before base access and copies the base tree. No txn is retained.
 * Every successor preserves the original base/head expectation, merges binding
 * edits and unions ALL staged identities (including anonymous/overwritten).
 * Writer success is provisional: adopt a returned successor only after commit;
 * abort/commit failure leaves the original capture usable and unchanged.
 * Captures may outlive repository close, but cannot be used with a reopened or
 * different repository. Borrowed getters last until capture_free. */
typedef struct dml_author_capture dml_author_capture;
dml_service_code dml_author_capture_create(dml_txn *txn, dml_bytes head,
    const dml_object_id *base, dml_bytes dag, dml_bytes index,
    dml_author_capture **out, dml_service_error *error);
void dml_author_capture_free(dml_author_capture *capture);
const dml_object_id *dml_author_capture_base(const dml_author_capture *capture);
/* NULL until start has returned a successor. */
const dml_object_id *dml_author_capture_wip(const dml_author_capture *capture);
const dml_object_id *dml_author_capture_pins(const dml_author_capture *capture,
    size_t *count);
const dml_dag_binding *dml_author_capture_bindings(const dml_author_capture *capture,
    size_t *count);
/* Start/append validate original HEAD and captured INDEX guards before any
 * dependency access or write. WIP commits always parent the captured base, never
 * the preceding WIP or a newer HEAD. All failures poison a valid caller writer;
 * empty outputs stay empty. No callback, nested txn, commit or hidden retry.
 * Limits reuse AUTHOR values/members/depth/bytes/record ceilings, checked before
 * allocation; test-only builds can reduce them without changing installed ABI.
 * Inputs, outputs, transaction/repository state and error storage must not alias. */
dml_service_code dml_author_wip_start(dml_txn *txn,
    const dml_author_capture *capture, dml_author_capture **next,
    dml_service_error *error);
dml_service_code dml_author_wip_append(dml_txn *txn,
    const dml_author_capture *capture, const dml_author_nodes_plan *nodes,
    const dml_bytes *binding, dml_author_capture **next,
    dml_author_nodes_result *out, dml_service_error *error);

/* Explicit terminal operations, never inferred from host exceptions. Results
 * own copied ref names and IDs; free with result_free. commit/dag are zero for
 * abort; head_updated identifies publication, index_present retained failure.
 * All outputs start empty and remain unchanged on failure. The terminal capture
 * successor is provisional until caller commit, like start/append successors.
 * Finalize/promote guard original HEAD and INDEX before dependencies; abort and
 * retain_error guard INDEX only, even after HEAD movement/deletion. Retention
 * requires an explicit failed (NODE_ERROR) root and preserves ALL staged pins.
 * No retry, guard refresh, automatic error deletion, callbacks or owned writer.
 * Every failure poisons a valid writer; commit failure rolls back all changes.
 * Any terminal successor rejects further authoring/terminal operations. */
typedef struct {
  dml_object_id commit, dag, index;
  bool head_updated, index_present;
  dml_buffer head_name, index_name;
} dml_author_result;
void dml_author_result_free(dml_author_result *result);
bool dml_author_capture_terminal(const dml_author_capture *capture);
dml_service_code dml_author_finalize(dml_txn *txn,
    const dml_author_capture *capture, const dml_author_nodes_plan *nodes,
    dml_author_capture **next, dml_author_result *out,
    dml_author_nodes_result *written, dml_service_error *error);
/* Explicit publication of an already-stored Node through the same policy. */
dml_service_code dml_author_promote(dml_txn *txn,
    const dml_author_capture *capture, const dml_object_id *root,
    dml_author_capture **next, dml_author_result *out, dml_service_error *error);
dml_service_code dml_author_abort(dml_txn *txn,
    const dml_author_capture *capture, dml_author_capture **next,
    dml_author_result *out, dml_service_error *error);
dml_service_code dml_author_retain_error(dml_txn *txn,
    const dml_author_capture *capture, const dml_author_nodes_plan *nodes,
    dml_author_capture **next, dml_author_result *out,
    dml_author_nodes_result *written, dml_service_error *error);

#endif

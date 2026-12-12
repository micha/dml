#ifndef DML_BUILTIN_H
#define DML_BUILTIN_H

#include "dml/profile.h"

#define DML_BUILTIN_MAX_PROFILES 64u
#define DML_BUILTIN_MAX_MAP_ENTRIES 16u
#define DML_BUILTIN_MAX_ARGUMENTS 16u
#define DML_BUILTIN_MAX_POSITIONS 16u
#define DML_BUILTIN_MAX_VISITS DML_PROFILE_MAX_VISITS

typedef struct {
  size_t profiles, map_entries, arguments, positions, visits;
} dml_builtin_limits;
#define DML_BUILTIN_LIMITS_DEFAULT {64u, 16u, 16u, 16u, DML_BUILTIN_MAX_VISITS}

typedef enum {
  DML_BUILTIN_BINDING = 1, DML_BUILTIN_LITERAL, DML_BUILTIN_SOURCE,
  DML_BUILTIN_ARGUMENTS, DML_BUILTIN_OPERATION, DML_BUILTIN_TRACE,
  DML_BUILTIN_RETURN
} dml_builtin_role;
typedef struct { dml_buffer key; dml_object_id source; } dml_builtin_entry;
typedef struct {
  dml_builtin_role role;
  dml_object_id dag, datum, node;
  uint32_t node_kind;
  dml_buffer packed, source_uri, func_uri, name;
  dml_object_id source_dag, source_node, binding, arguments, returned, trace, inputs;
  dml_builtin_entry *entries;
  size_t entry_count;
  dml_object_id *positions;
  size_t position_count;
} dml_builtin_profile;
typedef struct {
  dml_object_id root;
  dml_builtin_profile *profiles;
  size_t profile_count;
  dml_object_id *reached; /* Includes prior IDs and named ordinary source DAGs. */
  size_t reached_count;
} dml_builtin_graph;
typedef struct {
  dml_object_id datum, node;
  uint32_t node_kind;
  dml_buffer packed;
} dml_builtin_value;

const char *dml_builtin_role_name(dml_builtin_role role);
/* Pure exact func/source dispatch. Unknown canonical URIs remain ordinary data,
 * but are never executable (including historical map/get/v2). */
dml_service_code dml_builtin_supports(dml_bytes func, dml_bytes source,
    dml_service_error *error);
/* Read-only strict builtin policy, separate from porcelain recognition. A READ
 * or unpoisoned WRITE snapshot is accepted. All typed dependencies, including
 * unused fields, are checked before semantic inspection. Operations are
 * recomputed without writing. limits is required; ceilings may only be reduced.
 * prior is an optional distinct-reached recorder set, borrowed for this call.
 * Returned bytes and IDs are owned copies, surviving txn/repository close.
 * Output storage must start zeroed. Inputs, output, transaction, repository and
 * error storage must be disjoint, except evaluate's two immutable ID operands
 * may overlap. Failure leaves output unchanged. */
dml_service_code dml_builtin_inspect(dml_txn *txn, const dml_object_id *dag,
    const dml_builtin_limits *limits, const dml_object_id *prior, size_t prior_count,
    dml_builtin_graph *out, dml_service_error *error);
/* Caller-owned unpoisoned WRITE transaction, no nested writer/commit/refs.
 * Evaluate accepts strict binding and argument profiles. Recompute accepts a
 * strict value-bearing profile. Both store the terminal datum and literal node.
 * Every failure poisons a valid writer; empty outputs remain empty. */
dml_service_code dml_builtin_evaluate(dml_txn *txn, dml_bytes func,
    const dml_object_id *binding, const dml_object_id *arguments,
    const dml_builtin_limits *limits, dml_builtin_value *out,
    dml_service_error *error);
dml_service_code dml_builtin_recompute(dml_txn *txn, const dml_object_id *dag,
    const dml_builtin_limits *limits, dml_builtin_value *out,
    dml_service_error *error);
void dml_builtin_graph_free(dml_builtin_graph *graph);
void dml_builtin_value_free(dml_builtin_value *value);

#endif

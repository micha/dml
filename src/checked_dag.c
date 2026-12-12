#include <string.h>

#include "checked_dag.h"
#include "repo_internal.h"
#include "service_internal.h"

#ifndef DML_PROFILE_VISIT_LIMIT
#define DML_PROFILE_VISIT_LIMIT DML_PROFILE_MAX_VISITS
#endif
#ifndef DML_PROFILE_EDGE_LIMIT
#define DML_PROFILE_EDGE_LIMIT DML_PROFILE_MAX_EDGES
#endif
#ifndef DML_PROFILE_DEPTH_LIMIT
#define DML_PROFILE_DEPTH_LIMIT DML_PROFILE_MAX_DEPTH
#endif
#ifndef DML_PROFILE_BYTE_LIMIT
#define DML_PROFILE_BYTE_LIMIT DML_PROFILE_MAX_BYTES
#endif
#ifndef DML_PROFILE_RECORD_LIMIT
#define DML_PROFILE_RECORD_LIMIT DML_PROFILE_MAX_RECORD
#endif

typedef struct { dml_checked_row row; dml_object_refs refs; } frame;
static dml_service_code bounds(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
      "profile.bounds", detail);
}
static void row_key(uint8_t key[18], dml_record_type type, const dml_object_id *id) {
  key[0] = 'd'; key[1] = (uint8_t)type; memcpy(key + 2, id->bytes, 16);
}
static void number_key(uint8_t key[9], uint8_t prefix, size_t index) {
  key[0] = prefix; dml_write_u64_le(key + 1, index);
}
static dml_service_code get(dml_checked_dag *g, dml_record_type type,
    const dml_object_id *id, dml_checked_row *out, bool *found, dml_service_error *e) {
  uint8_t key[18]; row_key(key, type, id);
  return dml_graph_get(&g->scratch, key, sizeof(key), out, sizeof(*out), found, e);
}
static dml_service_code put(dml_checked_dag *g, const dml_checked_row *r, dml_service_error *e) {
  uint8_t key[18]; row_key(key, r->type, &r->id);
  return dml_graph_put(&g->scratch, key, sizeof(key), r, sizeof(*r), e);
}
int dml_checked_dag_close(dml_checked_dag *g, dml_service_error *e) {
  if (g == NULL) return 0;
  int code = dml_graph_close(&g->scratch, e); *g = (dml_checked_dag){0}; return code;
}
const dml_checked_row *dml_checked_dag_row(dml_checked_dag *g,
    dml_record_type type, const dml_object_id *id) {
  dml_checked_row *r = &g->cache[g->next_cache++ % 8]; bool found = false;
  if (g->failure.code == DML_SERVICE_OK) {
    dml_service_code code = get(g, type, id, r, &found, &g->failure);
    if (code == DML_SERVICE_OK && !found) dml_service_fail(&g->failure,
        DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0, "profile.scratch", "checked typed row missing");
  }
  if (g->failure.code != DML_SERVICE_OK) {
    /* Safe sentinel for internal view access while the sticky error unwinds.
     * Never exposed: every public operation checks failure before copying. */
    static const uint8_t empty[40];
    *r = (dml_checked_row){.type = type, .packed = {empty, sizeof(empty)}};
  }
  return r;
}
const dml_checked_row *dml_checked_dag_order(dml_checked_dag *g, size_t index) {
  uint8_t key[9]; number_key(key, 'o', index); bool found = false;
  dml_checked_row r = {0};
  if (g->failure.code == DML_SERVICE_OK) {
    dml_service_code code = dml_graph_get(&g->scratch, key, sizeof(key), &r, sizeof(r), &found, &g->failure);
    if (code == DML_SERVICE_OK && !found) dml_service_fail(&g->failure,
        DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0, "profile.scratch", "checked order row missing");
  }
  return dml_checked_dag_row(g, r.type, &r.id);
}
static dml_service_code enter(dml_checked_dag *g, dml_record_type type,
    const dml_object_id *id, bool reachable, frame *out, dml_service_error *e) {
  size_t limit = g->visit_limit && g->visit_limit < DML_PROFILE_VISIT_LIMIT ? g->visit_limit : DML_PROFILE_VISIT_LIMIT;
  if (g->count >= limit) return bounds(e, "typed object visit ceiling exceeded");
  dml_bytes packed = {0}; dml_error cause = {0};
  dml_status status = dml_txn_borrow_object(g->txn, type, id, DML_PROFILE_RECORD_LIMIT, &packed, &cause);
  if (status != DML_OK) {
    if (status == DML_INVALID_BOUNDS && strcmp(cause.detail, "object exceeds transfer record size limit") == 0)
      return bounds(e, "packed record ceiling exceeded");
    return dml_service_from_core(e, &cause, "profile.read", reachable);
  }
  if (packed.len > DML_PROFILE_BYTE_LIMIT - g->bytes) return bounds(e, "checked byte ceiling exceeded");
  g->bytes += packed.len; g->count++;
  out->row = (dml_checked_row){type, *id, packed, 1};
  dml_object_refs_init(&out->refs, packed.data, type);
  return put(g, &out->row, e);
}
static dml_service_code push(dml_checked_dag *g, size_t depth, const frame *f, dml_service_error *e) {
  uint8_t key[9]; number_key(key, 'p', depth);
  return dml_graph_put(&g->scratch, key, sizeof(key), f, sizeof(*f), e);
}
static dml_service_code load(dml_checked_dag *g, size_t depth, frame *f, dml_service_error *e) {
  uint8_t key[9]; number_key(key, 'p', depth); bool found;
  dml_service_code code = dml_graph_get(&g->scratch, key, sizeof(key), f, sizeof(*f), &found, e);
  if (code == DML_SERVICE_OK && !found) return dml_service_fail(e,
      DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0, "profile.scratch", "missing DFS frame");
  return code;
}
dml_service_code dml_checked_dag_require(dml_checked_dag *g,
    dml_record_type type, const dml_object_id *id, dml_service_error *e) {
  if (!g->opened) {
    dml_service_code code = dml_graph_open(&g->scratch, e);
    if (code != DML_SERVICE_OK) return code;
    g->opened = true;
  }
  dml_checked_row previous; bool found;
  dml_service_code code = get(g, type, id, &previous, &found, e);
  if (code != DML_SERVICE_OK || found) return code;
  frame top = {0}; size_t depth = 1;
  code = enter(g, type, id, false, &top, e);
  if (code == DML_SERVICE_OK) code = push(g, depth, &top, e);
  while (code == DML_SERVICE_OK && depth != 0) {
    code = load(g, depth, &top, e);
    if (code != DML_SERVICE_OK) break;
    dml_object_id dependency; dml_record_type kind;
    if (!dml_object_refs_next(&top.refs, &kind, &dependency)) {
      if (top.row.type == DML_REC_NODE && dml_read_u32_le(top.row.packed.data + 20) == DML_NODE_ERROR) {
        memcpy(dependency.bytes, top.row.packed.data + 24, 16);
        code = get(g, DML_REC_DATUM, &dependency, &previous, &found, e);
        if (code == DML_SERVICE_OK && (!found || dml_read_u32_le(previous.packed.data + 20) != DML_DATUM_ERROR))
          code = dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, DML_INVALID_KIND, 0,
              "profile.graph", "ERROR node target is not an ERROR datum");
        if (code != DML_SERVICE_OK) break;
      }
      top.row.state = 2; code = put(g, &top.row, e);
      uint8_t key[9]; number_key(key, 'o', g->order_count++);
      if (code == DML_SERVICE_OK) code = dml_graph_put(&g->scratch, key, sizeof(key), &top.row, sizeof(top.row), e);
      depth--; continue;
    }
    if (g->edges >= DML_PROFILE_EDGE_LIMIT) { code = bounds(e, "dependency edge ceiling exceeded"); break; }
    g->edges++;
    code = push(g, depth, &top, e);
    if (code == DML_SERVICE_OK) code = get(g, kind, &dependency, &previous, &found, e);
    if (code != DML_SERVICE_OK) break;
    if (found) {
      if (previous.state == 1) code = dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR,
          DML_INTEGRITY_ERROR, 0, "profile.graph", "cycle in typed dependency closure");
      continue;
    }
    if (depth >= DML_PROFILE_DEPTH_LIMIT) { code = bounds(e, "dependency depth ceiling exceeded"); break; }
    code = enter(g, kind, &dependency, true, &top, e);
    if (code == DML_SERVICE_OK) code = push(g, ++depth, &top, e);
  }
  if (code == DML_SERVICE_OK) code = dml_graph_flush(&g->scratch, e);
  return code;
}

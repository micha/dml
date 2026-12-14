#include <stdlib.h>
#include <string.h>

#include "dml/merge.h"
#include "commit_graph.h"
#include "encoding.h"
#include "record_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

#ifndef DML_MERGE_NODE_LIMIT
#define DML_MERGE_NODE_LIMIT DML_MERGE_MAX_COUNT
#endif
#ifndef DML_MERGE_EDGE_LIMIT
#define DML_MERGE_EDGE_LIMIT DML_MERGE_MAX_COUNT
#endif
#ifndef DML_MERGE_DEPTH_LIMIT
#define DML_MERGE_DEPTH_LIMIT DML_MERGE_MAX_COUNT
#endif
#ifndef DML_MERGE_BYTE_LIMIT
#define DML_MERGE_BYTE_LIMIT (UINT64_C(1) << 40)
#endif
#ifndef DML_MERGE_RECORD_LIMIT
#define DML_MERGE_RECORD_LIMIT DML_MERGE_MAX_RECORD
#endif
#ifndef DML_MERGE_NAME_LIMIT
#define DML_MERGE_NAME_LIMIT DML_MERGE_MAX_COUNT
#endif
#define OURS 4u
#define THEIRS 8u
#define NONLOWEST 16u

struct dml_merge_plan {
  dml_ref_kind kind;
  uint8_t name[DML_NAME_MAX_SIZE];
  size_t name_len;
  dml_ref_expected expected;
  dml_object_id theirs;
  dml_merge_options options;
  dml_merge_result result;
  dml_buffer tree, commit;
};
typedef struct {
  uint32_t present_bases, equal_bases;
  uint8_t left_present, right_present;
  dml_object_id left, right, base;
} tree_state;

static bool overlap(const void *a, size_t n, const void *b, size_t m) {
  if (a == NULL || b == NULL || n == 0 || m == 0) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < n : x - y < m;
}
static bool equal(const dml_object_id *a, const dml_object_id *b) {
  return memcmp(a, b, sizeof(*a)) == 0;
}
static dml_service_code invalid(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, 0, "merge.arguments", detail);
}
static dml_service_code bounds(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0, "merge.bounds", detail);
}
static dml_service_code memory(dml_service_error *e) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY, 0, "merge.allocate", "allocating owned merge data");
}
static dml_service_code policy(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_OK, 0, "merge.policy", detail);
}
static dml_service_code core_error(dml_service_error *e, const dml_error *core, const char *stage) {
  if (core->code == DML_INVALID_STATE)
    return dml_service_fail(e, DML_SERVICE_CONFLICT, core->code, core->native_code, stage, core->detail);
  return dml_service_from_core(e, core, stage, true);
}
static dml_service_code guard(dml_txn *tx, const dml_merge_plan *p, dml_service_error *e) {
  dml_error core = {0};
  dml_status status = dml_txn_ref_check_expected(tx, p->kind, NULL,
      (dml_bytes){p->name, p->name_len}, &p->expected, &core);
  return status == DML_OK ? DML_SERVICE_OK : core_error(e, &core, "merge.guard");
}
static bool empty_result(const dml_merge_result *r) {
  static const dml_object_id zero;
  return r->outcome == 0 && equal(&r->old, &zero) && equal(&r->new, &zero) &&
      r->parents == NULL && r->bases == NULL && r->parent_count == 0 && r->base_count == 0;
}
void dml_merge_result_free(dml_merge_result *r) {
  if (r == NULL) return;
  free(r->parents); free(r->bases); *r = (dml_merge_result){0};
}
void dml_merge_plan_free(dml_merge_plan *p) {
  if (p == NULL) return;
  dml_merge_result_free(&p->result);
  dml_buffer_free(&p->tree); dml_buffer_free(&p->commit); free(p);
}
static dml_service_code copy_result(const dml_merge_result *src, dml_merge_result *out, dml_service_error *e) {
  dml_merge_result r = *src;
  r.parents = NULL; r.bases = NULL;
  if (src->parent_count != 0) {
    r.parents = malloc(src->parent_count * sizeof(*r.parents));
    if (r.parents == NULL) return memory(e);
    memcpy(r.parents, src->parents, src->parent_count * sizeof(*r.parents));
  }
  if (src->base_count != 0) {
    r.bases = malloc(src->base_count * sizeof(*r.bases));
    if (r.bases == NULL) { free(r.parents); return memory(e); }
    memcpy(r.bases, src->bases, src->base_count * sizeof(*r.bases));
  }
  *out = r; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static bool aliases_plan(const void *v, size_t n, const dml_merge_plan *p) {
  return p != NULL && (overlap(v, n, p, sizeof(*p)) ||
      overlap(v, n, p->result.parents, p->result.parent_count * sizeof(dml_object_id)) ||
      overlap(v, n, p->result.bases, p->result.base_count * sizeof(dml_object_id)) ||
      overlap(v, n, p->tree.data, p->tree.len) || overlap(v, n, p->commit.data, p->commit.len));
}
dml_service_code dml_merge_plan_get(const dml_merge_plan *p, dml_merge_result *out, dml_service_error *e) {
  if (overlap(e, sizeof(*e), out, out == NULL ? 0 : sizeof(*out)) || aliases_plan(e, sizeof(*e), p))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (p == NULL || out == NULL || aliases_plan(out, sizeof(*out), p) || !empty_result(out))
    return invalid(e, "merge result must be empty and separate from plan");
  return copy_result(&p->result, out, e);
}
static dml_service_code read_commit(dml_txn *tx, const dml_object_id *id, dml_bytes *bytes, dml_service_error *e) {
  dml_error core = {0};
  dml_status cause = dml_txn_borrow_object(tx, DML_REC_COMMIT, id, DML_MERGE_RECORD_LIMIT, bytes, &core);
  return cause == DML_OK ? DML_SERVICE_OK : core_error(e, &core, "merge.history");
}
static dml_service_code push_parents(dml_commit_graph *g, dml_bytes bytes, dml_service_error *e) {
  size_t count = dml_read_u32_le(bytes.data + 36);
  dml_service_code s = DML_SERVICE_OK;
  for (size_t i = count; i != 0 && s == DML_SERVICE_OK; i--) {
    dml_graph_task t = {0}; memcpy(t.id.bytes, bytes.data + 40 + (i - 1) * 16, 16);
    s = dml_graph_push(g, t, e);
  }
  return s;
}
/* Complete union validation, independent of the public single-root cursor. */
static dml_service_code validate_graph(dml_txn *tx, dml_commit_graph *g,
    const dml_object_id roots[2], dml_service_error *e) {
  uint64_t nodes = 0, edges = 0, bytes = 0, depth = 0;
  for (size_t root = 0; root < 2; root++) {
    dml_service_code s = dml_graph_push(g, (dml_graph_task){.id = roots[root]}, e);
    while (s == DML_SERVICE_OK && g->pending != 0) {
      dml_graph_task t; uint8_t color = 0;
      s = dml_graph_pop(g, &t, e);
      if (s != DML_SERVICE_OK) break;
      if (t.exit) { depth--; s = dml_graph_mark(g, &t.id, 2, e); continue; }
      s = dml_graph_state(g, &t.id, &color, e);
      if (s != DML_SERVICE_OK) break;
      if (color == 2) continue;
      if (color == 1) return dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR,
          DML_INTEGRITY_ERROR, 0, "merge.history", "cycle in merge commit graph");
      if (nodes >= DML_MERGE_NODE_LIMIT) return bounds(e, "merge node ceiling exceeded");
      if (depth >= DML_MERGE_DEPTH_LIMIT) return bounds(e, "merge active-depth ceiling exceeded");
      dml_bytes record = {0}; s = read_commit(tx, &t.id, &record, e);
      if (s != DML_SERVICE_OK) break;
      dml_object_id tree; memcpy(tree.bytes, record.data + 20, 16);
      dml_bytes tree_bytes = {0}; dml_error tree_error = {0};
      dml_status tree_cause = dml_txn_borrow_object(tx, DML_REC_TREE, &tree,
          DML_MERGE_RECORD_LIMIT, &tree_bytes, &tree_error);
      if (tree_cause != DML_OK) return core_error(e, &tree_error, "merge.history");
      uint64_t count = dml_read_u32_le(record.data + 36);
      if (count > DML_MERGE_EDGE_LIMIT - edges) return bounds(e, "merge parent-edge ceiling exceeded");
      if (record.len > DML_MERGE_BYTE_LIMIT - bytes) return bounds(e, "merge commit-byte ceiling exceeded");
      nodes++; depth++; edges += count; bytes += record.len;
      s = dml_graph_mark(g, &t.id, 1, e);
      if (s == DML_SERVICE_OK) s = dml_graph_push(g, (dml_graph_task){.id = t.id, .exit = 1}, e);
      if (s == DML_SERVICE_OK) s = push_parents(g, record, e);
    }
    if (s != DML_SERVICE_OK) return s;
  }
  return DML_SERVICE_OK;
}
static dml_service_code mark_ancestors(dml_txn *tx, dml_commit_graph *g,
    const dml_object_id *root, uint8_t mask, dml_service_error *e) {
  dml_service_code s = dml_graph_push(g, (dml_graph_task){.id = *root}, e);
  while (s == DML_SERVICE_OK && g->pending != 0) {
    dml_graph_task t; uint8_t state = 0;
    s = dml_graph_pop(g, &t, e);
    if (s == DML_SERVICE_OK) s = dml_graph_state(g, &t.id, &state, e);
    if (s != DML_SERVICE_OK) break;
    if ((state & mask) != 0) continue;
    s = dml_graph_mark(g, &t.id, (uint8_t)(state | mask), e);
    dml_bytes record = {0};
    if (s == DML_SERVICE_OK) s = read_commit(tx, &t.id, &record, e);
    if (s == DML_SERVICE_OK) s = push_parents(g, record, e);
  }
  return s;
}
static dml_service_code find_bases(dml_txn *tx, dml_commit_graph *g,
    dml_merge_plan *p, dml_service_error *e) {
  uint8_t key[19], state; size_t len = 0; bool found;
  dml_service_code s;
  /* Common ancestors are downward closed. Marking their direct parents removes
   * exactly non-lowest candidates, including criss-cross, in one linear pass. */
  while ((s = dml_graph_scan(g, 'o', key, &len, sizeof(key), &state, 1, &found, e)) == DML_SERVICE_OK && found) {
    if ((state & (OURS | THEIRS)) != (OURS | THEIRS)) continue;
    dml_object_id id; memcpy(id.bytes, key + 3, 16);
    dml_bytes record = {0}; s = read_commit(tx, &id, &record, e);
    if (s != DML_SERVICE_OK) break;
    size_t count = dml_read_u32_le(record.data + 36);
    for (size_t i = 0; i < count && s == DML_SERVICE_OK; i++) {
      memcpy(id.bytes, record.data + 40 + i * 16, 16);
      uint8_t parent; s = dml_graph_state(g, &id, &parent, e);
      if (s == DML_SERVICE_OK) s = dml_graph_mark(g, &id, (uint8_t)(parent | NONLOWEST), e);
    }
    if (s != DML_SERVICE_OK) break;
  }
  if (s != DML_SERVICE_OK) return s;
  dml_object_id bases[DML_MERGE_MAX_BASES]; size_t count = 0; len = 0;
  while ((s = dml_graph_scan(g, 'o', key, &len, sizeof(key), &state, 1, &found, e)) == DML_SERVICE_OK && found) {
    if ((state & (OURS | THEIRS | NONLOWEST)) != (OURS | THEIRS)) continue;
    if (count == DML_MERGE_MAX_BASES) return bounds(e, "merge LCA ceiling exceeded");
    memcpy(bases[count++].bytes, key + 3, 16);
  }
  if (s != DML_SERVICE_OK) return s;
  if (p->options.strict && count != 1) return policy(e, "merge requires exactly one lowest common ancestor");
  if (count != 0) {
    p->result.bases = malloc(count * sizeof(*bases));
    if (p->result.bases == NULL) return memory(e);
    memcpy(p->result.bases, bases, count * sizeof(*bases));
  }
  p->result.base_count = count;
  return DML_SERVICE_OK;
}
static dml_service_code index_tree(dml_txn *tx, dml_commit_graph *g,
    const dml_object_id *id, unsigned which, uint64_t *names, dml_service_error *e) {
  dml_bytes commit = {0};
  dml_service_code s = read_commit(tx, id, &commit, e);
  if (s != DML_SERVICE_OK) return s;
  dml_object_id tree; memcpy(tree.bytes, commit.data + 20, 16);
  dml_bytes borrowed = {0}; dml_error core = {0};
  dml_status cause = dml_txn_borrow_object(tx, DML_REC_TREE, &tree, DML_MERGE_RECORD_LIMIT, &borrowed, &core);
  if (cause != DML_OK) return core_error(e, &core, "merge.tree");
  /* Validate bounded direct DAG records, not their computational closure.
   * Scratch writes cannot invalidate pages borrowed from the caller snapshot. */
  dml_bytes packed = borrowed;
  size_t offset = 24, count = dml_read_u32_le(packed.data + 20);
  for (size_t i = 0; i < count && s == DML_SERVICE_OK; i++) {
    size_t n = dml_read_u32_le(packed.data + offset); offset += 4;
    uint8_t key[1 + DML_NAME_MAX_SIZE]; key[0] = 't'; memcpy(key + 1, packed.data + offset, n);
    dml_object_id dag; memcpy(dag.bytes, packed.data + offset + n, 16); offset += n + 16;
    dml_bytes ignored = {0};
    cause = dml_txn_borrow_object(tx, DML_REC_DAG, &dag, DML_MERGE_RECORD_LIMIT, &ignored, &core);
    if (cause != DML_OK) { s = core_error(e, &core, "merge.tree"); break; }
    tree_state row = {0}; bool found;
    s = dml_graph_get(g, key, n + 1, &row, sizeof(row), &found, e);
    if (s != DML_SERVICE_OK) break;
    if (!found) {
      if (*names >= DML_MERGE_NAME_LIMIT) { s = bounds(e, "merge indexed-name ceiling exceeded"); break; }
      (*names)++;
    }
    if (which == OURS) { row.left_present = 1; row.left = dag; }
    else if (which == THEIRS) { row.right_present = 1; row.right = dag; }
    else {
      row.present_bases++; row.base = dag;
      if (row.left_present && equal(&row.left, &dag)) row.equal_bases++;
    }
    s = dml_graph_put(g, key, n + 1, &row, sizeof(row), e);
  }
  return s;
}
static bool entry_equal(bool a, const dml_object_id *x, bool b, const dml_object_id *y) {
  return a == b && (!a || equal(x, y));
}
static dml_service_code select_entry(const dml_merge_plan *p, const tree_state *r,
    bool *present, dml_object_id *id, dml_service_error *e) {
  bool right = false;
  if (p->options.strict) {
    bool same = entry_equal(r->left_present, &r->left, r->right_present, &r->right);
    bool right_base = entry_equal(r->right_present, &r->right, r->present_bases != 0, &r->base);
    bool left_base = entry_equal(r->left_present, &r->left, r->present_bases != 0, &r->base);
    if (!same && !right_base && !left_base) return policy(e, "conflicting edits to DAG name");
    right = !same && !right_base;
  } else if (p->result.base_count == 0) right = !r->left_present;
  else right = r->left_present ? r->equal_bases == p->result.base_count : r->present_bases == 0;
  *present = right ? r->right_present : r->left_present;
  *id = right ? r->right : r->left;
  return DML_SERVICE_OK;
}
static dml_service_code merge_tree(dml_txn *tx, dml_commit_graph *g, dml_merge_plan *p, dml_service_error *e) {
  uint64_t names = 0;
  dml_service_code s = index_tree(tx, g, &p->expected.id, OURS, &names, e);
  if (s == DML_SERVICE_OK) s = index_tree(tx, g, &p->theirs, THEIRS, &names, e);
  for (size_t i = 0; s == DML_SERVICE_OK && i < p->result.base_count; i++)
    s = index_tree(tx, g, &p->result.bases[i], 0, &names, e);
  if (s != DML_SERVICE_OK) return s;
  size_t total = 24, count = 0;
  for (unsigned pass = 0; pass < 2; pass++) {
    uint8_t key[1 + DML_NAME_MAX_SIZE]; size_t len = 0, offset = 24; bool found;
    tree_state row;
    while ((s = dml_graph_scan(g, 't', key, &len, sizeof(key), &row, sizeof(row), &found, e)) == DML_SERVICE_OK && found) {
      bool present = false; dml_object_id id = {0};
      s = select_entry(p, &row, &present, &id, e);
      if (s != DML_SERVICE_OK) return s;
      if (!present) continue;
      size_t bytes = 20 + len - 1;
      if (pass == 0) {
        if (bytes > DML_MERGE_RECORD_LIMIT - total) return bounds(e, "merged tree record ceiling exceeded");
        total += bytes; count++;
      } else {
        dml_write_u32_le(p->tree.data + offset, (uint32_t)(len - 1));
        memcpy(p->tree.data + offset + 4, key + 1, len - 1);
        memcpy(p->tree.data + offset + 4 + len - 1, id.bytes, 16); offset += bytes;
      }
    }
    if (s != DML_SERVICE_OK) return s;
    if (pass == 0) {
      p->tree.data = malloc(total);
      if (p->tree.data == NULL) return memory(e);
      p->tree.len = total; dml_encode_header(p->tree.data, DML_REC_TREE, (uint32_t)total);
      dml_write_u32_le(p->tree.data + 20, (uint32_t)count);
    }
  }
  dml_error core = {0}; dml_object_id tree;
  dml_status cause = dml_object_id_compute(p->tree.data, p->tree.len, &tree, &core);
  dml_object_id parents[2] = {p->expected.id, p->theirs};
  dml_object_input input = {.type = DML_REC_COMMIT, .value.commit = {tree, {parents, 2}}};
  if (cause == DML_OK) cause = dml_object_encode(&input, &p->commit, &core);
  if (cause == DML_OK) cause = dml_object_id_compute(p->commit.data, p->commit.len, &p->result.new, &core);
  if (cause != DML_OK) return core_error(e, &core, "merge.encode");
  p->result.parents = malloc(sizeof(parents));
  if (p->result.parents == NULL) return memory(e);
  memcpy(p->result.parents, parents, sizeof(parents)); p->result.parent_count = 2;
  p->result.outcome = DML_MERGE_MERGED;
  return DML_SERVICE_OK;
}
static dml_service_code validate_tips(dml_txn *tx, const dml_merge_plan *p, dml_service_error *e) {
  dml_object_id roots[2] = {p->expected.id, p->theirs};
  for (size_t i = 0; i < 2; i++) {
    dml_bytes bytes = {0}; dml_service_code s = read_commit(tx, &roots[i], &bytes, e);
    if (s != DML_SERVICE_OK) return s;
    dml_object_id tree; memcpy(tree.bytes, bytes.data + 20, 16);
    dml_error core = {0};
    dml_status cause = dml_txn_borrow_object(tx, DML_REC_TREE, &tree, DML_MERGE_RECORD_LIMIT, &bytes, &core);
    if (cause == DML_OK) cause = dml_txn_validate_ref_target(tx, &roots[i], &core);
    if (cause != DML_OK) return core_error(e, &core, "merge.target");
  }
  return DML_SERVICE_OK;
}
static dml_service_code validate_planned_tree(dml_txn *tx, const dml_merge_plan *p, dml_service_error *e) {
  if (p->result.outcome != DML_MERGE_MERGED) return DML_SERVICE_OK;
  size_t offset = 24, count = dml_read_u32_le(p->tree.data + 20);
  for (size_t i = 0; i < count; i++) {
    size_t n = dml_read_u32_le(p->tree.data + offset); offset += 4;
    dml_object_id id; memcpy(id.bytes, p->tree.data + offset + n, 16); offset += n + 16;
    dml_bytes ignored = {0}; dml_error core = {0};
    dml_status cause = dml_txn_borrow_object(tx, DML_REC_DAG, &id, DML_MERGE_RECORD_LIMIT, &ignored, &core);
    if (cause != DML_OK) return core_error(e, &core, "merge.target");
  }
  return DML_SERVICE_OK;
}
static dml_service_code close_graph(dml_commit_graph *g, dml_service_code s, dml_service_error *e) {
  if (dml_graph_close(g, e) != 0 && s == DML_SERVICE_OK) {
    e->code = DML_SERVICE_RESOURCE_ERROR; e->cause = DML_STORAGE_ERROR;
    e->native_code = e->cleanup_native_code;
    memcpy(e->stage, "merge.cleanup", sizeof("merge.cleanup"));
    memcpy(e->detail, "private merge scratch cleanup failed", sizeof("private merge scratch cleanup failed"));
    return e->code;
  }
  return s;
}
static dml_service_code analyze(dml_txn *tx, dml_merge_plan *p, dml_service_error *e) {
  dml_service_code s = guard(tx, p, e);
  dml_commit_graph g = {0};
  if (s == DML_SERVICE_OK) s = dml_graph_open(&g, e);
  dml_object_id roots[2] = {p->expected.id, p->theirs};
  if (s == DML_SERVICE_OK) s = validate_graph(tx, &g, roots, e);
  if (s == DML_SERVICE_OK) s = validate_tips(tx, p, e);
  if (s == DML_SERVICE_OK) s = mark_ancestors(tx, &g, &roots[0], OURS, e);
  if (s == DML_SERVICE_OK) s = mark_ancestors(tx, &g, &roots[1], THEIRS, e);
  uint8_t ours = 0, theirs = 0;
  if (s == DML_SERVICE_OK) s = dml_graph_state(&g, &roots[0], &ours, e);
  if (s == DML_SERVICE_OK) s = dml_graph_state(&g, &roots[1], &theirs, e);
  if (s == DML_SERVICE_OK && ((theirs & OURS) != 0 || (ours & THEIRS) != 0)) {
    bool noop = (theirs & OURS) != 0;
    p->result.outcome = noop ? DML_MERGE_NOOP : DML_MERGE_FAST_FORWARD;
    p->result.new = roots[noop ? 0 : 1];
    dml_bytes bytes = {0}; s = read_commit(tx, &p->result.new, &bytes, e);
    if (s == DML_SERVICE_OK) {
      p->result.parent_count = dml_read_u32_le(bytes.data + 36);
      if (p->result.parent_count != 0) {
        p->result.parents = malloc(p->result.parent_count * sizeof(dml_object_id));
        if (p->result.parents == NULL) s = memory(e);
        else memcpy(p->result.parents, bytes.data + 40, p->result.parent_count * sizeof(dml_object_id));
      }
    }
  } else if (s == DML_SERVICE_OK) {
    if (p->options.ff_only) s = policy(e, "diverged history cannot fast-forward");
    if (s == DML_SERVICE_OK) s = find_bases(tx, &g, p, e);
    if (s == DML_SERVICE_OK) s = merge_tree(tx, &g, p, e);
  }
  return close_graph(&g, s, e);
}
/* Complete local alias checks precede clearing error or accessing output slots. */
dml_service_code dml_merge_plan_create(dml_txn *tx, dml_ref_kind kind,
    dml_bytes name, const dml_ref_expected *expected, const dml_object_id *theirs,
    const dml_merge_options *options, dml_merge_plan **out, dml_service_error *e) {
  const void *items[] = {tx, tx == NULL ? NULL : tx->repo, name.data, expected, theirs, options, out};
  size_t sizes[] = {tx == NULL ? 0 : sizeof(*tx), tx == NULL ? 0 : sizeof(*tx->repo), name.len,
      expected == NULL ? 0 : sizeof(*expected), theirs == NULL ? 0 : sizeof(*theirs),
      options == NULL ? 0 : sizeof(*options), out == NULL ? 0 : sizeof(*out)};
  for (size_t i = 0; i < 7; i++) if (overlap(e, sizeof(*e), items[i], sizes[i])) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i = 0; i < 7; i++) for (size_t j = i + 1; j < 7; j++)
    if (overlap(items[i], sizes[i], items[j], sizes[j])) return invalid(e, "merge inputs and output must be separate");
  if (tx == NULL || expected == NULL || theirs == NULL || options == NULL || out == NULL ||
      *out != NULL || (kind != DML_REF_HEAD && kind != DML_REF_INDEX) || !expected->present ||
      (tx->mode != DML_TXN_READ && tx->mode != DML_TXN_WRITE) || tx->poisoned)
    return invalid(e, "merge requires live transaction, typed present guard, options and empty plan");
  dml_error core = {0};
  if (dml_name_validate(name, &core) != DML_OK) return invalid(e, core.detail);
  dml_merge_plan *p = calloc(1, sizeof(*p));
  if (p == NULL) return memory(e);
  p->kind = kind; p->name_len = name.len; memcpy(p->name, name.data, name.len);
  p->expected = *expected; p->theirs = *theirs; p->options = *options; p->result.old = expected->id;
  dml_service_error local = {0}; dml_service_code s = analyze(tx, p, &local);
  if (s != DML_SERVICE_OK) dml_merge_plan_free(p);
  else *out = p;
  if (e != NULL) *e = local;
  return s;
}
dml_service_code dml_merge_apply(dml_txn *tx, const dml_merge_plan *p,
    dml_merge_result *out, dml_service_error *e) {
  bool writer = tx != NULL && tx->mode == DML_TXN_WRITE;
  if (overlap(e, sizeof(*e), tx, tx == NULL ? 0 : sizeof(*tx)) ||
      overlap(e, sizeof(*e), tx == NULL ? NULL : tx->repo, tx == NULL ? 0 : sizeof(*tx->repo)) ||
      overlap(e, sizeof(*e), out, out == NULL ? 0 : sizeof(*out)) || aliases_plan(e, sizeof(*e), p)) {
    if (writer) tx->poisoned = 1;
    return DML_SERVICE_INVALID_ARGUMENT;
  }
  dml_service_code s = DML_SERVICE_OK; dml_service_error local = {0};
  if (!writer || tx->poisoned || p == NULL || out == NULL ||
      overlap(out, sizeof(*out), tx, tx == NULL ? 0 : sizeof(*tx)) ||
      overlap(out, sizeof(*out), tx == NULL ? NULL : tx->repo, tx == NULL ? 0 : sizeof(*tx->repo)) ||
      aliases_plan(out, sizeof(*out), p) || !empty_result(out))
    s = invalid(&local, "merge apply requires writer, plan and empty separate result");
  if (s == DML_SERVICE_OK) s = guard(tx, p, &local);
  dml_commit_graph g = {0};
  if (s == DML_SERVICE_OK) s = dml_graph_open(&g, &local);
  dml_object_id roots[2] = {{{0}}, {{0}}};
  if (s == DML_SERVICE_OK) { roots[0] = p->expected.id; roots[1] = p->theirs; s = validate_graph(tx, &g, roots, &local); }
  if (s == DML_SERVICE_OK) s = validate_tips(tx, p, &local);
  if (s == DML_SERVICE_OK) s = validate_planned_tree(tx, p, &local);
  s = close_graph(&g, s, &local);
  /* Allocate the result before the first repository mutation. */
  dml_merge_result result = {0};
  if (s == DML_SERVICE_OK) s = copy_result(&p->result, &result, &local);
  dml_error core = {0}; dml_status cause = DML_OK; dml_object_id id;
  if (s == DML_SERVICE_OK && p->result.outcome == DML_MERGE_MERGED) {
    cause = dml_txn_put_object(tx, DML_REC_TREE, p->tree.data, p->tree.len, &id, &core);
    if (cause == DML_OK) cause = dml_txn_put_object(tx, DML_REC_COMMIT, p->commit.data, p->commit.len, &id, &core);
  }
  if (s == DML_SERVICE_OK && cause == DML_OK)
    cause = dml_txn_ref_update_expected(tx, p->kind, (dml_bytes){p->name, p->name_len},
        &p->result.new, &p->expected, &core);
  if (s == DML_SERVICE_OK && cause != DML_OK) s = core_error(&local, &core, "merge.apply");
  if (s != DML_SERVICE_OK) {
    if (writer) tx->poisoned = 1;
    dml_merge_result_free(&result);
  } else *out = result;
  if (e != NULL) *e = local;
  return s;
}

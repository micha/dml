#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "dml/profile.h"
#include "profile_internal.h"
#include "checked_dag.h"
#include "encoding.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"

#ifndef DML_PROFILE_PROVENANCE_LIMIT
#define DML_PROFILE_PROVENANCE_LIMIT DML_PROFILE_MAX_PROVENANCE
#endif
#ifndef DML_PROFILE_STEP_LIMIT
#define DML_PROFILE_STEP_LIMIT DML_PROFILE_MAX_EDGES
#endif

static const char *const roles[] = {
  NULL, "dml-porcelain-list-v1", "dml-porcelain-set-v1", "dml-porcelain-map-v1",
  "dml-porcelain-list-get-v1", "dml-porcelain-set-get-v1", "dml-porcelain-map-get-v1",
  "dml-porcelain-map-key-v1", "dml-porcelain-wip-v1", "dml-porcelain-map-insert-v1",
  "dml-porcelain-multiset-v1", "dml-porcelain-multiset-get-v1"
};
const char *dml_profile_role_name(dml_profile_role role) {
  return role > DML_PROFILE_NONE && role <= DML_PROFILE_MULTISET_GET ? roles[role] : NULL;
}
static bool overlaps(const void *a, size_t an, const void *b, size_t bn) {
  if (a == NULL || b == NULL || an == 0 || bn == 0) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static bool zero(const void *p, size_t n) {
  const unsigned char *bytes = p;
  for (size_t i = 0; i < n; i++) if (bytes[i] != 0) return false;
  return true;
}
static bool same(const dml_object_id *a, const dml_object_id *b) {
  return memcmp(a, b, sizeof(*a)) == 0;
}
static dml_service_code invalid(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, 0,
      "profile.arguments", detail);
}
static dml_service_code bounds(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
      "profile.bounds", detail);
}
static dml_service_code memory(dml_service_error *e) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY, 0,
      "profile.result", "allocating profile output or scratch");
}
static dml_service_code arguments(dml_txn *tx, dml_record_type type,
    const dml_object_id *id, dml_bytes selector, void *out, size_t size,
    dml_service_error *e) {
  const void *p[] = {tx, tx == NULL ? NULL : tx->repo, id, selector.data, out, e};
  size_t n[] = {tx == NULL ? 0 : sizeof(*tx), tx == NULL ? 0 : sizeof(*tx->repo),
      id == NULL ? 0 : sizeof(*id), selector.len, out == NULL ? 0 : size, e == NULL ? 0 : sizeof(*e)};
  /* Error aliases are rejected without writing to any aliased storage. */
  for (size_t i = 0; i < 5; i++) if (overlaps(p[i], n[i], e, n[5])) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i = 0; i < 5; i++) for (size_t j = i + 1; j < 5; j++)
    if (overlaps(p[i], n[i], p[j], n[j])) return invalid(e, "profile operands overlap");
  if (tx == NULL || id == NULL || out == NULL || (selector.len != 0 && selector.data == NULL) ||
      (type != DML_REC_NODE && type != DML_REC_DAG && type != DML_REC_DATUM) || !zero(out, size))
    return invalid(e, "profile requires read transaction, typed ID and empty separate output");
  if (!dml_txn_is_read(tx)) return invalid(e, "profile requires a read transaction");
  return DML_SERVICE_OK;
}
void dml_profile_result_free(dml_profile_result *r) {
  if (r == NULL) return;
  dml_buffer_free(&r->datum); free(r->bindings); *r = (dml_profile_result){0};
}
void dml_profile_datum_graph_free(dml_profile_datum_graph *g) {
  if (g == NULL) return;
  for (size_t i = 0; i < g->count; i++) dml_buffer_free(&g->items[i].packed);
  free(g->items); *g = (dml_profile_datum_graph){0};
}
static const dml_checked_row *row(dml_checked_dag *g, dml_record_type type, const dml_object_id *id) {
  return dml_checked_dag_row(g, type, id);
}
/* Views only from checked bytes: no second allocating text/URI validation. */
static dml_object_view object(const dml_checked_row *r) {
  dml_object_view v = {.record = r->packed.data, .record_len = r->packed.len, .type = r->type};
  if (r->type == DML_REC_NODE) {
    v.node_kind = dml_read_u32_le(r->packed.data + 20);
    memcpy(v.reference.bytes, r->packed.data + 24, 16);
  } else {
    memcpy(v.reference.bytes, r->packed.data + 20, 16);
    v.count = dml_read_u32_le(r->packed.data + 36);
  }
  return v;
}
static dml_datum_view datum(const dml_checked_row *r) {
  dml_datum_view v = {.record = r->packed.data, .record_len = r->packed.len,
      .payload = r->packed.data + 40, .payload_len = r->packed.len - 40,
      .kind = (dml_datum_kind)dml_read_u32_le(r->packed.data + 20)};
  if ((v.kind >= DML_DATUM_LIST && v.kind <= DML_DATUM_MAP) || v.kind == DML_DATUM_MULTISET) v.count = dml_read_u32_le(v.payload);
  if (v.kind == DML_DATUM_ERROR) v.count = 1;
  return v;
}
static dml_service_code finish(dml_checked_dag *g, dml_service_code code, dml_service_error *e) {
  if (g->failure.code != DML_SERVICE_OK) {
    /* Safe sentinel reads may produce a secondary semantic mismatch. The
     * original scratch access failure always wins over that derived result. */
    code = g->failure.code; if (e != NULL) *e = g->failure;
  }
  if (code == DML_SERVICE_OK) dml_service_error_clear(e);
  dml_service_error local = {0}; dml_service_error *target = e == NULL ? &local : e;
  int cleanup = dml_checked_dag_close(g, target);
  if (code == DML_SERVICE_OK && cleanup != 0) {
    target->code = DML_SERVICE_RESOURCE_ERROR; target->cause = DML_STORAGE_ERROR;
    target->native_code = target->cleanup_native_code;
    snprintf(target->stage, sizeof(target->stage), "profile.cleanup");
    snprintf(target->detail, sizeof(target->detail), "private profile scratch cleanup failed");
    code = target->code;
  }
  return code;
}
/* All indices are query-local, bounded by the checked graph's private scratch.
 * Packed addresses identify immutable views only within this call/snapshot. */
static bool scratch_get(dml_checked_dag *g, const void *key, size_t len,
    void *out, size_t size) {
  bool found = false;
  if (g->failure.code == DML_SERVICE_OK)
    (void)dml_graph_get(&g->scratch, key, len, out, size, &found, &g->failure);
  return found && g->failure.code == DML_SERVICE_OK;
}
static void scratch_put(dml_checked_dag *g, const void *key, size_t len,
    const void *value, size_t size) {
  if (g->failure.code == DML_SERVICE_OK)
    (void)dml_graph_put(&g->scratch, key, len, value, size, &g->failure);
}
static bool binding(dml_checked_dag *g, dml_object_view v, const char *name,
    dml_object_id *id) {
  uint8_t key[1 + sizeof(uintptr_t) + DML_NAME_MAX_SIZE];
  uintptr_t address = (uintptr_t)v.record;
  key[0] = 'b'; memcpy(key + 1, &address, sizeof(address));
  uint8_t indexed = 0;
  if (!scratch_get(g, key, 1 + sizeof(address), &indexed, sizeof(indexed))) {
    const uint8_t *cursor = dml_named_entries_begin(&v);
    for (size_t i = 0; i < v.count; i++) {
      dml_dag_binding b; dml_named_entry_next(&cursor, &b.name, &b.node);
      memcpy(key + 1 + sizeof(address), b.name.data, b.name.len);
      scratch_put(g, key, 1 + sizeof(address) + b.name.len, &b.node, sizeof(b.node));
    }
    indexed = 1; scratch_put(g, key, 1 + sizeof(address), &indexed, sizeof(indexed));
  }
  size_t len = strlen(name);
  memcpy(key + 1 + sizeof(address), name, len);
  return scratch_get(g, key, 1 + sizeof(address) + len, id, sizeof(*id));
}
static void association_key(uint8_t key[26], const dml_object_id *dag,
    size_t index, bool map_key) {
  key[0] = 'a'; memcpy(key + 1, dag->bytes, 16);
  dml_write_u64_le(key + 17, index); key[25] = map_key;
}
static void associate(dml_checked_dag *g, const dml_object_id *dag,
    size_t index, bool map_key, const dml_object_id *source) {
  uint8_t key[26]; association_key(key, dag, index, map_key);
  scratch_put(g, key, sizeof(key), source, sizeof(*source));
}
static bool association(dml_checked_dag *g, const dml_object_id *dag,
    size_t index, bool map_key, dml_object_id *source) {
  uint8_t key[26]; association_key(key, dag, index, map_key);
  return scratch_get(g, key, sizeof(key), source, sizeof(*source));
}
static dml_profile_role role_of(dml_checked_dag *g, dml_object_view v) {
  dml_object_id id;
  if (!binding(g, v, "role", &id)) return DML_PROFILE_NONE;
  dml_object_view n = object(row(g, DML_REC_NODE, &id));
  if (n.node_kind != DML_NODE_LITERAL) return DML_PROFILE_NONE;
  dml_datum_view d = datum(row(g, DML_REC_DATUM, &n.reference));
  if (d.kind != DML_DATUM_STRING) return DML_PROFILE_NONE;
  for (unsigned i = 1; i <= DML_PROFILE_MULTISET_GET; i++)
    if (d.payload_len == strlen(roles[i]) && memcmp(d.payload, roles[i], d.payload_len) == 0) return (dml_profile_role)i;
  return DML_PROFILE_NONE;
}
static bool wip_envelope(dml_checked_dag *g, const dml_object_id *id) {
  dml_object_view v = object(row(g, DML_REC_DAG, id)); dml_object_id value;
  if (v.count < 2 || !binding(g, v, "value", &value) || !same(&value, &v.reference) || role_of(g, v) != DML_PROFILE_WIP)
    return false;
  for (size_t i = 0; i < v.count - 2; i++) {
    char name[40]; snprintf(name, sizeof(name), "pin.%zu", i);
    if (!binding(g, v, name, &value)) return false;
  }
  dml_object_view n = object(row(g, DML_REC_NODE, &v.reference));
  return n.node_kind == DML_NODE_ERROR || (n.node_kind == DML_NODE_LITERAL &&
      datum(row(g, DML_REC_DATUM, &n.reference)).kind == DML_DATUM_NULL);
}
static bool wip(dml_checked_dag *g, const dml_object_id *id) {
  if (wip_envelope(g, id)) return true;
  dml_object_view d = object(row(g, DML_REC_DAG, id));
  dml_object_view n = object(row(g, DML_REC_NODE, &d.reference));
  return n.node_kind == DML_NODE_SUBDAG && wip_envelope(g, &n.reference);
}
typedef struct { dml_object_id node, datum; uint32_t kind; bool incomplete; } resolved;
static dml_service_code resolve(dml_checked_dag *g, dml_record_type type,
    dml_object_id id, resolved *out, size_t *steps, dml_service_error *e) {
  for (;;) {
    if ((*steps)++ >= DML_PROFILE_STEP_LIMIT) return bounds(e, "root/provenance step ceiling exceeded");
    if (type == DML_REC_DAG) {
      if (wip(g, &id)) { out->incomplete = true; return DML_SERVICE_OK; }
      id = object(row(g, type, &id)).reference; type = DML_REC_NODE;
    } else {
      dml_object_view n = object(row(g, DML_REC_NODE, &id));
      if (n.node_kind != DML_NODE_SUBDAG) {
        *out = (resolved){id, n.reference, n.node_kind, false}; return DML_SERVICE_OK;
      }
      id = n.reference; type = DML_REC_DAG;
    }
  }
}
/* Search canonical packed SET/MAP identities, independent of profile field order. */
static bool member_index(dml_datum_view d, const dml_object_id *key, size_t *index, dml_object_id *value) {
  size_t low = 0, high = d.count;
  while (low < high) {
    size_t mid = low + (high - low) / 2; dml_object_id id;
    if (d.kind == DML_DATUM_MAP) {
      dml_datum_map_entry pair; (void)dml_datum_view_map_entry(&d, mid, &pair, NULL);
      id = pair.key; *value = pair.value;
    } else { (void)dml_datum_view_id(&d, mid, &id, NULL); *value = id; }
    int cmp = memcmp(id.bytes, key->bytes, sizeof(id.bytes));
    if (cmp < 0) low = mid + 1;
    else if (cmp > 0) high = mid;
    else { *index = mid; return true; }
  }
  return false;
}
static dml_service_code select_view(dml_datum_view d, dml_datum_view key,
    const dml_object_id *key_id, bool map_key, dml_profile_selection *out, dml_service_error *e) {
  if ((d.kind != DML_DATUM_LIST && d.kind != DML_DATUM_SET && d.kind != DML_DATUM_MAP && d.kind != DML_DATUM_MULTISET) ||
      (map_key && d.kind != DML_DATUM_MAP) ||
      ((d.kind == DML_DATUM_LIST || d.kind == DML_DATUM_MULTISET) && key.kind != DML_DATUM_I64))
    return dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_OK, 0,
        "profile.select", "unsupported collection or selector kind");
  if (d.kind == DML_DATUM_LIST || d.kind == DML_DATUM_MULTISET) {
    uint64_t raw = dml_read_u64_le(key.payload);
    /* Avoid implementation-defined unsigned-to-signed conversion and INT64_MIN negation. */
    bool negative = (raw >> 63) != 0; uint64_t magnitude = negative ? (~raw + 1) : raw;
    if ((!negative && magnitude >= d.count) ||
        (negative && (d.kind == DML_DATUM_MULTISET || magnitude > d.count)))
      return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
          "profile.select", d.kind == DML_DATUM_MULTISET ? "multiset occurrence out of range" : "list index out of range");
    out->index = negative ? d.count - (size_t)magnitude : (size_t)magnitude;
    (void)dml_datum_view_id(&d, out->index, &out->id, NULL);
  } else {
    if (!member_index(d, key_id, &out->index, &out->id))
      return dml_service_fail(e, DML_SERVICE_NOT_FOUND, DML_NOT_FOUND, 0,
          "profile.select", "collection key was not found");
    if (map_key) out->id = *key_id;
  }
  return DML_SERVICE_OK;
}
dml_service_code dml_profile_select(dml_bytes container, dml_bytes selector,
    bool map_key, dml_profile_selection *out, dml_service_error *e) {
  const void *p[] = {container.data, selector.data, out, e};
  size_t n[] = {container.len, selector.len, out == NULL ? 0 : sizeof(*out), e == NULL ? 0 : sizeof(*e)};
  for (size_t i = 0; i < 3; i++) if (overlaps(p[i], n[i], e, n[3])) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i = 0; i < 2; i++)
    if (overlaps(p[i], n[i], out, n[2])) return invalid(e, "selection output overlaps input");
  if (out == NULL || !zero(out, sizeof(*out)) || container.data == NULL || selector.data == NULL)
    return invalid(e, "selection requires packed datums and empty separate output");
  if (container.len > DML_PROFILE_MAX_RECORD || selector.len > DML_PROFILE_MAX_RECORD)
    return bounds(e, "selection packed record ceiling exceeded");
  dml_datum_view d, key; dml_error cause = {0}; dml_object_id id;
  dml_status status = dml_datum_decode(container.data, container.len, &d, &cause);
  if (status == DML_OK) status = dml_datum_decode(selector.data, selector.len, &key, &cause);
  if (status == DML_OK) status = dml_datum_id(selector.data, selector.len, &id, &cause);
  if (status != DML_OK) return dml_service_from_core(e, &cause, "profile.select", false);
  dml_profile_selection result = {0};
  dml_service_code code = select_view(d, key, &id, map_key, &result, e);
  if (code == DML_SERVICE_OK) { *out = result; dml_service_error_clear(e); }
  return code;
}
typedef struct { dml_object_id datum, source; } occurrence;
static int compare_occurrences(const void *a, const void *b) {
  const occurrence *left = a, *right = b;
  int order = memcmp(&left->datum, &right->datum, sizeof(left->datum));
  return order ? order : memcmp(&left->source, &right->source, sizeof(left->source));
}
static dml_service_code recognize_uncached(dml_checked_dag *g, const dml_object_id *id,
    dml_profile_role *out, size_t *steps, dml_service_error *e) {
  dml_object_view v = object(row(g, DML_REC_DAG, id)); dml_object_id value;
  *out = DML_PROFILE_NONE;
  if (v.count < 2 || !binding(g, v, "value", &value) || !same(&value, &v.reference)) return DML_SERVICE_OK;
  dml_profile_role role = role_of(g, v);
  if (role == DML_PROFILE_NONE || role == DML_PROFILE_WIP) return DML_SERVICE_OK;
  dml_object_view n = object(row(g, DML_REC_NODE, &v.reference));
  if (n.node_kind != DML_NODE_LITERAL && n.node_kind != DML_NODE_ERROR) return DML_SERVICE_OK;
  dml_datum_view d = datum(row(g, DML_REC_DATUM, &n.reference));
  if (role == DML_PROFILE_MULTISET) {
    if (n.node_kind != DML_NODE_LITERAL || d.kind != DML_DATUM_MULTISET ||
        d.count > SIZE_MAX - 2 || v.count != d.count + 2) return DML_SERVICE_OK;
    occurrence *values = d.count ? malloc(d.count * sizeof(*values)) : NULL;
    if (d.count && !values) return memory(e);
    bool match = true; dml_service_code code = DML_SERVICE_OK;
    dml_object_id previous = {{0}};
    for (size_t i = 0; i < d.count; i++) {
      char name[40]; snprintf(name,sizeof(name),"member.%zu",i);
      if (!binding(g, v,name,&value) || (i && memcmp(&previous,&value,sizeof(value)) > 0)) { match = false; break; }
      previous = value; resolved member = {0};
      code = resolve(g,DML_REC_NODE,value,&member,steps,e);
      if (code != DML_SERVICE_OK) break;
      if (member.incomplete) { *out = DML_PROFILE_WIP; match = false; break; }
      values[i] = (occurrence){member.datum, value};
    }
    if (code == DML_SERVICE_OK && match && d.count) {
      qsort(values, d.count, sizeof(*values), compare_occurrences);
      for (size_t i = 0; i < d.count && match; i++) {
        match = memcmp(&values[i].datum, d.payload + 4 + i * 16, 16) == 0;
        if (match) associate(g, id, i, false, &values[i].source);
      }
    }
    free(values);
    if (code == DML_SERVICE_OK && match) *out = role;
    return code;
  }
  if (role <= DML_PROFILE_MAP) {
    dml_datum_kind kind = (dml_datum_kind)(DML_DATUM_LIST + role - DML_PROFILE_LIST);
    if (n.node_kind != DML_NODE_LITERAL || d.kind != kind ||
        d.count > (SIZE_MAX - 2) / (kind == DML_DATUM_MAP ? 2 : 1) ||
        v.count != 2 + d.count * (kind == DML_DATUM_MAP ? 2 : 1)) return DML_SERVICE_OK;
    bool *seen = d.count == 0 ? NULL : calloc(d.count, sizeof(*seen));
    if (d.count != 0 && seen == NULL) return memory(e);
    bool match = true; dml_service_code code = DML_SERVICE_OK;
    for (size_t i = 0; i < d.count && match; i++) {
      char name[40]; resolved member = {0};
      snprintf(name, sizeof(name), kind == DML_DATUM_MAP ? "key.%zu" : "member.%zu", i);
      if (!binding(g, v, name, &value)) { match = false; break; }
      code = resolve(g, DML_REC_NODE, value, &member, steps, e);
      if (code != DML_SERVICE_OK) break;
      if (member.incomplete) { *out = DML_PROFILE_WIP; match = false; break; }
      if (kind == DML_DATUM_LIST) {
        dml_object_id expected; (void)dml_datum_view_id(&d, i, &expected, NULL);
        match = same(&member.datum, &expected);
        if (match) associate(g, id, i, false, &value);
      } else {
        size_t pos = 0; dml_object_id expected;
        if (!member_index(d, &member.datum, &pos, &expected) || seen[pos]) { match = false; break; }
        seen[pos] = true;
        associate(g, id, pos, kind == DML_DATUM_MAP, &value);
        if (kind == DML_DATUM_MAP) {
          snprintf(name, sizeof(name), "item.%zu", i);
          if (!binding(g, v, name, &value)) { match = false; break; }
          code = resolve(g, DML_REC_NODE, value, &member, steps, e);
          if (code != DML_SERVICE_OK) break;
          if (member.incomplete) *out = DML_PROFILE_WIP;
          match = !member.incomplete && same(&member.datum, &expected);
          if (match) associate(g, id, pos, false, &value);
        }
      }
    }
    free(seen);
    if (code != DML_SERVICE_OK) return code;
    if (match) *out = role;
    return DML_SERVICE_OK;
  }
  if (role == DML_PROFILE_MAP_INSERT) {
    dml_object_id container, key, item;
    if (v.count != 5 || n.node_kind != DML_NODE_LITERAL || d.kind != DML_DATUM_MAP ||
        !binding(g, v, "container", &container) || !binding(g, v, "key", &key) ||
        !binding(g, v, "item", &item)) return DML_SERVICE_OK;
    resolved c = {0}, k = {0}, value_source = {0};
    dml_service_code code = resolve(g, DML_REC_NODE, container, &c, steps, e);
    if (code == DML_SERVICE_OK) code = resolve(g, DML_REC_NODE, key, &k, steps, e);
    if (code == DML_SERVICE_OK) code = resolve(g, DML_REC_NODE, item, &value_source, steps, e);
    if (c.incomplete || k.incomplete || value_source.incomplete) *out = DML_PROFILE_WIP;
    if (code != DML_SERVICE_OK || c.incomplete || k.incomplete || value_source.incomplete) return code;
    dml_datum_view original = datum(row(g, DML_REC_DATUM, &c.datum));
    if (c.kind != DML_NODE_LITERAL || original.kind != DML_DATUM_MAP ||
        (uint64_t)d.count != (uint64_t)original.count + 1) return DML_SERVICE_OK;
    size_t position = 0; dml_object_id mapped;
    if (member_index(original, &k.datum, &position, &mapped) ||
        !member_index(d, &k.datum, &position, &mapped) ||
        !same(&mapped, &value_source.datum)) return DML_SERVICE_OK;
    for (size_t i = 0; i < original.count; i++) {
      dml_datum_map_entry before, after;
      (void)dml_datum_view_map_entry(&original, i, &before, NULL);
      (void)dml_datum_view_map_entry(&d, i + (i >= position), &after, NULL);
      if (!same(&before.key, &after.key) || !same(&before.value, &after.value)) return DML_SERVICE_OK;
    }
    *out = role; return DML_SERVICE_OK;
  }
  dml_datum_kind kind = role == DML_PROFILE_LIST_GET ? DML_DATUM_LIST :
      role == DML_PROFILE_SET_GET ? DML_DATUM_SET :
      role == DML_PROFILE_MULTISET_GET ? DML_DATUM_MULTISET : DML_DATUM_MAP;
  const char *selector = kind == DML_DATUM_LIST ? "index" : kind == DML_DATUM_MULTISET ? "occurrence" : "key";
  dml_object_id container, key;
  if (v.count != 4 || !binding(g, v, "container", &container) || !binding(g, v, selector, &key)) return DML_SERVICE_OK;
  resolved c = {0}, k = {0};
  dml_service_code code = resolve(g, DML_REC_NODE, container, &c, steps, e);
  if (code == DML_SERVICE_OK) code = resolve(g, DML_REC_NODE, key, &k, steps, e);
  if (c.incomplete || k.incomplete) *out = DML_PROFILE_WIP;
  if (code != DML_SERVICE_OK || c.incomplete || k.incomplete) return code;
  dml_datum_view cv = datum(row(g, DML_REC_DATUM, &c.datum));
  if (cv.kind != kind) return DML_SERVICE_OK;
  dml_profile_selection selected = {0}; dml_service_error ignored = {0};
  code = select_view(cv, datum(row(g, DML_REC_DATUM, &k.datum)), &k.datum,
      role == DML_PROFILE_MAP_KEY, &selected, &ignored);
  if (code == DML_SERVICE_OK && same(&selected.id, &n.reference)) *out = role;
  return DML_SERVICE_OK;
}
static dml_service_code recognize(dml_checked_dag *g, const dml_object_id *id,
    dml_profile_role *out, size_t *steps, dml_service_error *e) {
  uint8_t key[17] = {'r'}; memcpy(key + 1, id->bytes, 16);
  if (scratch_get(g, key, sizeof(key), out, sizeof(*out))) return DML_SERVICE_OK;
  dml_service_code code = recognize_uncached(g, id, out, steps, e);
  if (code == DML_SERVICE_OK) scratch_put(g, key, sizeof(key), out, sizeof(*out));
  return code;
}
dml_service_code dml_profile_validate_authored(dml_txn *txn,
    const dml_object_id *id, dml_profile_role expected, dml_service_error *e) {
  dml_checked_dag g = {.txn = txn}; size_t steps = 0;
  dml_service_code code = dml_checked_dag_require(&g, DML_REC_DAG, id, e);
  dml_profile_role actual = DML_PROFILE_NONE;
  if (code == DML_SERVICE_OK) {
    if (expected == DML_PROFILE_WIP) {
      if (wip_envelope(&g, id)) actual = DML_PROFILE_WIP;
    } else code = recognize(&g, id, &actual, &steps, e);
  }
  if (code == DML_SERVICE_OK && actual != expected)
    code = dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_INVALID_PAYLOAD, 0,
        "author.profile", "profile value and source identities are inconsistent");
  return finish(&g, code, e);
}
dml_service_code dml_profile_validate_checked_source(dml_checked_dag *g,
    dml_record_type type, const dml_object_id *id, dml_service_error *e) {
  size_t steps = 0; resolved r = {0};
  dml_service_code code = dml_checked_dag_require(g, type, id, e);
  if (code == DML_SERVICE_OK) code = resolve(g, type, *id, &r, &steps, e);
  if (code == DML_SERVICE_OK && r.incomplete)
    code = dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_INVALID_STATE, 0,
        "author.source", "DAG is still in progress");
  return code;
}
dml_service_code dml_profile_validate_source(dml_txn *txn,
    dml_record_type type, const dml_object_id *id, dml_service_error *e) {
  dml_checked_dag g = {.txn = txn};
  dml_service_code code = dml_profile_validate_checked_source(&g, type, id, e);
  return finish(&g, code, e);
}
dml_service_code dml_profile_validate_roots(dml_txn *txn,
    const dml_object_id *nodes, const dml_profile_role *roles, size_t count,
    dml_service_error *e) {
  dml_checked_dag g = {.txn = txn}; dml_service_code code = DML_SERVICE_OK;
  size_t steps = 0;
  for (size_t i = 0; code == DML_SERVICE_OK && i < count; i++) {
    code = dml_profile_validate_checked_source(&g, DML_REC_NODE, &nodes[i], e);
    if (code == DML_SERVICE_OK && roles[i] != DML_PROFILE_NONE) {
      dml_object_view n = object(row(&g, DML_REC_NODE, &nodes[i]));
      dml_profile_role actual = DML_PROFILE_NONE;
      if (n.node_kind == DML_NODE_SUBDAG)
        code = recognize(&g, &n.reference, &actual, &steps, e);
      if (code == DML_SERVICE_OK && actual != roles[i])
        code = dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_INVALID_PAYLOAD, 0,
            "author.profile", "profile value and source identities are inconsistent");
    }
  }
  return finish(&g, code, e);
}
dml_service_code dml_profile_require_error(dml_txn *txn,
    const dml_object_id *id,dml_object_id *datum,dml_service_error *e) {
  dml_checked_dag g={.txn=txn}; size_t steps=0; resolved r={0};
  dml_service_code code=dml_checked_dag_require(&g,DML_REC_NODE,id,e);
  if (code==DML_SERVICE_OK) code=resolve(&g,DML_REC_NODE,*id,&r,&steps,e);
  if (code==DML_SERVICE_OK && (r.incomplete || r.kind!=DML_NODE_ERROR))
    code=dml_service_fail(e,DML_SERVICE_INVALID_ARGUMENT,DML_INVALID_ARGUMENT,0,
        "author.retained_error","explicit retention requires a failed NODE_ERROR root");
  code=finish(&g,code,e);
  if (code==DML_SERVICE_OK) *datum=r.datum;
  return code;
}
static dml_service_code operation(dml_checked_dag *g, dml_record_type type,
    dml_object_id id, dml_object_id *dag, dml_profile_role *role,
    size_t *steps, dml_service_error *e) {
  for (;;) {
    if ((*steps)++ >= DML_PROFILE_STEP_LIMIT) return bounds(e, "root/provenance step ceiling exceeded");
    if (type == DML_REC_NODE) {
      dml_object_view n = object(row(g, type, &id));
      if (n.node_kind != DML_NODE_SUBDAG) return DML_SERVICE_OK;
      id = n.reference; type = DML_REC_DAG;
    } else {
      if (wip(g, &id)) { *role = DML_PROFILE_WIP; *dag = id; return DML_SERVICE_OK; }
      dml_service_code code = recognize(g, &id, role, steps, e);
      if (code != DML_SERVICE_OK) return code;
      if (*role != DML_PROFILE_NONE) { *dag = id; return DML_SERVICE_OK; }
      id = object(row(g, type, &id)).reference; type = DML_REC_NODE;
    }
  }
}
static dml_service_code copy_result(dml_checked_dag *g, resolved r,
    dml_profile_role role, dml_object_id dag, dml_profile_result *out, dml_service_error *e) {
  if (g->failure.code != DML_SERVICE_OK) { if (e != NULL) *e = g->failure; return g->failure.code; }
  dml_profile_result result = {.role = role, .node_kind = r.kind,
      .node_id = r.node, .datum_id = r.datum, .dag_id = dag};
  result.classification = r.incomplete ? DML_PROFILE_INCOMPLETE :
      r.kind == DML_NODE_ERROR ? DML_PROFILE_FAILED : role != DML_PROFILE_NONE ? DML_PROFILE_VALID : DML_PROFILE_ORDINARY;
  if (!r.incomplete) {
    dml_bytes packed = row(g, DML_REC_DATUM, &r.datum)->packed;
    if (g->failure.code != DML_SERVICE_OK) { if (e != NULL) *e = g->failure; return g->failure.code; }
    result.datum.data = malloc(packed.len);
    if (result.datum.data == NULL) return memory(e);
    memcpy(result.datum.data, packed.data, packed.len); result.datum.len = packed.len;
  }
  if (role != DML_PROFILE_NONE) {
    dml_object_view v = object(row(g, DML_REC_DAG, &dag));
    if (g->failure.code != DML_SERVICE_OK) { if (e != NULL) *e = g->failure; dml_profile_result_free(&result); return g->failure.code; }
    result.bindings = calloc(v.count, sizeof(*result.bindings));
    if (result.bindings == NULL) { dml_profile_result_free(&result); return memory(e); }
    result.binding_count = v.count;
    const uint8_t *cursor = dml_named_entries_begin(&v);
    for (size_t i = 0; i < v.count; i++) {
      dml_dag_binding b; dml_named_entry_next(&cursor, &b.name, &b.node);
      memcpy(result.bindings[i].name, b.name.data, b.name.len); result.bindings[i].node = b.node;
    }
  }
  *out = result; return DML_SERVICE_OK;
}
static dml_service_code query(dml_txn *tx, dml_record_type type, const dml_object_id *id,
    unsigned mode, dml_profile_result *out, dml_service_error *e) {
  dml_service_code code = arguments(tx, type, id, (dml_bytes){0}, out, sizeof(*out), e);
  if (code != DML_SERVICE_OK) return code;
  if (type != DML_REC_NODE && type != DML_REC_DAG) return invalid(e, "profile root must be NODE or DAG");
  dml_checked_dag g = {.txn = tx}; size_t steps = 0;
  code = dml_checked_dag_require(&g, type, id, e);
  resolved r = {0}; dml_profile_role role = DML_PROFILE_NONE; dml_object_id dag = {{0}};
  if (code == DML_SERVICE_OK) code = resolve(&g, type, *id, &r, &steps, e);
  if (code == DML_SERVICE_OK && !r.incomplete && mode == 1) {
    code = recognize(&g, id, &role, &steps, e); if (role != DML_PROFILE_NONE) dag = *id;
  }
  if (code == DML_SERVICE_OK && !r.incomplete && mode == 2)
    code = operation(&g, type, *id, &dag, &role, &steps, e);
  if (role == DML_PROFILE_WIP) { r.incomplete = true; role = DML_PROFILE_NONE; }
  dml_profile_result result = {0};
  if (code == DML_SERVICE_OK) code = copy_result(&g, r, role, dag, &result, e);
  code = finish(&g, code, e);
  if (code == DML_SERVICE_OK) *out = result; else dml_profile_result_free(&result);
  return code;
}
dml_service_code dml_profile_recognize(dml_txn *tx, const dml_object_id *id,
    dml_profile_result *out, dml_service_error *e) { return query(tx, DML_REC_DAG, id, 1, out, e); }
dml_service_code dml_profile_resolve(dml_txn *tx, dml_record_type type, const dml_object_id *id,
    dml_profile_result *out, dml_service_error *e) { return query(tx, type, id, 0, out, e); }
dml_service_code dml_profile_operation(dml_txn *tx, dml_record_type type, const dml_object_id *id,
    dml_profile_result *out, dml_service_error *e) { return query(tx, type, id, 2, out, e); }

dml_service_code dml_profile_datums(dml_txn *tx, const dml_object_id *id,
    dml_profile_datum_graph *out, dml_service_error *e) {
  dml_service_code code = arguments(tx, DML_REC_DATUM, id, (dml_bytes){0}, out, sizeof(*out), e);
  if (code != DML_SERVICE_OK) return code;
  dml_checked_dag g = {.txn = tx};
  code = dml_checked_dag_require(&g, DML_REC_DATUM, id, e);
  dml_profile_datum_graph result = {0};
  if (code == DML_SERVICE_OK) {
    result.items = calloc(g.count, sizeof(*result.items));
    if (result.items == NULL) code = memory(e);
  }
  for (size_t i = 0; code == DML_SERVICE_OK && i < g.order_count; i++) {
    const dml_checked_row *r = dml_checked_dag_order(&g, i);
    if (g.failure.code != DML_SERVICE_OK) { code = g.failure.code; if (e != NULL) *e = g.failure; break; }
    dml_profile_datum *item = &result.items[result.count++]; item->id = r->id;
    item->packed.data = malloc(r->packed.len);
    if (item->packed.data == NULL) { code = memory(e); break; }
    item->packed.len = r->packed.len; memcpy(item->packed.data, r->packed.data, r->packed.len);
  }
  code = finish(&g, code, e);
  if (code == DML_SERVICE_OK) *out = result;
  else dml_profile_datum_graph_free(&result);
  return code;
}

/* Each pending selector is copied by identity and borrows only checked bytes.
 * The initial selector bytes belong to the caller for this call. */
typedef struct { dml_datum_view view; dml_object_id id; bool map_key; } selector_frame;
static dml_service_code provenance(dml_checked_dag *g, dml_record_type type,
    const dml_object_id *id, selector_frame first, selector_frame *selectors,
    size_t *steps, resolved *selected, dml_object_id *source, bool *found_out,
    dml_service_error *e) {
  size_t count = 1; selectors[0] = first;
  dml_service_code code = DML_SERVICE_OK;
  dml_object_id current = *id; bool found = false; resolved selected_source = {0};
  while (code == DML_SERVICE_OK && count != 0) {
    dml_object_id dag = {{0}}; dml_profile_role role = DML_PROFILE_NONE;
    code = operation(g, type, current, &dag, &role, steps, e);
    if (code != DML_SERVICE_OK || role == DML_PROFILE_NONE) break;
    if (role == DML_PROFILE_WIP) { selected_source.incomplete = true; found = true; break; }
    dml_object_view v = object(row(g, DML_REC_DAG, &dag));
    if (role == DML_PROFILE_MAP_INSERT) {
      resolved container = {0}, inserted_key = {0}; dml_object_id key_node;
      code = resolve(g, DML_REC_DAG, dag, &container, steps, e);
      if (code != DML_SERVICE_OK || container.incomplete) break;
      selector_frame key = selectors[count - 1]; dml_profile_selection selection = {0};
      code = select_view(datum(row(g, DML_REC_DATUM, &container.datum)),
          key.view, &key.id, key.map_key, &selection, e);
      if (code != DML_SERVICE_OK) break;
      (void)binding(g, v, "key", &key_node);
      code = resolve(g, DML_REC_NODE, key_node, &inserted_key, steps, e);
      if (code != DML_SERVICE_OK || inserted_key.incomplete) break;
      if (same(&inserted_key.datum, &key.id)) {
        count--;
        (void)binding(g, v, key.map_key ? "key" : "item", &current); type = DML_REC_NODE;
        if (count == 0) {
          code = resolve(g, type, current, &selected_source, steps, e);
          found = code == DML_SERVICE_OK; break;
        }
      } else { (void)binding(g, v, "container", &current); type = DML_REC_NODE; }
      continue;
    }
    if ((role >= DML_PROFILE_LIST_GET && role <= DML_PROFILE_MAP_KEY) || role == DML_PROFILE_MULTISET_GET) {
      if (count >= DML_PROFILE_PROVENANCE_LIMIT) { code = bounds(e, "pending provenance selector ceiling exceeded"); break; }
      dml_object_id key;
      (void)binding(g, v, role == DML_PROFILE_LIST_GET ? "index" : role == DML_PROFILE_MULTISET_GET ? "occurrence" : "key", &key);
      resolved k = {0}; code = resolve(g, DML_REC_NODE, key, &k, steps, e);
      if (code != DML_SERVICE_OK || k.incomplete) break;
      selectors[count++] = (selector_frame){datum(row(g, DML_REC_DATUM, &k.datum)), k.datum, role == DML_PROFILE_MAP_KEY};
      (void)binding(g, v, "container", &current); type = DML_REC_NODE;
      continue;
    }
    resolved container = {0}; code = resolve(g, DML_REC_DAG, dag, &container, steps, e);
    if (code != DML_SERVICE_OK || container.incomplete) break;
    dml_datum_view d = datum(row(g, DML_REC_DATUM, &container.datum));
    selector_frame key = selectors[--count]; dml_profile_selection selection = {0};
    code = select_view(d, key.view, &key.id, key.map_key, &selection, e);
    if (code != DML_SERVICE_OK) break;
    /* Recognition indexed each canonical member once, independently of the
     * profile's lexical field order and preserving full source identities. */
    if (!association(g, &dag, selection.index, key.map_key, &current)) break;
    type = DML_REC_NODE;
    if (count == 0) {
      code = resolve(g, type, current, &selected_source, steps, e);
      found = code == DML_SERVICE_OK; break;
    }
  }
  *selected = selected_source; *source = current; *found_out = found;
  return code;
}
dml_service_code dml_profile_provenance(dml_txn *tx, dml_record_type type,
    const dml_object_id *id, dml_bytes selector, bool map_key,
    dml_profile_result *out, dml_service_error *e) {
  dml_service_code code = arguments(tx, type, id, selector, out, sizeof(*out), e);
  if (code != DML_SERVICE_OK) return code;
  if ((type != DML_REC_NODE && type != DML_REC_DAG) || selector.data == NULL)
    return invalid(e, "provenance requires NODE/DAG and packed selector");
  if (selector.len > DML_PROFILE_MAX_RECORD) return bounds(e, "selector record ceiling exceeded");
  dml_error cause = {0}; selector_frame first = {.map_key = map_key};
  dml_status status = dml_datum_decode(selector.data, selector.len, &first.view, &cause);
  if (status == DML_OK) status = dml_datum_id(selector.data, selector.len, &first.id, &cause);
  if (status != DML_OK) return dml_service_from_core(e, &cause, "profile.provenance", false);
  dml_checked_dag g = {.txn = tx}; size_t steps = 0;
  code = dml_checked_dag_require(&g, type, id, e);
  selector_frame *selectors = NULL;
  if (code == DML_SERVICE_OK) {
    selectors = calloc(DML_PROFILE_PROVENANCE_LIMIT, sizeof(*selectors));
    if (selectors == NULL) code = memory(e);
  }
  resolved selected = {0}; dml_object_id source = {{0}}; bool found = false;
  if (code == DML_SERVICE_OK)
    code = provenance(&g, type, id, first, selectors, &steps, &selected, &source, &found, e);
  dml_profile_result result = {0};
  if (code == DML_SERVICE_OK && found) {
    code = copy_result(&g, selected, DML_PROFILE_NONE, (dml_object_id){{0}}, &result, e);
    if (!selected.incomplete) result.node_id = source;
  }
  free(selectors); code = finish(&g, code, e);
  if (code == DML_SERVICE_OK) *out = result; else dml_profile_result_free(&result);
  return code;
}
void dml_profile_sources_free(dml_profile_sources *out) {
  if (out) { free(out->items); *out = (dml_profile_sources){0}; }
}
dml_service_code dml_profile_members(dml_txn *tx, dml_record_type type,
    const dml_object_id *id, dml_profile_sources *out, dml_service_error *e) {
  dml_service_code code = arguments(tx, type, id, (dml_bytes){0}, out, sizeof(*out), e);
  if (code != DML_SERVICE_OK) return code;
  if (type != DML_REC_NODE && type != DML_REC_DAG)
    return invalid(e, "member provenance requires NODE/DAG");
  dml_checked_dag g = {.txn = tx}; size_t steps = 0; resolved root = {0};
  code = dml_checked_dag_require(&g, type, id, e);
  if (code == DML_SERVICE_OK) code = resolve(&g, type, *id, &root, &steps, e);
  dml_datum_view d = {0};
  if (code == DML_SERVICE_OK && !root.incomplete) d = datum(row(&g, DML_REC_DATUM, &root.datum));
  if (code == DML_SERVICE_OK && (root.incomplete ||
      (d.kind != DML_DATUM_LIST && d.kind != DML_DATUM_SET &&
       d.kind != DML_DATUM_MAP && d.kind != DML_DATUM_MULTISET)))
    code = dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, DML_INVALID_STATE, 0,
        "profile.members", "complete collection required");
  dml_profile_sources result = {0}; selector_frame *selectors = NULL;
  if (code == DML_SERVICE_OK) {
    result.count = d.count * (d.kind == DML_DATUM_MAP ? 2 : 1);
    result.items = result.count ? calloc(result.count, sizeof(*result.items)) : NULL;
    selectors = calloc(DML_PROFILE_PROVENANCE_LIMIT, sizeof(*selectors));
    if ((result.count && !result.items) || !selectors) code = memory(e);
  }
  for (size_t i = 0; code == DML_SERVICE_OK && i < result.count; i++) {
    selector_frame first = {0}; dml_buffer ordinal = {0};
    if (d.kind == DML_DATUM_LIST || d.kind == DML_DATUM_MULTISET) {
      dml_error cause = {0};
      dml_status status = dml_datum_encode(&(dml_datum_input){
          .kind = DML_DATUM_I64, .value.i64 = (int64_t)i}, &ordinal, &cause);
      if (status != DML_OK) { code = dml_service_from_core(e, &cause, "profile.members", false); break; }
      (void)dml_datum_decode(ordinal.data, ordinal.len, &first.view, NULL);
      (void)dml_datum_id(ordinal.data, ordinal.len, &first.id, NULL);
    } else {
      if (d.kind == DML_DATUM_MAP) {
        dml_datum_map_entry pair; (void)dml_datum_view_map_entry(&d, i / 2, &pair, NULL);
        first.id = pair.key; first.map_key = i % 2 == 0;
      } else (void)dml_datum_view_id(&d, i, &first.id, NULL);
      first.view = datum(row(&g, DML_REC_DATUM, &first.id));
    }
    resolved selected = {0}; dml_object_id source = {{0}}; bool found = false;
    code = provenance(&g, type, id, first, selectors, &steps, &selected, &source, &found, e);
    dml_buffer_free(&ordinal);
    if (code == DML_SERVICE_OK && found) {
      if (selected.incomplete) code = dml_service_fail(e, DML_SERVICE_UNSUPPORTED_PROFILE,
          DML_INVALID_STATE, 0, "profile.members", "member provenance is incomplete");
      else result.items[i] = (dml_profile_source){source, selected.kind};
    }
  }
  free(selectors); code = finish(&g, code, e);
  if (code == DML_SERVICE_OK) *out = result; else dml_profile_sources_free(&result);
  return code;
}

#include "dml/cas.h"
#include "dml/operation.h"
#include "dml/sync.h"
#include "cas_internal.h"
#include "commit_graph.h"
#include "encoding.h"
#include "service_internal.h"
#include "sha256.h"
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define yyjson_api static
#define YYJSON_DISABLE_INCR_READER 1
#include "../vendor/yyjson/yyjson.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#ifdef DML_CAS_TEST_ALLOCATOR
extern void *dml_cas_test_malloc(size_t);
extern void *dml_cas_test_realloc(void *, size_t);
extern uint64_t dml_cas_test_byte_limit;
extern uint64_t dml_cas_test_count_limit;
#define COUNT_LIMIT dml_cas_test_count_limit
#define gc_malloc dml_cas_test_malloc
#define gc_realloc dml_cas_test_realloc
#define BYTE_LIMIT dml_cas_test_byte_limit
#else
#define gc_malloc malloc
#define gc_realloc realloc
#define BYTE_LIMIT (UINT64_C(1) << 40)
#define COUNT_LIMIT DML_GRAPH_MAX_COUNT
#endif
static void *allocate(void *ctx, size_t n) { (void)ctx; return gc_malloc(n); }
static void *resize(void *ctx, void *p, size_t old, size_t n) { (void)ctx; (void)old; return gc_realloc(p, n); }
static void release(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator = {allocate, resize, release, NULL};
typedef struct { uint64_t size; uint8_t live; } inventory_row;
struct dml_cas_gc {
  dml_cas_snapshot *snapshot;
  dml_buffer metadata, etag, target, report;
  char *parent;
  size_t map_size;
  dml_commit_graph index;
  dml_cas_gc_info info;
  dml_sync_outcome *outcome;
  bool busy, deep;
  char *foreign[DML_CAS_GC_LIST_MAX];
  uint64_t foreign_count;
  uint8_t token[32];
  dml_cas_fetch_fn fetch;
  void *context;
};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data, b->len}; }
static dml_service_code fail(dml_service_error *e, dml_service_code c, const char *s) {
  return dml_service_fail(e, c, c == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      c == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK, 0, "cas.gc", s);
}
static dml_service_code stale(dml_service_error *e, const char *s) {
  return dml_service_fail(e, DML_SERVICE_CORE_ERROR, DML_INVALID_STATE, 0, "cas.gc", s);
}
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !an || !b || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y-x < an : x-y < bn;
}
static bool alias(const dml_cas_gc *p, const void *v, size_t n) {
  if (!p) return false;
  if (overlap(p, sizeof(*p), v, n) || dml_cas_snapshot_alias(p->snapshot, v, n)) return true;
  const dml_buffer *buffers[] = {&p->metadata, &p->etag, &p->target, &p->report};
  for (size_t i = 0; i < 4; i++) if (overlap(buffers[i]->data, buffers[i]->len, v, n)) return true;
  return overlap(p->parent, p->parent ? strlen(p->parent)+1 : 0, v, n);
}
static bool same(dml_bytes a, dml_bytes b) { return a.len == b.len && (!a.len || !memcmp(a.data, b.data, a.len)); }
static bool info_empty(const dml_cas_gc_info *p) {
  const bool zero = false;
  return !p->removed && !p->removed_bytes &&
      !memcmp(&p->attempted, &zero, sizeof(zero)) &&
      !memcmp(&p->unknown, &zero, sizeof(zero)) &&
      !memcmp(&p->terminal, &zero, sizeof(zero)) &&
      !memcmp(&p->closed, &zero, sizeof(zero));
}
static dml_service_code copy(dml_bytes input, dml_buffer *out, dml_service_error *e) {
  dml_buffer b = {0};
  if (input.len) {
    b.data = gc_malloc(input.len);
    if (!b.data) return fail(e, DML_SERVICE_RESOURCE_ERROR, "copy allocation failed");
    memcpy(b.data, input.data, input.len); b.len = input.len;
  }
  *out = b; return DML_SERVICE_OK;
}
static bool unhex(dml_bytes b, uint8_t *out, size_t n) {
  if (!b.data || b.len != n*2) return false;
  for (size_t i = 0; i < n*2; i++) if (!((b.data[i] >= '0' && b.data[i] <= '9') || (b.data[i] >= 'a' && b.data[i] <= 'f'))) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned a = b.data[i*2], c = b.data[i*2+1];
    out[i] = (uint8_t)((a <= '9' ? a-'0' : a-'a'+10)*16 + (c <= '9' ? c-'0' : c-'a'+10));
  }
  return true;
}
static void hex(const uint8_t *in, size_t n, char *out) {
  const char *digits = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) { out[i*2] = digits[in[i] >> 4]; out[i*2+1] = digits[in[i] & 15]; }
  out[n*2] = 0;
}
static bool number(yyjson_val *v, uint64_t *out) {
  if (!yyjson_is_raw(v)) return false;
  const char *s = yyjson_get_raw(v); size_t n = yyjson_get_len(v); uint64_t value = 0;
  if (!n) return false;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9' || value > (UINT64_MAX-(unsigned)(s[i]-'0'))/10) return false;
    value = value*10+(unsigned)(s[i]-'0');
  }
  *out = value; return true;
}
static dml_service_code canonical(yyjson_mut_val *v, size_t limit, dml_buffer *out, dml_service_error *e) {
  size_t n = 0; char *s = yyjson_mut_val_write_opts(v, 0, &allocator, &n, NULL);
  if (!s) return fail(e, DML_SERVICE_RESOURCE_ERROR, "JSON allocation failed");
  dml_structured_options options = {limit, limit, false};
  dml_service_code c = dml_structured_canonicalize((dml_bytes){(uint8_t *)s, n}, &options, out, e);
  free(s); return c;
}
static yyjson_doc *parse(dml_bytes b) { return yyjson_read_opts((char *)b.data, b.len, YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL); }
static dml_service_code close_index(dml_cas_gc *p, dml_service_error *e) {
  int native = dml_graph_close(&p->index, e);
  if (!native) return DML_SERVICE_OK;
  /* graph_close already recorded cleanup diagnostics. */
  if (e && e->code) return e->code;
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR, native, "cas.gc.cleanup", "inventory cleanup failed");
}
void dml_cas_gc_close(dml_cas_gc *p) {
  if (!p || p->busy) return;
  (void)dml_graph_close(&p->index, NULL);
  dml_cas_snapshot_close(p->snapshot);
  dml_sync_outcome_destroy(p->outcome);
  dml_buffer_free(&p->metadata); dml_buffer_free(&p->etag); dml_buffer_free(&p->target); dml_buffer_free(&p->report);
  for (size_t i = 0; i < DML_CAS_GC_LIST_MAX; i++) free(p->foreign[i]);
  free(p->parent); free(p);
}
dml_service_code dml_cas_gc_request_validate(dml_bytes expected, bool quiescent, dml_service_error *e) {
  if (overlap(expected.data, expected.len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  uint8_t token[32];
  if (!quiescent || !unhex(expected, token, 32)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "exact lowercase token and quiescence required");
  dml_service_error_clear(e); return DML_SERVICE_OK;
}
dml_service_code dml_cas_gc_open(const dml_cas_snapshot *s, bool deep, const char *parent, size_t map_size,
    dml_cas_gc **out, dml_service_error *e) {
  if (dml_cas_snapshot_alias(s, out, sizeof(*out)) || dml_cas_snapshot_alias(s, e, sizeof(*e)) ||
      overlap(out, sizeof(*out), e, sizeof(*e)) || overlap(parent, parent ? strlen(parent)+1 : 0, out, sizeof(*out)) ||
      overlap(parent, parent ? strlen(parent)+1 : 0, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!s || !out || *out || (parent && !*parent)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot, scratch parent and empty output required");
  if (map_size < 1048576) return fail(e, DML_SERVICE_INVALID_BOUNDS, "explicit import map must be at least 1 MiB");
  dml_cas_gc *p = gc_malloc(sizeof(*p));
  if (!p) return fail(e, DML_SERVICE_RESOURCE_ERROR, "plan allocation failed");
  *p = (dml_cas_gc){0}; p->map_size = map_size; p->deep = deep;
  dml_service_code c = dml_sync_outcome_create(&p->outcome, e);
  if (!c) c = dml_cas_snapshot_metadata(s, &p->metadata, e);
  if (!c) c = dml_cas_snapshot_etag(s, &p->etag, e);
  if (!c && !p->etag.len) c = fail(e, DML_SERVICE_NOT_FOUND, "GC requires initialized metadata");
  if (!c) c = dml_cas_snapshot_target(s, &p->target, e);
  if (!c) c = dml_cas_snapshot_open(span(&p->metadata), span(&p->etag), span(&p->target), &p->snapshot, e);
  if (!c && parent) {
    p->parent = gc_malloc(strlen(parent)+1);
    if (!p->parent) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "scratch path allocation failed");
    else strcpy(p->parent, parent);
  }
  if (c) dml_cas_gc_close(p); else { *out = p; dml_service_error_clear(e); }
  return c;
}
/* O + reserved zero + SHA256; foreign names and cursors are never LMDB keys. */
static bool object_key(dml_bytes name, uint8_t key[34]) {
  key[0] = 'O'; key[1] = 0;
  return name.len == 70 && !memcmp(name.data, "packs/", 6) &&
      unhex((dml_bytes){name.data+6, 64}, key+2, 32);
}
static size_t object_name(const uint8_t key[34], char out[75]) {
  memcpy(out, "packs/", 6); hex(key+2, 32, out+6); return 70;
}
static dml_service_code seed_token(dml_cas_gc *p, dml_sha256_context *hash, dml_service_error *e) {
  yyjson_doc *metadata = parse(span(&p->metadata)), *target = parse(span(&p->target));
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  yyjson_mut_val *metadata_copy = metadata && target && root ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(metadata)) : NULL;
  yyjson_mut_val *target_copy = metadata_copy ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(target)) : NULL;
  bool ok = target_copy && yyjson_mut_obj_add_str(doc, root, "profile", "dml-cas-gc-v1") &&
      yyjson_mut_obj_add_strn(doc, root, "metadata_etag", (const char *)p->etag.data, p->etag.len) &&
      yyjson_mut_obj_add_val(doc, root, "metadata", metadata_copy) &&
      yyjson_mut_obj_add_bool(doc, root, "deep", p->deep) &&
      yyjson_mut_obj_add_val(doc, root, "target", target_copy);
  dml_buffer bytes = {0};
  dml_service_code c = ok ? canonical(root, DML_CAS_GC_PAGE_MAX_SIZE*2u, &bytes, e) : fail(e, DML_SERVICE_RESOURCE_ERROR, "token JSON allocation failed");
  if (!c) { dml_sha256_init(hash); dml_sha256_update(hash, bytes.data, bytes.len); }
  dml_buffer_free(&bytes); yyjson_mut_doc_free(doc); yyjson_doc_free(metadata); yyjson_doc_free(target); return c;
}
static dml_service_code list_namespace(dml_cas_gc *p, dml_cas_gc_list_fn list, dml_service_error *e) {
  dml_sha256_context hash; dml_service_code c = seed_token(p, &hash, e);
  char continuation[DML_CAS_GC_CONTINUATION_MAX_SIZE+1] = {0}, previous[DML_CAS_GC_KEY_MAX_SIZE+1] = {0};
  size_t continuation_len = 0, previous_len = 0;
  uint64_t count = 0, bytes = 0, pages = 0; bool done = false, metadata_seen = false;
  while (!c && !done) {
    if (++pages > COUNT_LIMIT) { c = fail(e, DML_SERVICE_INVALID_BOUNDS, "namespace page limit"); break; }
    c = dml_graph_flush(&p->index, e);
    dml_buffer raw = {0}, normalized = {0};
    if (!c) c = list(p->context, (dml_bytes){(uint8_t *)continuation, continuation_len}, DML_CAS_GC_LIST_MAX, &raw, e);
    if (!c && ((!raw.data && raw.len) || raw.len > DML_CAS_GC_PAGE_MAX_SIZE)) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "oversize/invalid list page");
    if (!c) {
      dml_structured_options options = {DML_CAS_GC_PAGE_MAX_SIZE, DML_CAS_GC_PAGE_MAX_SIZE, false};
      c = dml_structured_canonicalize(span(&raw), &options, &normalized, e);
      if (c && c != DML_SERVICE_RESOURCE_ERROR) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "invalid list JSON");
    }
    yyjson_doc *doc = !c ? parse(span(&normalized)) : NULL;
    if (!c && !doc) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "list JSON allocation failed");
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *objects = yyjson_obj_get(root, "objects"), *next = yyjson_obj_get(root, "continuation");
    if (!c && (!yyjson_is_obj(root) || yyjson_obj_size(root) != 2 || !yyjson_is_arr(objects) ||
        yyjson_arr_size(objects) > DML_CAS_GC_LIST_MAX || !next)) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "invalid list page shape");
    if (!c && !yyjson_is_null(next)) {
      size_t n = yyjson_get_len(next); const char *s = yyjson_get_str(next);
      if (!yyjson_is_str(next) || !n || n > DML_CAS_GC_CONTINUATION_MAX_SIZE || !yyjson_arr_size(objects)) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "invalid list continuation");
      for (size_t i = 0; !c && i < n; i++) if ((unsigned char)s[i] < 0x21 || (unsigned char)s[i] > 0x7e) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "invalid continuation bytes");
      if (!c) {
        uint8_t key[33] = {'T'}, present = 1, prior = 0; bool found = false;
        dml_sha256((const uint8_t *)s, n, key+1);
        c = dml_graph_get(&p->index, key, sizeof(key), &prior, 1, &found, e);
        if (!c && found) c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "repeated continuation");
        if (!c) c = dml_graph_put(&p->index, key, sizeof(key), &present, 1, e);
        if (!c) { memcpy(continuation, s, n); continuation_len = n; }
      }
    } else if (!c) done = true;
    size_t i, n; yyjson_val *entry;
    if (!c) yyjson_arr_foreach(objects, i, n, entry) {
      yyjson_val *name = yyjson_obj_get(entry, "key"); uint64_t size = 0;
      if (!yyjson_is_obj(entry) || yyjson_obj_size(entry) != 2 || !yyjson_is_str(name) ||
          !number(yyjson_obj_get(entry, "size"), &size) || size > INT64_MAX) { c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "invalid namespace entry"); break; }
      const char *key_name = yyjson_get_str(name); size_t length = yyjson_get_len(name);
      size_t common = length < previous_len ? length : previous_len;
      int order = common ? memcmp(previous, key_name, common) : 0;
      if (!length || length > DML_CAS_GC_KEY_MAX_SIZE || memchr(key_name, 0, length) ||
          (previous_len && (order > 0 || (!order && previous_len >= length)))) { c = fail(e, DML_SERVICE_PROTOCOL_ERROR, "unordered/duplicate/oversize namespace key"); break; }
      if (count == COUNT_LIMIT || size > BYTE_LIMIT || bytes > BYTE_LIMIT-size) { c = fail(e, DML_SERVICE_INVALID_BOUNDS, "namespace count/byte limit"); break; }
      count++; bytes += size; memcpy(previous, key_name, length); previous_len = length;
      yyjson_mut_doc *row_doc = yyjson_mut_doc_new(&allocator);
      yyjson_mut_val *row = row_doc ? yyjson_val_mut_copy(row_doc, entry) : NULL; dml_buffer row_bytes = {0};
      c = row ? canonical(row, DML_CAS_GC_PAGE_MAX_SIZE, &row_bytes, e) : fail(e, DML_SERVICE_RESOURCE_ERROR, "row JSON allocation failed");
      if (!c) { dml_sha256_update(&hash, row_bytes.data, row_bytes.len); dml_sha256_update(&hash, (const uint8_t *)"\n", 1); }
      dml_buffer_free(&row_bytes); yyjson_mut_doc_free(row_doc); if (c) break;
      uint8_t object[34];
      if (object_key((dml_bytes){(const uint8_t *)key_name, length}, object)) {
        inventory_row record = {.size = size}; c = dml_graph_put(&p->index, object, sizeof(object), &record, sizeof(record), e);
      } else if (length == 13 && !memcmp(key_name, "metadata.json", 13)) {
        if (size != p->metadata.len) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "listed metadata size differs from snapshot");
        metadata_seen = true;
      } else {
        if (p->foreign_count < DML_CAS_GC_LIST_MAX) {
          char *s = gc_malloc(length+1);
          if (!s) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "foreign key allocation failed");
          else { memcpy(s, key_name, length); s[length] = 0; p->foreign[p->foreign_count] = s; }
        }
        p->foreign_count++;
      }
      if (c) break;
    }
    yyjson_doc_free(doc); dml_buffer_free(&normalized); dml_buffer_free(&raw);
  }
  if (!c && !metadata_seen) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "metadata absent from namespace listing");
  if (!c) { dml_sha256_final(&hash, p->token); c = dml_graph_flush(&p->index, e); }
  return c;
}
static dml_service_code checked_fetch(void *ctx, const uint8_t digest[32], uint64_t size,
    bool ranged, uint64_t start, uint64_t end, const char *path, dml_service_error *e) {
  dml_cas_gc *p = ctx;
  dml_service_code c = dml_graph_flush(&p->index, e);
  if (!c) c = p->fetch(p->context, digest, size, ranged, start, end, path, e);
  return c;
}
static dml_service_code mark_catalog(dml_cas_gc *p, dml_cas_available_fn available, dml_service_error *e) {
  dml_service_code c = DML_SERVICE_OK;
  size_t count = dml_cas_snapshot_pack_count(p->snapshot);
  for (size_t first = 0; !c && first < count;) {
    dml_cas_pack_info packs[DML_ENDPOINT_BATCH_MAX] = {0};
    bool flags[DML_ENDPOINT_BATCH_MAX] = {0};
    size_t batch = count-first < DML_ENDPOINT_BATCH_MAX ? count-first : DML_ENDPOINT_BATCH_MAX;
    for (size_t i = 0; !c && i < batch; ++i) {
      c = dml_cas_snapshot_pack(p->snapshot, first+i, packs+i, e);
      uint8_t key[34] = {'O', 0}; memcpy(key+2, packs[i].sha256, 32);
      inventory_row row = {0}; bool found = false;
      if (!c) c = dml_graph_get(&p->index, key, sizeof(key), &row, sizeof(row), &found, e);
      if (!c && (!found || row.size != packs[i].size))
        c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "catalogued pack absent or mis-sized in namespace");
      if (!c) { row.live = 1; c = dml_graph_put(&p->index, key, sizeof(key), &row, sizeof(row), e); }
    }
    /* No inventory transaction may span the exact checksum/size HEAD callback. */
    if (!c) c = dml_graph_flush(&p->index, e);
    if (!c) c = available(p->context, packs, batch, flags, e);
    for (size_t i = 0; !c && i < batch; ++i)
      if (!flags[i]) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "catalogued pack unavailable");
    first += batch;
  }
  return c;
}
static dml_service_code read_snapshot(dml_cas_gc *p, dml_cas_gc_read_fn read, dml_cas_snapshot **out, dml_buffer *metadata, dml_buffer *etag, dml_service_error *e) {
  dml_service_code c = dml_graph_flush(&p->index, e);
  if (!c) c = read(p->context, metadata, etag, e);
  if (!c) c = dml_cas_snapshot_open(span(metadata), span(etag), span(&p->target), out, e);
  return c;
}
static dml_service_code stable(dml_cas_gc *p, dml_cas_gc_read_fn read, dml_service_error *e) {
  dml_buffer metadata = {0}, etag = {0}; dml_cas_snapshot *snapshot = NULL;
  dml_service_code c = read_snapshot(p, read, &snapshot, &metadata, &etag, e);
  if (!c && (!etag.len || !same(span(&metadata), span(&p->metadata)) || !same(span(&etag), span(&p->etag)))) c = stale(e, "metadata changed/disappeared; inspect again");
  dml_cas_snapshot_close(snapshot); dml_buffer_free(&metadata); dml_buffer_free(&etag); return c;
}
static dml_service_code build_report(dml_cas_gc *p, dml_service_error *e) {
  uint64_t counts[2] = {0}, bytes[2] = {0}; uint8_t key[34] = {0}; size_t keylen = 0; bool found = false;
  dml_service_code c = DML_SERVICE_OK; inventory_row row;
  while (!c) {
    c = dml_graph_scan(&p->index, 'O', key, &keylen, sizeof(key), &row, sizeof(row), &found, e);
    if (c || !found) break;
    unsigned live = row.live ? 1 : 0; counts[live]++; bytes[live] += row.size;
  }
  if (!c) c = dml_graph_flush(&p->index, e);
  yyjson_doc *metadata = !c ? parse(span(&p->metadata)) : NULL;
  yyjson_doc *target = !c ? parse(span(&p->target)) : NULL;
  yyjson_mut_doc *doc = !c ? yyjson_mut_doc_new(&allocator) : NULL;
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL, *foreign = doc ? yyjson_mut_arr(doc) : NULL;
  yyjson_mut_val *target_copy = root && target ? yyjson_val_mut_copy(doc, yyjson_doc_get_root(target)) : NULL;
  if (!c && (!metadata || !target_copy || !foreign)) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "report JSON allocation failed");
  bool ok = !c;
  yyjson_val *state = metadata ? yyjson_doc_get_root(metadata) : NULL;
  if (ok) ok = yyjson_mut_obj_add_str(doc, root, "profile", "dml-cas-gc-v1") &&
      yyjson_mut_obj_add_val(doc, root, "target", target_copy) &&
      yyjson_mut_obj_add_bool(doc, root, "deep", p->deep) &&
      yyjson_mut_obj_add_strn(doc, root, "metadata_etag", (const char *)p->etag.data, p->etag.len) &&
      yyjson_mut_obj_add_uint(doc, root, "heads", yyjson_obj_size(yyjson_obj_get(state, "heads"))) &&
      yyjson_mut_obj_add_uint(doc, root, "tags", yyjson_obj_size(yyjson_obj_get(state, "tags"))) &&
      yyjson_mut_obj_add_uint(doc, root, "receipts", yyjson_obj_size(yyjson_obj_get(state, "receipts"))) &&
      yyjson_mut_obj_add_uint(doc, root, "foreign_count", p->foreign_count) &&
      yyjson_mut_obj_add_bool(doc, root, "foreign_keys_truncated", p->foreign_count > DML_CAS_GC_LIST_MAX) &&
      yyjson_mut_obj_add_bool(doc, root, "collectible", !p->foreign_count) &&
      yyjson_mut_obj_add_val(doc, root, "foreign_keys", foreign);
  for (size_t i = 0; ok && i < DML_CAS_GC_LIST_MAX && i < p->foreign_count; i++) ok = yyjson_mut_arr_add_str(doc, foreign, p->foreign[i]);
  for (unsigned i = 0; ok && i < 2; i++) {
    yyjson_mut_val *summary = yyjson_mut_obj(doc);
    ok = summary && yyjson_mut_obj_add_uint(doc, summary, "count", counts[i]) && yyjson_mut_obj_add_uint(doc, summary, "bytes", bytes[i]) &&
        yyjson_mut_obj_add_val(doc, root, i ? "live" : "unreachable", summary);
  }
  char token[65]; hex(p->token, 32, token);
  if (ok) ok = p->foreign_count ? yyjson_mut_obj_add_null(doc, root, "token") : yyjson_mut_obj_add_str(doc, root, "token", token);
  if (!c && !ok) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "report JSON allocation failed");
  dml_buffer report = {0}; if (!c) c = canonical(root, DML_CAS_GC_PAGE_MAX_SIZE, &report, e);
  if (!c) { dml_buffer_free(&p->report); p->report = report; }
  yyjson_mut_doc_free(doc); yyjson_doc_free(metadata); yyjson_doc_free(target); return c;
}
static dml_service_code inspect(dml_cas_gc *p, dml_cas_gc_list_fn list, dml_cas_fetch_fn fetch,
    dml_cas_available_fn available, dml_cas_gc_read_fn read, void *ctx, dml_service_error *e) {
  dml_service_code c = close_index(p, e);
  for (size_t i = 0; i < DML_CAS_GC_LIST_MAX; i++) { free(p->foreign[i]); p->foreign[i] = NULL; }
  p->foreign_count = 0; p->fetch = fetch; p->context = ctx;
  if (!c) c = dml_graph_open_at(&p->index, p->parent, ".dml-cas-gc-", e);
  if (!c) c = list_namespace(p, list, e);
  /* Classify catalogued absence/size/hash damage before a cold tail GET can
   * surface a transport-level not_found instead of stored-state integrity. */
  if (!c) c = mark_catalog(p, available, e);
  if (!c) {
    c = dml_cas_snapshot_validate(p->snapshot, p->deep, checked_fetch, p, p->parent, p->map_size, e);
    /* Published malformed closure is integrity damage, not a new caller's
     * invalid payload. Keep callback/resource failures and cleanup evidence. */
    if (c == DML_SERVICE_INTEGRITY_ERROR) {
      if (e) e->cause = DML_INTEGRITY_ERROR;
    }
  }
  if (!c) c = stable(p, read, e);
  if (!c) c = build_report(p, e);
  if (c) (void)close_index(p, e);
  return c;
}
static dml_service_code output(const dml_cas_gc *p, dml_buffer *out, dml_service_error *e) {
  if (alias(p, e, sizeof(*e)) || alias(p, out, sizeof(*out)) || overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || !out || out->data || out->len) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "plan and empty output required");
  return DML_SERVICE_OK;
}
dml_service_code dml_cas_gc_inspect(dml_cas_gc *p, dml_cas_gc_list_fn list, dml_cas_fetch_fn fetch,
    dml_cas_available_fn available, dml_cas_gc_read_fn read, void *ctx, dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(p, out, e); if (c) return c;
  if (p->busy || p->info.terminal || p->info.closed || !list || !fetch || !available || !read) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "active plan and inspection callbacks required");
  dml_service_error_clear(e); p->busy = true;
  c = inspect(p, list, fetch, available, read, ctx, e);
  if (!c) c = copy(span(&p->report), out, e);
  p->busy = false; if (!c) dml_service_error_clear(e); return c;
}
static dml_service_code expire(dml_cas_gc *p, uint64_t now, dml_cas_gc_read_fn read, dml_cas_attempt_fn attempt, dml_cas_metadata_fn metadata_cas, bool *changed, dml_service_error *e) {
  yyjson_doc *doc = parse(span(&p->metadata));
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "expiry JSON allocation failed");
  yyjson_val *root = yyjson_doc_get_root(doc); uint64_t ttl = 0;
  yyjson_val *policy = yyjson_obj_get(root, "receipt_ttl_seconds");
  if (!policy || !number(policy, &ttl) || now <= ttl) { yyjson_doc_free(doc); return DML_SERVICE_OK; }
  yyjson_mut_doc *mut = yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *body = mut ? yyjson_val_mut_copy(mut, root) : NULL;
  dml_service_code c = body ? DML_SERVICE_OK : fail(e, DML_SERVICE_RESOURCE_ERROR, "expiry JSON allocation failed");
  size_t i, n; yyjson_val *key, *value;
  if (!c) yyjson_obj_foreach(yyjson_obj_get(root, "receipts"), i, n, key, value) {
    uint64_t created = 0; (void)number(yyjson_obj_get(value, "created_at"), &created);
    if (created < now-ttl) { yyjson_mut_obj_remove_keyn(yyjson_mut_obj_get(body, "receipts"), yyjson_get_str(key), yyjson_get_len(key)); *changed = true; }
  }
  dml_buffer projected = {0}; if (!c && *changed) c = canonical(body, DML_CAS_METADATA_MAX_SIZE, &projected, e);
  if (!c && *changed) c = stable(p, read, e);
  if (!c && *changed) c = attempt(p->context, e);
  if (!c && *changed) {
    bool published = false;
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_MUTATION_ATTEMPT, NULL);
    c = metadata_cas(p->context, span(&p->etag), span(&projected), &published, e);
    (void)dml_sync_outcome_event(p->outcome, c ? DML_SYNC_TRANSPORT :
        published ? DML_SYNC_REPLY_ACK : DML_SYNC_REPLY_REJECT, NULL);
    if (!c && !published) c = fail(e, DML_SERVICE_CONFLICT, "GC original-ETag receipt expiry conflict");
    if (!c) {
      dml_cas_snapshot *snapshot = NULL; dml_buffer metadata = {0}, etag = {0};
      c = read_snapshot(p, read, &snapshot, &metadata, &etag, e);
      if (!c && (!etag.len || !same(span(&metadata), span(&projected)))) c = stale(e, "metadata changed after receipt expiry; inspect again");
      if (!c) {
        dml_cas_snapshot_close(p->snapshot); p->snapshot = snapshot; snapshot = NULL;
        dml_buffer_free(&p->metadata); p->metadata = metadata; metadata = (dml_buffer){0};
        dml_buffer_free(&p->etag); p->etag = etag; etag = (dml_buffer){0};
      }
      dml_cas_snapshot_close(snapshot); dml_buffer_free(&metadata); dml_buffer_free(&etag);
    }
  }
  dml_buffer_free(&projected); yyjson_mut_doc_free(mut); yyjson_doc_free(doc); return c;
}
static dml_service_code sweep(dml_cas_gc *p, dml_cas_gc_read_fn read, dml_cas_attempt_fn attempt, dml_cas_gc_delete_fn delete_object, dml_service_error *e) {
  uint8_t key[34] = {0}; size_t keylen = 0; bool found = false; inventory_row row; dml_service_code c = DML_SERVICE_OK;
  while (!c) {
    c = dml_graph_scan(&p->index, 'O', key, &keylen, sizeof(key), &row, sizeof(row), &found, e);
    if (c || !found) break;
    if (row.live) continue;
    /* Reserve the acknowledged-prefix record BEFORE IO. A map/disk failure
     * cannot lose knowledge of an already acknowledged delete. */
    uint8_t ack[9] = {'A'}; dml_write_u64_le(ack+1, p->info.removed);
    c = dml_graph_put(&p->index, ack, sizeof(ack), key, sizeof(key), e);
    if (!c) c = stable(p, read, e);
    if (!c) c = attempt(p->context, e);
    if (!c) {
      char name[75]; size_t length = object_name(key, name);
      (void)dml_sync_outcome_event(p->outcome, DML_SYNC_MUTATION_ATTEMPT, NULL);
      c = delete_object(p->context, (dml_bytes){(uint8_t *)name, length}, e);
      (void)dml_sync_outcome_event(p->outcome, c ? DML_SYNC_TRANSPORT : DML_SYNC_REPLY_ACK, NULL);
      if (!c) { p->info.removed++; p->info.removed_bytes += row.size; }
    }
  }
  if (!c) c = stable(p, read, e);
  /* On failure release a possible writer without replacing its first error. */
  if (p->index.txn) { mdb_txn_abort(p->index.txn); p->index.txn = NULL; p->index.dirty = 0; }
  return c;
}
static dml_service_code result(dml_cas_gc *p, dml_buffer *out, dml_service_error *e) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator); yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  bool ok = root && yyjson_mut_obj_add_strn(doc, root, "metadata_etag", (const char *)p->etag.data, p->etag.len) &&
      yyjson_mut_obj_add_uint(doc, root, "removed", p->info.removed) && yyjson_mut_obj_add_uint(doc, root, "removed_bytes", p->info.removed_bytes);
  dml_service_code c = ok ? canonical(root, DML_CAS_GC_PAGE_MAX_SIZE, out, e) : fail(e, DML_SERVICE_RESOURCE_ERROR, "result JSON allocation failed");
  yyjson_mut_doc_free(doc); return c;
}
dml_service_code dml_cas_gc_collect(dml_cas_gc *p, dml_bytes expected, bool quiescent, uint64_t now,
    dml_cas_gc_list_fn list, dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_gc_read_fn read, dml_cas_attempt_fn attempt,
    dml_cas_metadata_fn metadata_cas, dml_cas_gc_delete_fn delete_object, void *ctx, dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(p, out, e); if (c) return c;
  if (alias(p, expected.data, expected.len) || overlap(expected.data, expected.len, out, sizeof(*out)) || overlap(expected.data, expected.len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  c = dml_cas_gc_request_validate(expected, quiescent, e); if (c) return c;
  if (p->busy || p->info.terminal || p->info.closed || !list || !fetch || !available || !read || !attempt || !metadata_cas || !delete_object) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "one-shot plan and collection callbacks required");
  uint8_t token[32]; (void)unhex(expected, token, 32); p->busy = true;
  c = inspect(p, list, fetch, available, read, ctx, e);
  if (!c && (p->foreign_count || memcmp(token, p->token, 32))) c = stale(e, "inspection differs; inspect again");
  bool changed = false;
  if (!c) c = expire(p, now, read, attempt, metadata_cas, &changed, e);
  if (!c && changed) c = inspect(p, list, fetch, available, read, ctx, e);
  if (!c && p->foreign_count) c = stale(e, "foreign namespace after expiry; inspect again");
  if (!c) c = sweep(p, read, attempt, delete_object, e);
  if (!c) c = result(p, out, e);
  if (c == DML_SERVICE_TRANSPORT_ERROR) (void)dml_sync_outcome_event(p->outcome, DML_SYNC_TRANSPORT, NULL);
  dml_sync_outcome_info outcome = {0};
  (void)dml_sync_outcome_inspect(p->outcome, &outcome, NULL);
  p->info.attempted = outcome.attempted; p->info.unknown = outcome.uncertain;
  p->info.terminal = true; p->busy = false;
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_gc_report(const dml_cas_gc *p, dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(p, out, e); if (c) return c;
  if (p->busy) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "inactive plan required");
  if (!p->report.data) return fail(e, DML_SERVICE_NOT_FOUND, "no complete inspection");
  c = copy(span(&p->report), out, e); if (!c) dml_service_error_clear(e); return c;
}
dml_service_code dml_cas_gc_get_info(const dml_cas_gc *p, dml_cas_gc_info *out, dml_service_error *e) {
  if (alias(p, e, sizeof(*e)) || alias(p, out, sizeof(*out)) || overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !out || !info_empty(out)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "inactive plan and zero output required");
  *out = p->info; dml_service_error_clear(e); return DML_SERVICE_OK;
}
dml_service_code dml_cas_gc_removed_key(dml_cas_gc *p, uint64_t index, dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(p, out, e); if (c) return c;
  if (p->busy) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "inactive plan required");
  if (index >= p->info.removed) return fail(e, DML_SERVICE_NOT_FOUND, "acknowledged key index absent");
  uint8_t ack[9] = {'A'}, object[34]; bool found = false; dml_write_u64_le(ack+1, index);
  c = dml_graph_get(&p->index, ack, sizeof(ack), object, sizeof(object), &found, e);
  if (!c && !found) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "acknowledged key index damaged");
  if (!c) c = dml_graph_flush(&p->index, e);
  if (!c) { char name[75]; size_t n = object_name(object, name); c = copy((dml_bytes){(uint8_t *)name, n}, out, e); }
  if (c && p->index.txn) { mdb_txn_abort(p->index.txn); p->index.txn = NULL; p->index.dirty = 0; }
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_gc_finish(dml_cas_gc *p, bool clean, dml_service_error *e) {
  if (alias(p, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || p->info.closed) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "inactive unclosed plan required");
  if (clean) {
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_REQUEST, NULL);
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_ACK, NULL);
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_EOF, NULL);
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_EXIT_OK, NULL);
  } else (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_FAILED, NULL);
  (void)dml_sync_outcome_event(p->outcome, DML_SYNC_FINISH, NULL);
  dml_sync_outcome_info outcome = {0};
  (void)dml_sync_outcome_inspect(p->outcome, &outcome, NULL);
  p->info.attempted = outcome.attempted; p->info.unknown = outcome.uncertain;
  p->info.closed = true; p->info.terminal = true;
  if (!clean) return fail(e, DML_SERVICE_TRANSPORT_ERROR, "GC transport did not close cleanly");
  dml_service_error_clear(e); return DML_SERVICE_OK;
}

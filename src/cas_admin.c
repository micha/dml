#include "dml/cas.h"
#include "dml/operation.h"
#include "dml/sync.h"
#include "cas_internal.h"
#include "service_internal.h"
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
extern size_t dml_cas_test_list_limit;
#define admin_malloc dml_cas_test_malloc
#define admin_realloc dml_cas_test_realloc
#define LIST_LIMIT dml_cas_test_list_limit
#else
#define admin_malloc malloc
#define admin_realloc realloc
#define LIST_LIMIT DML_CAS_RECEIPT_LIST_MAX_SIZE
#endif
static void *allocate(void *ctx, size_t n) { (void)ctx; return admin_malloc(n); }
static void *resize(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx; (void)old; return admin_realloc(p, n);
}
static void release(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator = {allocate, resize, release, NULL};

struct dml_cas_admin {
  dml_buffer metadata, etag, name, guard, target;
  dml_cas_admin_kind kind;
  dml_ref_kind ref_kind;
  dml_object_id expected;
  dml_sync_outcome *outcome;
  dml_cas_admin_info info;
  bool busy, rejected, rechecked;
};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data, b->len}; }
static dml_service_code fail(dml_service_error *e, dml_service_code c, const char *detail) {
  return dml_service_fail(e, c, c == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      c == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK, 0, "cas.admin", detail);
}
static dml_service_code stale(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_CORE_ERROR, DML_INVALID_STATE, 0, "cas.admin", detail);
}
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !an || !b || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static bool zero(const void *p, size_t n) {
  const uint8_t *bytes = p;
  for (size_t i = 0; i < n; ++i) if (bytes[i]) return false;
  return true;
}
static bool same(dml_bytes a, dml_bytes b) {
  return a.len == b.len && (!a.len || !memcmp(a.data, b.data, a.len));
}
static bool equals(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) && !memcmp(yyjson_get_str(v), s, strlen(s));
}
static dml_bytes string(yyjson_val *v) {
  return (dml_bytes){(const uint8_t *)yyjson_get_str(v), yyjson_get_len(v)};
}
static uint64_t number(yyjson_val *v) {
  const char *s = yyjson_get_raw(v); uint64_t result = 0;
  if (s) for (size_t i = 0; i < yyjson_get_len(v); ++i) result = result * 10 + (unsigned)(s[i] - '0');
  return result;
}
static bool unhex(dml_bytes input, uint8_t *out, size_t size) {
  if (!input.data || input.len != size * 2) return false;
  for (size_t i = 0; i < size; ++i) {
    unsigned a = input.data[i*2], b = input.data[i*2+1];
    if (!((a >= '0' && a <= '9') || (a >= 'a' && a <= 'f')) ||
        !((b >= '0' && b <= '9') || (b >= 'a' && b <= 'f'))) return false;
    out[i] = (uint8_t)((a <= '9' ? a-'0' : a-'a'+10) * 16 + (b <= '9' ? b-'0' : b-'a'+10));
  }
  return true;
}
static void hex(const uint8_t *input, size_t size, char *out) {
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < size; ++i) { out[i*2] = digits[input[i] >> 4]; out[i*2+1] = digits[input[i] & 15]; }
  out[size*2] = 0;
}
static yyjson_doc *parse(dml_bytes bytes) {
  return yyjson_read_opts((char *)bytes.data, bytes.len, YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL);
}
static dml_service_code canonical_mut(yyjson_mut_val *value, size_t maximum,
    dml_buffer *out, dml_service_error *e) {
  size_t size = 0;
  char *bytes = yyjson_mut_val_write_opts(value, 0, &allocator, &size, NULL);
  if (!bytes) return fail(e, DML_SERVICE_RESOURCE_ERROR, "JSON allocation failed");
  dml_structured_options options = {maximum, maximum, false};
  dml_service_code c = dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes, size}, &options, out, e);
  free(bytes); return c;
}
static dml_service_code canonical_value(yyjson_val *value, dml_buffer *out, dml_service_error *e) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *copy = doc ? yyjson_val_mut_copy(doc, value) : NULL;
  dml_service_code c = copy ? canonical_mut(copy, DML_CAS_METADATA_MAX_SIZE, out, e) :
      fail(e, DML_SERVICE_RESOURCE_ERROR, "JSON allocation failed");
  yyjson_mut_doc_free(doc); return c;
}
static dml_service_code output(const dml_cas_snapshot *snapshot, dml_bytes a, dml_bytes b,
    dml_buffer *out, dml_service_error *e) {
  if (dml_cas_snapshot_alias(snapshot, out, sizeof(*out)) || dml_cas_snapshot_alias(snapshot, e, sizeof(*e)) ||
      overlap(out, sizeof(*out), e, sizeof(*e)) || overlap(a.data, a.len, out, sizeof(*out)) ||
      overlap(b.data, b.len, out, sizeof(*out)) || overlap(a.data, a.len, e, sizeof(*e)) ||
      overlap(b.data, b.len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || out->data || out->len || (!a.data && a.len) || (!b.data && b.len))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "empty output and valid input spans required");
  return DML_SERVICE_OK;
}
static dml_service_code snapshot_doc(const dml_cas_snapshot *snapshot, yyjson_doc **out, dml_service_error *e) {
  dml_buffer bytes = {0};
  dml_service_code c = dml_cas_snapshot_metadata(snapshot, &bytes, e);
  if (!c) { *out = parse(span(&bytes)); if (!*out) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "metadata allocation failed"); }
  dml_buffer_free(&bytes); return c;
}
static yyjson_val *receipt_at(yyjson_doc *doc, dml_bytes id) {
  return yyjson_obj_getn(yyjson_obj_get(yyjson_doc_get_root(doc), "receipts"), (const char *)id.data, id.len);
}
/* The operation codec owns receipt normalization; this builds only its copied
 * public projection and delegates descriptor digest/roots to the DMLP codec. */
static dml_service_code projection(dml_bytes id, dml_bytes bytes, yyjson_val *receipt,
    dml_buffer *out, dml_service_error *e) {
  if (bytes.len > DML_CAS_RECEIPT_TOKEN_MAX_SIZE / 2)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt token exceeds 512 KiB");
  yyjson_val *intent = yyjson_obj_get(receipt, "intent"), *updates = yyjson_obj_get(intent, "updates");
  size_t count = yyjson_arr_size(updates);
  dml_ref_update descriptors[DML_REF_BATCH_MAX];
  dml_object_id expected[DML_REF_BATCH_MAX], targets[DML_REF_BATCH_MAX];
  memset(descriptors, 0, sizeof(descriptors));
  for (size_t i = 0; i < count; ++i) {
    yyjson_val *row = yyjson_arr_get(updates, i);
    dml_ref_update *u = &descriptors[i];
    u->name = string(yyjson_obj_get(row, "name"));
    u->kind = equals(yyjson_obj_get(row, "kind"), "head") ? DML_REF_HEAD : DML_REF_TAG;
    u->op = equals(yyjson_obj_get(row, "op"), "delete") ? DML_REF_DELETE :
        equals(yyjson_obj_get(row, "op"), "force_put") ? DML_REF_FORCE_PUT : DML_REF_PUT;
    if (!yyjson_is_null(yyjson_obj_get(row, "expected"))) {
      unhex(string(yyjson_obj_get(row, "expected")), expected[i].bytes, 16); u->expected = &expected[i];
    }
    if (!yyjson_is_null(yyjson_obj_get(row, "target"))) {
      unhex(string(yyjson_obj_get(row, "target")), targets[i].bytes, 16); u->target = &targets[i];
    }
  }
  uint8_t stream[32]; unhex(string(yyjson_obj_get(intent, "stream_sha256")), stream, 32);
  dml_buffer packed = {0}; dml_push_receipt_view *view = NULL; dml_push_receipt_info info = {0};
  dml_error core_error = {0};
  dml_status status = dml_push_receipt_encode(descriptors, count, (dml_bytes){stream, 32},
      number(yyjson_obj_get(receipt, "created_at")), &packed, &core_error);
  if (!status) status = dml_push_receipt_view_open(span(&packed), &view, &core_error);
  if (!status) status = dml_push_receipt_view_info(view, &info, &core_error);
  dml_service_code c = status ? dml_service_fail(e, status == DML_OUT_OF_MEMORY ?
      DML_SERVICE_RESOURCE_ERROR : DML_SERVICE_CORE_ERROR, status, core_error.native_code, "cas.admin", core_error.detail) : DML_SERVICE_OK;
  yyjson_mut_doc *doc = !c ? yyjson_mut_doc_new(&allocator) : NULL;
  yyjson_mut_val *root = doc ? yyjson_mut_obj(doc) : NULL;
  char digest[65]; hex(info.updates_sha256, 32, digest);
  char *token = !c ? admin_malloc(bytes.len * 2 + 1) : NULL;
  if (!c && token) hex(bytes.data, bytes.len, token);
  yyjson_mut_val *updates_copy = root && token ? yyjson_val_mut_copy(doc, updates) : NULL;
  yyjson_mut_val *roots_copy = updates_copy ? yyjson_val_mut_copy(doc, yyjson_obj_get(intent, "roots")) : NULL;
  yyjson_mut_val *stream_copy = roots_copy ? yyjson_val_mut_copy(doc, yyjson_obj_get(intent, "stream_sha256")) : NULL;
  bool ok = stream_copy && yyjson_mut_obj_add_str(doc, root, "profile", "dml-push-receipt-v1") &&
      yyjson_mut_obj_add_strncpy(doc, root, "operation_id", (const char *)id.data, id.len) &&
      yyjson_mut_obj_add_uint(doc, root, "created_at", info.created_at) &&
      yyjson_mut_obj_add_val(doc, root, "updates", updates_copy) &&
      yyjson_mut_obj_add_strcpy(doc, root, "updates_sha256", digest) &&
      yyjson_mut_obj_add_val(doc, root, "roots", roots_copy) &&
      yyjson_mut_obj_add_val(doc, root, "stream_sha256", stream_copy) &&
      yyjson_mut_obj_add_strcpy(doc, root, "token", token);
  if (!c && !ok) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "receipt projection allocation failed");
  if (!c) c = canonical_mut(root, DML_CAS_RECEIPT_LIST_MAX_SIZE, out, e);
  free(token); yyjson_mut_doc_free(doc); dml_push_receipt_view_close(&view); dml_buffer_free(&packed);
  return c;
}
dml_service_code dml_cas_receipt_inspect_value(dml_bytes id, dml_bytes receipt,
    dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(NULL, id, receipt, out, e);
  if (c) return c;
  if (dml_name_validate(id, NULL) != DML_OK || !receipt.data || !receipt.len)
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "receipt and valid operation ID required");
  if (receipt.len > DML_CAS_RECEIPT_TOKEN_MAX_SIZE / 2)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt token exceeds 512 KiB");
  dml_buffer checked = {0}; yyjson_doc *doc = NULL;
  c = dml_operation_canonicalize(DML_OPERATION_RECEIPT, receipt, true, &checked, e);
  if (!c) { doc = parse(span(&checked)); if (!doc) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "receipt allocation failed"); }
  yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
  if (!c && !same(id, string(yyjson_obj_get(yyjson_obj_get(root, "intent"), "operation_id"))))
    c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "receipt operation ID differs");
  if (!c) c = projection(id, receipt, root, out, e);
  yyjson_doc_free(doc); dml_buffer_free(&checked);
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_receipt_inspect(const dml_cas_snapshot *snapshot, dml_bytes id,
    dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(snapshot, id, (dml_bytes){0}, out, e);
  if (c) return c;
  if (!snapshot || dml_name_validate(id, NULL) != DML_OK)
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot and valid operation ID required");
  yyjson_doc *doc = NULL; dml_buffer bytes = {0};
  c = snapshot_doc(snapshot, &doc, e);
  yyjson_val *receipt = !c ? receipt_at(doc, id) : NULL;
  if (!c && !receipt) c = fail(e, DML_SERVICE_NOT_FOUND, "receipt absent in original metadata");
  if (!c) c = canonical_value(receipt, &bytes, e);
  if (!c) c = projection(id, span(&bytes), receipt, out, e);
  dml_buffer_free(&bytes); yyjson_doc_free(doc);
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_receipt_list(const dml_cas_snapshot *snapshot, dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(snapshot, (dml_bytes){0}, (dml_bytes){0}, out, e);
  if (c) return c;
  if (!snapshot) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot required");
  yyjson_doc *doc = NULL; yyjson_mut_doc *mut = NULL;
  c = snapshot_doc(snapshot, &doc, e);
  if (!c) { mut = yyjson_mut_doc_new(&allocator); if (!mut) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "list allocation failed"); }
  yyjson_mut_val *array = mut ? yyjson_mut_arr(mut) : NULL;
  if (!c && !array) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "list allocation failed");
  size_t envelope = sizeof("{\"ok\":[]}") - 1, i, n;
  yyjson_val *key, *value, *receipts = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "receipts") : NULL;
  if (!c) yyjson_obj_foreach(receipts, i, n, key, value) {
    dml_buffer bytes = {0}, report = {0}; yyjson_doc *row = NULL;
    c = canonical_value(value, &bytes, e);
    if (!c) c = projection(string(key), span(&bytes), value, &report, e);
    if (!c && (envelope > LIST_LIMIT || report.len + (i != 0) > LIST_LIMIT - envelope))
      c = fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt list envelope exceeds 10 MiB");
    if (!c) { envelope += report.len + (i != 0); row = parse(span(&report)); if (!row) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "list allocation failed"); }
    yyjson_mut_val *copy = !c ? yyjson_val_mut_copy(mut, yyjson_doc_get_root(row)) : NULL;
    if (!c && (!copy || !yyjson_mut_arr_add_val(array, copy)))
      c = fail(e, DML_SERVICE_RESOURCE_ERROR, "list allocation failed");
    yyjson_doc_free(row); dml_buffer_free(&bytes); dml_buffer_free(&report);
    if (c) break;
  }
  if (!c && envelope > LIST_LIMIT) c = fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt list envelope exceeds 10 MiB");
  if (!c) c = canonical_mut(array, DML_CAS_RECEIPT_LIST_MAX_SIZE, out, e);
  yyjson_mut_doc_free(mut); yyjson_doc_free(doc);
  if (!c) dml_service_error_clear(e);
  return c;
}
static dml_service_code receipt_intent(yyjson_val *intent, dml_buffer *out, dml_service_error *e) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *copy = doc ? yyjson_val_mut_copy(doc, intent) : NULL;
  /* obj_put accepts a NULL value as deletion, not allocation failure. */
  yyjson_mut_val *local = copy ? yyjson_mut_null(doc) : NULL;
  yyjson_mut_val *key = local ? yyjson_mut_str(doc, "local") : NULL;
  bool ok = key && yyjson_mut_obj_put(copy, key, local);
  dml_service_code c = ok ? canonical_mut(copy, DML_OPERATION_MAX_SIZE, out, e) :
      fail(e, DML_SERVICE_RESOURCE_ERROR, "intent allocation failed");
  yyjson_mut_doc_free(doc); return c;
}
static dml_service_code lookup_input(dml_bytes input, dml_bytes selector,
    yyjson_doc **out, dml_buffer *wanted, dml_service_error *e) {
  dml_buffer checked = {0}, target = {0}; yyjson_doc *intent = NULL;
  dml_service_code c = dml_operation_canonicalize(DML_OPERATION_INTENT, input, true, &checked, e);
  if (!c) { intent = parse(span(&checked)); if (!intent) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "intent allocation failed"); }
  yyjson_val *root = intent ? yyjson_doc_get_root(intent) : NULL;
  if (!c && !equals(yyjson_obj_get(root, "action"), "push")) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "push intent required");
  if (!c) c = canonical_value(yyjson_obj_get(root, "target"), &target, e);
  if (!c && !same(selector, span(&target))) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "lookup target differs");
  if (!c) c = receipt_intent(root, wanted, e);
  dml_buffer_free(&checked); dml_buffer_free(&target);
  if (c) yyjson_doc_free(intent); else *out = intent;
  return c;
}
dml_service_code dml_cas_receipt_lookup_validate(dml_bytes input, dml_bytes target, dml_service_error *e) {
  if (overlap(input.data, input.len, e, sizeof(*e)) || overlap(target.data, target.len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  dml_cas_snapshot *snapshot = NULL; yyjson_doc *intent = NULL; dml_buffer selector = {0}, wanted = {0};
  dml_service_code c = dml_cas_snapshot_open((dml_bytes){0}, (dml_bytes){0}, target, &snapshot, e);
  if (!c) c = dml_cas_snapshot_target(snapshot, &selector, e);
  if (!c) c = lookup_input(input, span(&selector), &intent, &wanted, e);
  dml_cas_snapshot_close(snapshot); yyjson_doc_free(intent); dml_buffer_free(&selector); dml_buffer_free(&wanted);
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_receipt_lookup(const dml_cas_snapshot *snapshot, dml_bytes input,
    dml_buffer *out, dml_service_error *e) {
  dml_service_code c = output(snapshot, input, (dml_bytes){0}, out, e);
  if (c) return c;
  if (!snapshot) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot required");
  dml_buffer wanted = {0}, actual = {0}, selector = {0};
  yyjson_doc *intent = NULL, *doc = NULL;
  c = dml_cas_snapshot_target(snapshot, &selector, e);
  if (!c) c = lookup_input(input, span(&selector), &intent, &wanted, e);
  yyjson_val *root = intent ? yyjson_doc_get_root(intent) : NULL;
  if (!c) c = snapshot_doc(snapshot, &doc, e);
  dml_bytes id = !c ? string(yyjson_obj_get(root, "operation_id")) : (dml_bytes){0};
  yyjson_val *receipt = !c ? receipt_at(doc, id) : NULL;
  if (!c && !receipt) c = fail(e, DML_SERVICE_NOT_FOUND, "receipt absent in original metadata");
  if (!c) c = canonical_value(yyjson_obj_get(receipt, "intent"), &actual, e);
  if (!c && !same(span(&wanted), span(&actual))) c = stale(e, "operation ID collision");
  dml_buffer bytes = {0};
  if (!c) c = canonical_value(receipt, &bytes, e);
  if (!c) c = projection(id, span(&bytes), receipt, out, e);
  dml_buffer_free(&bytes); dml_buffer_free(&wanted); dml_buffer_free(&actual);
  dml_buffer_free(&selector); yyjson_doc_free(intent); yyjson_doc_free(doc);
  if (!c) dml_service_error_clear(e);
  return c;
}
static bool alias(const dml_cas_admin *p, const void *out, size_t size) {
  if (overlap(p, p ? sizeof(*p) : 0, out, size)) return true;
  if (p) {
    const dml_buffer *buffers[] = {&p->metadata, &p->etag, &p->name, &p->guard, &p->target};
    for (size_t i = 0; i < sizeof(buffers)/sizeof(*buffers); ++i)
      if (overlap(buffers[i]->data, buffers[i]->len, out, size)) return true;
  }
  return false;
}
static dml_service_code copy_bytes(dml_bytes input, dml_buffer *out, dml_service_error *e) {
  if (!input.len) return DML_SERVICE_OK;
  uint8_t *data = admin_malloc(input.len);
  if (!data) return fail(e, DML_SERVICE_RESOURCE_ERROR, "guard allocation failed");
  memcpy(data, input.data, input.len); *out = (dml_buffer){data, input.len}; return DML_SERVICE_OK;
}
void dml_cas_admin_close(dml_cas_admin *p) {
  if (!p || p->busy) return;
  dml_buffer_free(&p->metadata); dml_buffer_free(&p->etag); dml_buffer_free(&p->name);
  dml_buffer_free(&p->guard); dml_buffer_free(&p->target);
  dml_sync_outcome_destroy(p->outcome); free(p);
}
static bool request_shape(const dml_cas_admin_request *r) {
  bool name = r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT || r->kind == DML_CAS_ADMIN_DELETE_REF;
  if (name ? dml_name_validate(r->name, NULL) != DML_OK : r->name.data || r->name.len) return false;
  if (r->kind != DML_CAS_ADMIN_PRUNE_RECEIPT && (r->token.data || r->token.len)) return false;
  if (r->kind != DML_CAS_ADMIN_DELETE_REF && (r->ref_kind || !zero(&r->expected, sizeof(r->expected)))) return false;
  switch (r->kind) {
    case DML_CAS_ADMIN_PRUNE_RECEIPT: return !r->value && !r->enabled && r->token.data && r->token.len && !(r->token.len & 1);
    case DML_CAS_ADMIN_PRUNE_OLDER_THAN: return !r->enabled;
    case DML_CAS_ADMIN_SET_TTL: return r->enabled ? r->value != 0 : r->value == 0;
    case DML_CAS_ADMIN_DELETE_REF: return !r->value && !r->enabled && (r->ref_kind == DML_REF_HEAD || r->ref_kind == DML_REF_TAG);
    default: return false;
  }
}
static dml_service_code token_validate(const dml_cas_admin_request *r, dml_bytes selector,
    dml_buffer *out, dml_service_error *e) {
  dml_buffer token = {0}, checked = {0}, target = {0}; yyjson_doc *doc = NULL;
  token.len = r->token.len / 2; token.data = admin_malloc(token.len);
  dml_service_code c = token.data ? DML_SERVICE_OK : fail(e, DML_SERVICE_RESOURCE_ERROR, "token allocation failed");
  if (!c && !unhex(r->token, token.data, token.len)) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "lowercase complete receipt token required");
  if (!c) c = dml_operation_canonicalize(DML_OPERATION_RECEIPT, span(&token), true, &checked, e);
  if (!c) { doc = parse(span(&checked)); if (!doc) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "token allocation failed"); }
  yyjson_val *intent = doc ? yyjson_obj_get(yyjson_doc_get_root(doc), "intent") : NULL;
  if (!c && !same(r->name, string(yyjson_obj_get(intent, "operation_id")))) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "token operation ID differs");
  if (!c) c = canonical_value(yyjson_obj_get(intent, "target"), &target, e);
  if (!c && !same(selector, span(&target))) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "token target differs");
  yyjson_doc_free(doc); dml_buffer_free(&checked); dml_buffer_free(&target);
  if (c) dml_buffer_free(&token); else *out = token;
  return c;
}
dml_service_code dml_cas_admin_request_validate(const dml_cas_admin_request *r, dml_bytes target, dml_service_error *e) {
  if (overlap(r, r ? sizeof(*r) : 0, e, sizeof(*e)) || overlap(target.data, target.len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (r && (overlap(r->name.data, r->name.len, e, sizeof(*e)) || overlap(r->token.data, r->token.len, e, sizeof(*e)))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!r || !request_shape(r)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "complete local request required");
  if (r->token.len > DML_CAS_RECEIPT_TOKEN_MAX_SIZE) return fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt token exceeds 512 KiB");
  dml_cas_snapshot *snapshot = NULL; dml_buffer selector = {0}, token = {0};
  dml_service_code c = dml_cas_snapshot_open((dml_bytes){0}, (dml_bytes){0}, target, &snapshot, e);
  if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) c = dml_cas_snapshot_target(snapshot, &selector, e);
  if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) c = token_validate(r, span(&selector), &token, e);
  dml_cas_snapshot_close(snapshot); dml_buffer_free(&selector); dml_buffer_free(&token);
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_admin_open(const dml_cas_snapshot *snapshot, const dml_cas_admin_request *r,
    dml_cas_admin **out, dml_service_error *e) {
  if (dml_cas_snapshot_alias(snapshot, out, sizeof(*out)) || dml_cas_snapshot_alias(snapshot, e, sizeof(*e)) ||
      overlap(out, sizeof(*out), e, sizeof(*e)) || overlap(r, r ? sizeof(*r) : 0, out, sizeof(*out)) ||
      overlap(r, r ? sizeof(*r) : 0, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (r && (overlap(r->name.data, r->name.len, out, sizeof(*out)) || overlap(r->name.data, r->name.len, e, sizeof(*e)) ||
      overlap(r->token.data, r->token.len, out, sizeof(*out)) || overlap(r->token.data, r->token.len, e, sizeof(*e)))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!snapshot || !r || !out || *out || !request_shape(r)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot, complete request and empty output required");
  if (r->token.len > DML_CAS_RECEIPT_TOKEN_MAX_SIZE) return fail(e, DML_SERVICE_INVALID_BOUNDS, "receipt token exceeds 512 KiB");
  dml_cas_admin *p = admin_malloc(sizeof(*p));
  if (!p) return fail(e, DML_SERVICE_RESOURCE_ERROR, "admin allocation failed");
  *p = (dml_cas_admin){0}; p->kind = r->kind; p->ref_kind = r->ref_kind; p->expected = r->expected;
  dml_service_code c = dml_sync_outcome_create(&p->outcome, e);
  dml_buffer token = {0}, selector = {0}; yyjson_doc *state = NULL;
  if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) c = dml_cas_snapshot_target(snapshot, &selector, e);
  if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) c = token_validate(r, span(&selector), &token, e);
  if (!c) c = snapshot_doc(snapshot, &state, e);
  if (!c) c = dml_cas_snapshot_etag(snapshot, &p->etag, e);
  yyjson_mut_doc *mut = !c ? yyjson_mut_doc_new(&allocator) : NULL;
  yyjson_mut_val *body = mut ? yyjson_val_mut_copy(mut, yyjson_doc_get_root(state)) : NULL;
  if (!c && !body) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "metadata allocation failed");
  if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) {
    yyjson_val *receipt = receipt_at(state, r->name); dml_buffer actual = {0};
    if (!receipt) c = fail(e, DML_SERVICE_NOT_FOUND, "receipt absent in original metadata");
    if (!c) c = canonical_value(receipt, &actual, e);
    if (!c && !same(span(&actual), span(&token))) c = stale(e, "receipt differs from exact token");
    if (!c) { yyjson_mut_obj_remove_keyn(yyjson_mut_obj_get(body, "receipts"), (const char *)r->name.data, r->name.len); p->info.removed = 1; p->info.changed = true; }
    dml_buffer_free(&actual);
  } else if (!c && r->kind == DML_CAS_ADMIN_PRUNE_OLDER_THAN) {
    size_t i, n; yyjson_val *key, *value;
    yyjson_obj_foreach(yyjson_obj_get(yyjson_doc_get_root(state), "receipts"), i, n, key, value) {
      if (number(yyjson_obj_get(value, "created_at")) <= r->value) {
        yyjson_mut_obj_remove_keyn(yyjson_mut_obj_get(body, "receipts"), yyjson_get_str(key), yyjson_get_len(key)); p->info.removed++;
      }
    }
    p->info.changed = p->info.removed != 0;
  } else if (!c && r->kind == DML_CAS_ADMIN_SET_TTL) {
    yyjson_mut_obj_remove_key(body, "receipt_ttl_seconds");
    if (r->enabled && !yyjson_mut_obj_add_uint(mut, body, "receipt_ttl_seconds", r->value)) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "TTL allocation failed");
    p->info.changed = true; /* Explicit policy writes retain the original CAS guard. */
  } else if (!c && r->kind == DML_CAS_ADMIN_DELETE_REF) {
    const char *ns = r->ref_kind == DML_REF_TAG ? "tags" : "heads";
    yyjson_val *pointer = yyjson_obj_getn(yyjson_obj_get(yyjson_doc_get_root(state), ns), (const char *)r->name.data, r->name.len);
    uint8_t actual[16] = {0};
    if (!pointer) c = fail(e, DML_SERVICE_NOT_FOUND, "ref absent in original metadata");
    if (!c) unhex(string(yyjson_obj_get(pointer, "root")), actual, 16);
    if (!c && memcmp(actual, r->expected.bytes, 16)) c = stale(e, "ref differs from expected ID");
    if (!c) { yyjson_mut_obj_remove_keyn(yyjson_mut_obj_get(body, ns), (const char *)r->name.data, r->name.len); p->info.changed = true; p->info.removed = 1; }
  }
  if (!c) c = canonical_mut(body, DML_CAS_METADATA_MAX_SIZE, &p->metadata, e);
  if (!c && (r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT || r->kind == DML_CAS_ADMIN_DELETE_REF)) {
    c = copy_bytes(r->name, &p->name, e);
    if (!c) c = dml_cas_snapshot_target(snapshot, &p->target, e);
    if (!c && r->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) c = copy_bytes(span(&token), &p->guard, e);
  }
  yyjson_mut_doc_free(mut); yyjson_doc_free(state);
  dml_buffer_free(&token); dml_buffer_free(&selector);
  if (c) dml_cas_admin_close(p); else { *out = p; dml_service_error_clear(e); }
  return c;
}
dml_service_code dml_cas_admin_apply(dml_cas_admin *p, dml_cas_attempt_fn attempt,
    dml_cas_metadata_fn metadata_cas, void *context, dml_service_error *e) {
  if (alias(p, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || p->info.terminal || p->info.closed || !attempt || !metadata_cas)
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "active one-shot plan and callbacks required");
  p->busy = true; dml_service_code c = DML_SERVICE_OK;
  if (p->info.changed) {
    c = attempt(context, e);
    if (!c) {
      (void)dml_sync_outcome_event(p->outcome, DML_SYNC_MUTATION_ATTEMPT, NULL);
      p->info.attempted = true; bool published = false;
      c = metadata_cas(context, span(&p->etag), span(&p->metadata), &published, e);
      (void)dml_sync_outcome_event(p->outcome, c ? DML_SYNC_TRANSPORT :
          published ? DML_SYNC_REPLY_ACK : DML_SYNC_REPLY_REJECT, NULL);
      if (!c && !published) { p->rejected = true; c = fail(e, DML_SERVICE_CONFLICT, "original metadata ETag differs"); }
      else if (!c) p->info.published = true;
    } else (void)dml_sync_outcome_event(p->outcome, DML_SYNC_TRANSPORT, NULL);
  }
  dml_sync_outcome_info outcome = {0};
  (void)dml_sync_outcome_inspect(p->outcome, &outcome, NULL); p->info.unknown = outcome.uncertain;
  p->busy = false; p->info.terminal = true;
  if (!c) dml_service_error_clear(e);
  return c;
}
dml_service_code dml_cas_admin_finish(dml_cas_admin *p, bool clean, dml_service_error *e) {
  if (alias(p, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !p->info.terminal || p->info.closed)
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "applied unclosed plan required");
  dml_sync_outcome_info outcome = {0};
  (void)dml_sync_outcome_inspect(p->outcome, &outcome, NULL);
  if (clean && !outcome.failure) {
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_REQUEST, NULL);
    (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_ACK, NULL);
  } else if (!clean) (void)dml_sync_outcome_event(p->outcome, DML_SYNC_CLOSE_FAILED, NULL);
  (void)dml_sync_outcome_event(p->outcome, DML_SYNC_EOF, NULL);
  (void)dml_sync_outcome_event(p->outcome, clean ? DML_SYNC_EXIT_OK : DML_SYNC_EXIT_FAILED, NULL);
  (void)dml_sync_outcome_event(p->outcome, DML_SYNC_FINISH, NULL);
  outcome = (dml_sync_outcome_info){0}; (void)dml_sync_outcome_inspect(p->outcome, &outcome, NULL);
  p->info.closed = true; p->info.unknown = outcome.outcome == DML_SYNC_UNKNOWN;
  if (!clean) return dml_service_fail(e, DML_SERVICE_TRANSPORT_ERROR, DML_OK, 0, "cas.admin", "transport did not close cleanly");
  dml_service_error_clear(e); return DML_SERVICE_OK;
}
dml_service_code dml_cas_admin_recheck(dml_cas_admin *p, const dml_cas_snapshot *latest, dml_service_error *e) {
  if (alias(p, e, sizeof(*e)) || dml_cas_snapshot_alias(latest, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !latest || !p->info.closed || !p->rejected || p->info.unknown || p->rechecked ||
      (p->kind != DML_CAS_ADMIN_PRUNE_RECEIPT && p->kind != DML_CAS_ADMIN_DELETE_REF))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "clean rejected exact plan and one latest snapshot required");
  p->busy = true; p->rechecked = true;
  dml_buffer etag = {0}, target = {0}, actual = {0}; yyjson_doc *state = NULL;
  dml_service_code c = dml_cas_snapshot_etag(latest, &etag, e);
  if (!c && p->etag.len && !etag.len) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "initialized metadata disappeared");
  if (!c) c = dml_cas_snapshot_target(latest, &target, e);
  if (!c && !same(span(&p->target), span(&target))) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "latest target differs");
  if (!c) c = snapshot_doc(latest, &state, e);
  if (!c && p->kind == DML_CAS_ADMIN_PRUNE_RECEIPT) {
    yyjson_val *receipt = receipt_at(state, span(&p->name));
    if (!receipt) c = fail(e, DML_SERVICE_NOT_FOUND, "receipt absent in conflicting metadata");
    if (!c) c = canonical_value(receipt, &actual, e);
    if (!c && !same(span(&actual), span(&p->guard))) c = stale(e, "receipt differs in conflicting metadata");
  } else if (!c) {
    const char *ns = p->ref_kind == DML_REF_TAG ? "tags" : "heads";
    yyjson_val *pointer = yyjson_obj_getn(yyjson_obj_get(yyjson_doc_get_root(state), ns), (const char *)p->name.data, p->name.len);
    uint8_t id[16] = {0};
    if (!pointer) c = fail(e, DML_SERVICE_NOT_FOUND, "ref absent in conflicting metadata");
    if (!c) unhex(string(yyjson_obj_get(pointer, "root")), id, 16);
    if (!c && memcmp(id, p->expected.bytes, 16)) c = stale(e, "ref differs in conflicting metadata");
  }
  dml_buffer_free(&etag); dml_buffer_free(&target); dml_buffer_free(&actual); yyjson_doc_free(state);
  p->busy = false;
  return c ? c : fail(e, DML_SERVICE_CONFLICT, "exact guard unchanged after original CAS conflict");
}
dml_service_code dml_cas_admin_inspect(const dml_cas_admin *p, dml_cas_admin_info *out, dml_service_error *e) {
  if (alias(p, out, sizeof(*out)) || alias(p, e, sizeof(*e)) || overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!p || p->busy || !out || !zero(out, sizeof(*out))) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "plan and empty output required");
  *out = p->info; dml_service_error_clear(e); return DML_SERVICE_OK;
}

#include <stdlib.h>
#include <string.h>

#include "dml/operation.h"
#include "dml/repo.h"
#include "service_internal.h"
#include "repo_internal.h"
#include "sha256.h"

/* Separate private parser instance; no vendor symbols enter the public ABI. */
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

#ifdef DML_OPERATION_TEST_ALLOCATOR
extern void *dml_operation_test_malloc(size_t);
extern void *dml_operation_test_realloc(void *, size_t);
#define op_malloc dml_operation_test_malloc
#define op_realloc dml_operation_test_realloc
#else
#define op_malloc malloc
#define op_realloc realloc
#endif

static void *op_alloc(void *ctx, size_t n) { (void)ctx; return op_malloc(n); }
static void *op_resize(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx; (void)old; return op_realloc(p, n);
}
static void op_free(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator = {op_alloc, op_resize, op_free, NULL};

typedef struct {
  yyjson_mut_doc *doc;
  dml_service_code code;
  dml_service_error *error;
} operation;

static dml_service_code fail(dml_service_error *e, dml_service_code code) {
  return dml_service_fail(e, code,
      code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY : DML_OK,
      0, "operation", code == DML_SERVICE_RESOURCE_ERROR ? "operation allocation" :
      code == DML_SERVICE_INVALID_BOUNDS ? "operation bounds" :
      code == DML_SERVICE_UNSUPPORTED_PROFILE ? "unsupported operation profile/version" :
      "invalid operation document");
}
static bool overlaps(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y-x < an : x-y < bn;
}
static bool text(yyjson_val *v) {
  return yyjson_is_str(v) && !memchr(yyjson_get_str(v), 0, yyjson_get_len(v));
}
static bool equals(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) &&
      !memcmp(yyjson_get_str(v), s, strlen(s));
}
static bool fields(yyjson_val *v, const char *const *keys, size_t n) {
  if (!yyjson_is_obj(v) || yyjson_obj_size(v) != n) return false;
  for (size_t i = 0; i < n; i++) if (!yyjson_obj_get(v, keys[i])) return false;
  return true;
}
#define FIELDS(v, ...) fields((v), (const char *const[]){__VA_ARGS__}, sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *))
static bool hex(yyjson_val *v, size_t n) {
  if (!yyjson_is_str(v) || yyjson_get_len(v) != n) return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < n; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  return true;
}
static bool host_identity(yyjson_val *v, bool native_only) {
  if (!native_only && hex(v, 64)) return true;
  if (!yyjson_is_str(v)) return false;
  const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v), prefix;
  if (n == 70 && !memcmp(s, "posix:", 6)) prefix = 6;
  else if (n == 72 && !memcmp(s, "windows:", 8)) prefix = 8;
  else return false;
  for (size_t i = prefix; i < n; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  return true;
}
static bool name(yyjson_val *v) {
  return text(v) && dml_name_validate((dml_bytes){(const uint8_t *)yyjson_get_str(v), yyjson_get_len(v)}, NULL) == DML_OK;
}
static bool absolute(yyjson_val *v) {
  if (!text(v) || !yyjson_get_len(v)) return false;
  const char *s = yyjson_get_str(v);
#ifdef _WIN32
  size_t n = yyjson_get_len(v);
  return (n >= 3 && ((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')) &&
      s[1] == ':' && (s[2] == '/' || s[2] == '\\')) || (n >= 3 && s[0] == '\\' && s[1] == '\\');
#else
  return s[0] == '/';
#endif
}
static bool uint64_value(yyjson_val *v, uint64_t *out) {
  if (!yyjson_is_raw(v)) return false;
  const char *s = yyjson_get_raw(v); size_t n = yyjson_get_len(v);
  if (!n) return false;
  uint64_t value = 0;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9' || value > (UINT64_MAX - (unsigned)(s[i]-'0')) / 10) return false;
    value = value * 10 + (unsigned)(s[i]-'0');
  }
  if (out) *out = value;
  return true;
}
static bool version(operation *op, yyjson_val *v, const char *profile) {
  uint64_t value;
  if (!equals(yyjson_obj_get(v, "profile"), profile) ||
      !uint64_value(yyjson_obj_get(v, "version"), &value) || value != 1) {
    op->code = DML_SERVICE_UNSUPPORTED_PROFILE; return false;
  }
  return true;
}
static int string_compare(yyjson_val *a, yyjson_val *b) {
  size_t an = yyjson_get_len(a), bn = yyjson_get_len(b), n = an < bn ? an : bn;
  int c = memcmp(yyjson_get_str(a), yyjson_get_str(b), n);
  return c ? c : (an > bn) - (an < bn);
}
static int values_compare(const void *a, const void *b) {
  return string_compare(*(yyjson_val *const *)a, *(yyjson_val *const *)b);
}
static int row_compare(const void *a, const void *b) {
  yyjson_val *x = *(yyjson_val *const *)a, *y = *(yyjson_val *const *)b;
  int c = string_compare(yyjson_obj_get(x, "kind"), yyjson_obj_get(y, "kind"));
  return c ? c : string_compare(yyjson_obj_get(x, "name"), yyjson_obj_get(y, "name"));
}
static int pointer_compare(const void *a, const void *b) {
  yyjson_val *x = *(yyjson_val *const *)a, *y = *(yyjson_val *const *)b;
  int c = string_compare(yyjson_obj_get(x, "ref_kind"), yyjson_obj_get(y, "ref_kind"));
  return c ? c : string_compare(yyjson_obj_get(x, "root"), yyjson_obj_get(y, "root"));
}
static bool same(yyjson_val *a, yyjson_val *b) {
  if (yyjson_is_null(a) && yyjson_is_null(b)) return true;
  return yyjson_is_str(a) && yyjson_is_str(b) && !string_compare(a, b);
}
static bool put(operation *op, yyjson_mut_val *object, const char *key, yyjson_mut_val *value) {
  yyjson_mut_val *k = yyjson_mut_str(op->doc, key);
  if (!k || !value || !yyjson_mut_obj_put(object, k, value)) {
    op->code = DML_SERVICE_RESOURCE_ERROR; return false;
  }
  return true;
}
static bool put_array(operation *op, yyjson_mut_val *object, const char *key, yyjson_val **rows, size_t count) {
  yyjson_mut_val *array = yyjson_mut_arr(op->doc);
  if (!array) { op->code = DML_SERVICE_RESOURCE_ERROR; return false; }
  for (size_t i = 0; i < count; i++) {
    yyjson_mut_val *copy = yyjson_val_mut_copy(op->doc, rows[i]);
    if (!copy || !yyjson_mut_arr_append(array, copy)) { op->code = DML_SERVICE_RESOURCE_ERROR; return false; }
  }
  return put(op, object, key, array);
}

/* Validate target through M17, excluding the explicit backend selector. */
static bool target(operation *op, yyjson_val *v, bool selector, dml_buffer *canonical) {
  if (!yyjson_is_obj(v)) return false;
  yyjson_val *backend = yyjson_obj_get(v, "backend");
  if (!name(backend)) return false;
  yyjson_val *body = selector ? v : yyjson_obj_get(v, "target");
  if (!yyjson_is_obj(body) || (!selector && !FIELDS(v, "backend", "target"))) return false;
  yyjson_mut_val *copy = yyjson_val_mut_copy(op->doc, body);
  if (!copy) { op->code = DML_SERVICE_RESOURCE_ERROR; return false; }
  if (selector) yyjson_mut_obj_remove_key(copy, "backend");
  size_t size; yyjson_write_err error;
  char *bytes = yyjson_mut_val_write_opts(copy, 0, &allocator, &size, &error);
  if (!bytes) { op->code = DML_SERVICE_RESOURCE_ERROR; return false; }
  dml_bytes b = {(const uint8_t *)yyjson_get_str(backend), yyjson_get_len(backend)};
  op->code = dml_structured_target(b, (dml_bytes){(uint8_t *)bytes, size}, false, canonical, op->error);
  free(bytes);
  return op->code == DML_SERVICE_OK;
}
static bool identifier(yyjson_val *v, dml_object_id *id, const dml_object_id **out) {
  if (yyjson_is_null(v)) { *out = NULL; return true; }
  if (!hex(v, 32)) return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < 16; i++) {
    unsigned a = s[i*2] <= '9' ? s[i*2]-'0' : s[i*2]-'a'+10;
    unsigned b = s[i*2+1] <= '9' ? s[i*2+1]-'0' : s[i*2+1]-'a'+10;
    id->bytes[i] = (uint8_t)(a*16+b);
  }
  *out = id; return true;
}
static bool intent(operation *op, yyjson_val *v, yyjson_mut_val *result) {
  if (!FIELDS(v, "profile", "version", "action", "target", "operation_id", "updates", "roots", "pointers", "stream_sha256", "manifest_sha256", "local") ||
      !version(op, v, "dml-sync-operation-v1")) return false;
  bool push = equals(yyjson_obj_get(v, "action"), "push");
  yyjson_val *stream = yyjson_obj_get(v, "stream_sha256"),
      *manifest = yyjson_obj_get(v, "manifest_sha256");
  bool packed = yyjson_is_null(stream) && yyjson_is_null(manifest);
  if ((!push && !equals(yyjson_obj_get(v, "action"), "fetch")) || !name(yyjson_obj_get(v, "operation_id")) ||
      (!packed && (!hex(stream, 64) || !hex(manifest, 64)))) return false;
  dml_buffer target_bytes = {0};
  if (!target(op, yyjson_obj_get(v, "target"), true, &target_bytes)) return false;
  dml_buffer_free(&target_bytes);
  yyjson_val *updates = yyjson_obj_get(v, "updates");
  size_t count = yyjson_arr_size(updates);
  if (count > DML_REF_BATCH_MAX) { op->code = DML_SERVICE_INVALID_BOUNDS; return false; }
  if (!yyjson_is_arr(updates) || !count) return false;
  yyjson_val *rows[DML_REF_BATCH_MAX], *roots[DML_REF_BATCH_MAX], *pointers[DML_REF_BATCH_MAX];
  size_t root_count = 0, pointer_count = 0;
  dml_ref_update descriptors[DML_REF_BATCH_MAX];
  dml_object_id expected[DML_REF_BATCH_MAX], ids[DML_REF_BATCH_MAX];
  for (size_t i = 0; i < count; i++) {
    yyjson_val *row = yyjson_arr_get(updates, i); rows[i] = row;
    if (!FIELDS(row, "kind", "name", "op", "expected", "target") || !name(yyjson_obj_get(row, "name"))) return false;
    dml_ref_update *u = &descriptors[i];
    yyjson_val *kind = yyjson_obj_get(row, "kind"), *action = yyjson_obj_get(row, "op");
    if (!equals(kind, "head") && !equals(kind, "tag")) return false;
    u->kind = equals(kind, "head") ? DML_REF_HEAD : DML_REF_TAG;
    u->name = (dml_bytes){(const uint8_t *)yyjson_get_str(yyjson_obj_get(row, "name")), yyjson_get_len(yyjson_obj_get(row, "name"))};
    if (equals(action, "put")) u->op = DML_REF_PUT;
    else if (equals(action, "force_put")) u->op = DML_REF_FORCE_PUT;
    else if (equals(action, "delete")) u->op = DML_REF_DELETE;
    else return false;
    if (!identifier(yyjson_obj_get(row, "expected"), &expected[i], &u->expected) ||
        !identifier(yyjson_obj_get(row, "target"), &ids[i], &u->target) ||
        (!push && (u->op != DML_REF_PUT || !u->target))) return false;
    if (u->target) roots[root_count++] = yyjson_obj_get(row, "target");
  }
  if (dml_ref_updates_validate(descriptors, count, push, NULL) != DML_OK) return false;
  qsort(rows, count, sizeof(*rows), row_compare);
  qsort(roots, root_count, sizeof(*roots), values_compare);
  size_t unique = 0;
  for (size_t i = 0; i < root_count; i++) if (!unique || string_compare(roots[unique-1], roots[i])) roots[unique++] = roots[i];
  root_count = unique;
  yyjson_val *given_roots = yyjson_obj_get(v, "roots"), *sorted_roots[DML_REF_BATCH_MAX];
  if (!yyjson_is_arr(given_roots) || yyjson_arr_size(given_roots) != root_count) return false;
  for (size_t i = 0; i < root_count; i++) {
    sorted_roots[i] = yyjson_arr_get(given_roots, i);
    if (!hex(sorted_roots[i], 32)) return false;
  }
  qsort(sorted_roots, root_count, sizeof(*sorted_roots), values_compare);
  for (size_t i = 0; i < root_count; i++) if (!same(roots[i], sorted_roots[i])) return false;
  yyjson_val *given_pointers = yyjson_obj_get(v, "pointers");
  if (!yyjson_is_arr(given_pointers) || yyjson_arr_size(given_pointers) > count ||
      (packed && yyjson_arr_size(given_pointers))) return false;
  pointer_count = yyjson_arr_size(given_pointers);
  for (size_t i = 0; i < pointer_count; i++) {
    yyjson_val *p = pointers[i] = yyjson_arr_get(given_pointers, i);
    if (!FIELDS(p, "ref_kind", "root", "stream_sha256", "manifest_sha256") ||
        (!equals(yyjson_obj_get(p, "ref_kind"), "head") && !equals(yyjson_obj_get(p, "ref_kind"), "tag")) ||
        !hex(yyjson_obj_get(p, "root"), 32) || !hex(yyjson_obj_get(p, "stream_sha256"), 64) ||
        !hex(yyjson_obj_get(p, "manifest_sha256"), 64)) return false;
  }
  qsort(pointers, pointer_count, sizeof(*pointers), pointer_compare);
  for (size_t i = 0; i < pointer_count; i++) {
    if (i && !pointer_compare(&pointers[i-1], &pointers[i])) return false;
    bool found = false;
    for (size_t j = 0; j < count; j++) if (same(yyjson_obj_get(pointers[i], "ref_kind"), yyjson_obj_get(rows[j], "kind")) &&
        same(yyjson_obj_get(pointers[i], "root"), yyjson_obj_get(rows[j], "target"))) found = true;
    if (!found) return false;
    yyjson_val *root = yyjson_obj_get(pointers[i], "root");
    for (size_t j = 0; j < i; j++) if (same(root, yyjson_obj_get(pointers[j], "root")) &&
        (!same(yyjson_obj_get(pointers[i], "stream_sha256"), yyjson_obj_get(pointers[j], "stream_sha256")) ||
         !same(yyjson_obj_get(pointers[i], "manifest_sha256"), yyjson_obj_get(pointers[j], "manifest_sha256")))) return false;
    if (root_count == 1 &&
        (!same(yyjson_obj_get(pointers[i], "stream_sha256"), yyjson_obj_get(v, "stream_sha256")) ||
         !same(yyjson_obj_get(pointers[i], "manifest_sha256"), yyjson_obj_get(v, "manifest_sha256")))) return false;
  }
  for (size_t j = 0; !packed && j < count; j++) {
    if (yyjson_is_null(yyjson_obj_get(rows[j], "target"))) continue;
    bool found = false;
    for (size_t i = 0; i < pointer_count; i++) if (same(yyjson_obj_get(pointers[i], "ref_kind"), yyjson_obj_get(rows[j], "kind")) &&
        same(yyjson_obj_get(pointers[i], "root"), yyjson_obj_get(rows[j], "target"))) found = true;
    if (!found) return false;
  }
  if (!put_array(op, result, "updates", rows, count) || !put_array(op, result, "roots", roots, root_count) ||
      !put_array(op, result, "pointers", pointers, pointer_count)) return false;
  yyjson_val *local = yyjson_obj_get(v, "local");
  if (yyjson_is_null(local)) return push;
  if (!FIELDS(local, "repository", "repository_identity", "remote_name", "definition", "tracking_expected", "owned_directory") ||
      !absolute(yyjson_obj_get(local, "repository")) || !host_identity(yyjson_obj_get(local, "repository_identity"), true)) return false;
  yyjson_val *remote = yyjson_obj_get(local, "remote_name"), *definition = yyjson_obj_get(local, "definition");
  if (!push && !name(remote)) return false;
  if (yyjson_is_null(remote)) { if (!yyjson_is_null(definition)) return false; }
  else if (!name(remote)) return false;
  if (!yyjson_is_null(definition)) {
    dml_buffer actual = {0}, wanted = {0};
    if (!target(op, definition, false, &actual)) return false;
    if (!target(op, yyjson_obj_get(v, "target"), true, &wanted)) { dml_buffer_free(&actual); return false; }
    bool equal = same(yyjson_obj_get(definition, "backend"), yyjson_obj_get(yyjson_obj_get(v, "target"), "backend")) &&
        actual.len == wanted.len && !memcmp(actual.data, wanted.data, actual.len);
    dml_buffer_free(&actual); dml_buffer_free(&wanted);
    if (!equal) return false;
  }
  yyjson_val *guards = yyjson_obj_get(local, "tracking_expected"), *sorted_guards[DML_REF_BATCH_MAX];
  if (!yyjson_is_arr(guards) || yyjson_arr_size(guards) != count) return false;
  for (size_t i = 0; i < count; i++) {
    yyjson_val *guard = sorted_guards[i] = yyjson_arr_get(guards, i);
    if (!FIELDS(guard, "kind", "name", "expected") || !name(yyjson_obj_get(guard, "name")) ||
        (!equals(yyjson_obj_get(guard, "kind"), "head") && !equals(yyjson_obj_get(guard, "kind"), "tag")) ||
        (!yyjson_is_null(yyjson_obj_get(guard, "expected")) && !hex(yyjson_obj_get(guard, "expected"), 32))) return false;
  }
  qsort(sorted_guards, count, sizeof(*sorted_guards), row_compare);
  for (size_t i = 0; i < count; i++) {
    if (row_compare(&rows[i], &sorted_guards[i])) return false;
    if ((!push || equals(yyjson_obj_get(rows[i], "kind"), "head") || equals(yyjson_obj_get(rows[i], "op"), "delete")) &&
        !same(yyjson_obj_get(rows[i], "expected"), yyjson_obj_get(sorted_guards[i], "expected"))) return false;
  }
  yyjson_val *owned = yyjson_obj_get(local, "owned_directory");
  if (!yyjson_is_null(owned) && (!FIELDS(owned, "path", "identity") || !absolute(yyjson_obj_get(owned, "path")) ||
      !host_identity(yyjson_obj_get(owned, "identity"), true))) return false;
  return put_array(op, yyjson_mut_obj_get(result, "local"), "tracking_expected", sorted_guards, count);
}

static bool document(operation *op, dml_operation_document kind, yyjson_val *v, yyjson_mut_val *result) {
  if (kind == DML_OPERATION_INTENT) return intent(op, v, result);
  if (kind == DML_OPERATION_RECEIPT) {
    if (!FIELDS(v, "intent", "created_at") || !uint64_value(yyjson_obj_get(v, "created_at"), NULL)) return false;
    yyjson_val *value = yyjson_obj_get(v, "intent");
    return equals(yyjson_obj_get(value, "action"), "push") && yyjson_is_null(yyjson_obj_get(value, "local")) &&
        intent(op, value, yyjson_mut_obj_get(result, "intent"));
  }
  if (!hex(yyjson_obj_get(v, "intent_sha256"), 64)) return false;
  if (kind == DML_OPERATION_SEAL)
    return FIELDS(v, "profile", "version", "intent_sha256") && version(op, v, "dml-operation-seal-v1");
  if (kind == DML_OPERATION_BINDING)
    return FIELDS(v, "profile", "version", "intent_sha256", "receiver_identity", "destination_identity") &&
        version(op, v, "dml-operation-binding-v1") && host_identity(yyjson_obj_get(v, "receiver_identity"), false) &&
        (yyjson_is_null(yyjson_obj_get(v, "destination_identity")) || host_identity(yyjson_obj_get(v, "destination_identity"), true));
  if (kind == DML_OPERATION_STATE) {
    yyjson_val *stage = yyjson_obj_get(v, "stage");
    return FIELDS(v, "profile", "version", "intent_sha256", "stage") && version(op, v, "dml-operation-state-v1") &&
        (equals(stage, "attempt") || equals(stage, "acknowledged") || equals(stage, "completed") ||
         equals(stage, "pre_mutation_failed") || equals(stage, "paused") || equals(stage, "outcome_unknown"));
  }
  return false;
}

dml_service_code dml_operation_canonicalize(dml_operation_document kind, dml_bytes input,
    bool require_canonical, dml_buffer *out, dml_service_error *error) {
  if (overlaps(input.data, input.len, out, sizeof(*out)) || overlaps(input.data, input.len, error, sizeof(*error)) ||
      overlaps(out, sizeof(*out), error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (kind < DML_OPERATION_INTENT || kind > DML_OPERATION_RECEIPT || !out ||
      out->data || out->len || !input.data || !input.len) return fail(error, DML_SERVICE_INVALID_ARGUMENT);
  size_t maximum = kind == DML_OPERATION_INTENT || kind == DML_OPERATION_RECEIPT ?
      DML_OPERATION_MAX_SIZE : DML_OPERATION_MARKER_MAX_SIZE;
  dml_buffer canonical = {0};
  dml_structured_options options = {maximum, maximum, false};
  dml_service_code code = dml_structured_canonicalize(input, &options, &canonical, error);
  if (code != DML_SERVICE_OK) return code;
  yyjson_read_err parse_error;
  yyjson_doc *parsed = yyjson_read_opts((char *)canonical.data, canonical.len, YYJSON_READ_NUMBER_AS_RAW, &allocator, &parse_error);
  if (!parsed) { dml_buffer_free(&canonical); return fail(error, DML_SERVICE_RESOURCE_ERROR); }
  operation op = {.doc = yyjson_mut_doc_new(&allocator), .error = error};
  yyjson_val *root = yyjson_doc_get_root(parsed);
  yyjson_mut_val *result = op.doc ? yyjson_val_mut_copy(op.doc, root) : NULL;
  if (!result) op.code = DML_SERVICE_RESOURCE_ERROR;
  else if (!document(&op, kind, root, result) && !op.code) op.code = DML_SERVICE_INVALID_ARGUMENT;
  char *bytes = NULL; size_t length = 0;
  if (!op.code) {
    yyjson_write_err write_error;
    bytes = yyjson_mut_val_write_opts(result, 0, &allocator, &length, &write_error);
    if (!bytes) op.code = DML_SERVICE_RESOURCE_ERROR;
  }
  dml_buffer normalized = {0};
  if (!op.code) op.code = dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes, length}, &options, &normalized, error);
  free(bytes); yyjson_mut_doc_free(op.doc); yyjson_doc_free(parsed); dml_buffer_free(&canonical);
  if (!op.code && require_canonical && (normalized.len != input.len || memcmp(normalized.data, input.data, input.len)))
    op.code = DML_SERVICE_INVALID_ARGUMENT;
  if (op.code) { dml_buffer_free(&normalized); return fail(error, op.code); }
  *out = normalized; dml_service_error_clear(error); return DML_SERVICE_OK;
}

dml_service_code dml_operation_digest(dml_bytes input, uint8_t digest[32], dml_service_error *error) {
  if (overlaps(input.data, input.len, digest, 32) || overlaps(input.data, input.len, error, sizeof(*error)) ||
      overlaps(digest, 32, error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!digest) return fail(error, DML_SERVICE_INVALID_ARGUMENT);
  dml_buffer normalized = {0};
  dml_service_code code = dml_operation_canonicalize(DML_OPERATION_INTENT, input, false, &normalized, error);
  if (code != DML_SERVICE_OK) return code;
  uint8_t result[32]; dml_sha256(normalized.data, normalized.len, result);
  dml_buffer_free(&normalized); memcpy(digest, result, sizeof(result));
  dml_service_error_clear(error); return DML_SERVICE_OK;
}

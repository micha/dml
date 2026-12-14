#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/operation.h"
#include "fs_identity.h"
#include "service_internal.h"
#include "sha256.h"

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
#ifdef DML_OPERATION_STATE_TEST
extern void *dml_operation_state_test_malloc(size_t);
#define state_malloc dml_operation_state_test_malloc
#else
#define state_malloc malloc
#endif
static void *allocate(void *ctx, size_t n) { (void)ctx; return state_malloc(n); }
static void *resize(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx;
  void *q = state_malloc(n);
  if (q) { if (p) memcpy(q, p, old < n ? old : n); free(p); }
  return q;
}
static void release(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator = {allocate, resize, release, NULL};

struct dml_operation_handle {
  dml_fs_handle directory;
  dml_buffer intent;
  char digest[65];
  bool push;
};
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data, b->len}; }
static dml_bytes string(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static dml_service_code fail(dml_service_error *e, dml_service_code code, const char *detail) {
  return dml_service_fail(e, code, code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY : DML_OK,
      0, "operation-state", detail);
}
static yyjson_doc *parse(dml_bytes b) {
  yyjson_read_err e;
  return yyjson_read_opts((char *)b.data, b.len, YYJSON_READ_NUMBER_AS_RAW, &allocator, &e);
}
static bool equal(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) && !memcmp(yyjson_get_str(v), s, strlen(s));
}
static void hash(dml_bytes b, char result[65]) {
  uint8_t digest[32]; dml_sha256(b.data, b.len, digest);
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) { result[i*2] = digits[digest[i] >> 4]; result[i*2+1] = digits[digest[i] & 15]; }
  result[64] = 0;
}
static bool empty_info(const dml_operation_info *i) {
  return i && !i->classification && !i->bound && !i->attempted && !i->acknowledged && !i->completed;
}
static bool valid_identity(dml_bytes b, bool native) {
  if (!b.data) return false;
  size_t prefix = 0;
  if (b.len == 70 && !memcmp(b.data, "posix:", 6)) prefix = 6;
  else if (b.len == 72 && !memcmp(b.data, "windows:", 8)) prefix = 8;
  else if (native || b.len != 64) return false;
  for (size_t i = prefix; i < b.len; i++)
    if (!((b.data[i] >= '0' && b.data[i] <= '9') || (b.data[i] >= 'a' && b.data[i] <= 'f'))) return false;
  return true;
}
/* A canonical document with a matching immutable intent digest. */
static dml_service_code document(dml_operation_document kind, dml_bytes bytes,
    const char *digest, const char *stage, yyjson_doc **out, dml_service_error *error) {
  dml_buffer checked = {0};
  dml_service_code code = dml_operation_canonicalize(kind, bytes, true, &checked, error);
  if (code) {
    if (code == DML_SERVICE_RESOURCE_ERROR || code == DML_SERVICE_INVALID_BOUNDS) return code;
    return fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered operation document");
  }
  yyjson_doc *doc = parse(span(&checked)); dml_buffer_free(&checked);
  if (!doc) return fail(error, DML_SERVICE_RESOURCE_ERROR, "state parse allocation");
  yyjson_val *root = yyjson_doc_get_root(doc);
  if (!equal(yyjson_obj_get(root, "intent_sha256"), digest) ||
      (stage && !equal(yyjson_obj_get(root, "stage"), stage))) {
    yyjson_doc_free(doc); return fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered marker identity/stage");
  }
  *out = doc; return DML_SERVICE_OK;
}

dml_service_code dml_operation_classify(dml_bytes intent, const dml_operation_evidence *ev,
    dml_operation_info *out, dml_service_error *error) {
  if (!ev || overlap(intent.data, intent.len, out, sizeof(*out)) ||
      overlap(intent.data, intent.len, error, sizeof(*error)) ||
      overlap(ev, sizeof(*ev), out, sizeof(*out)) || overlap(ev, sizeof(*ev), error, sizeof(*error)) ||
      overlap(out, sizeof(*out), error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  const dml_bytes items[] = {ev->binding, ev->attempt, ev->acknowledged, ev->completed, ev->lifecycle};
  for (size_t i = 0; i < 5; i++) {
    if (overlap(items[i].data, items[i].len, out, sizeof(*out)) ||
        overlap(items[i].data, items[i].len, error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
    if ((!items[i].data && items[i].len) || (items[i].data && !items[i].len))
      return fail(error, DML_SERVICE_INVALID_ARGUMENT, "invalid evidence span");
  }
  if (!empty_info(out)) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "nonempty/null state info output");
  dml_buffer canonical = {0};
  dml_service_code code = dml_operation_canonicalize(DML_OPERATION_INTENT, intent, true, &canonical, error);
  if (code) return code;
  yyjson_doc *intent_doc = parse(span(&canonical));
  if (!intent_doc) { dml_buffer_free(&canonical); return fail(error, DML_SERVICE_RESOURCE_ERROR, "state parse allocation"); }
  char digest[65]; hash(span(&canonical), digest); dml_buffer_free(&canonical);
  yyjson_val *root = yyjson_doc_get_root(intent_doc);
  bool push = equal(yyjson_obj_get(root, "action"), "push");
  dml_operation_info info = {0};
  info.bound = items[0].data != NULL; info.attempted = items[1].data != NULL;
  info.acknowledged = items[2].data != NULL; info.completed = items[3].data != NULL;
  static const char *stages[] = {NULL, "attempt", "acknowledged", "completed", NULL};
  const char *summary = NULL;
  yyjson_doc *documents[5] = {0};
  for (size_t i = 0; !code && i < 5; i++) if (items[i].data)
    code = document(i == 0 ? DML_OPERATION_BINDING : DML_OPERATION_STATE,
        items[i], digest, stages[i], &documents[i], error);
  if (!code && documents[0]) {
    yyjson_val *destination = yyjson_obj_get(yyjson_doc_get_root(documents[0]), "destination_identity");
    yyjson_val *local = yyjson_obj_get(root, "local");
    if (push ? !yyjson_is_null(destination) :
        !yyjson_equals(destination, yyjson_obj_get(local, "repository_identity")))
      code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered destination binding");
  }
  if (!code && documents[4]) summary = yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(documents[4]), "stage"));
  if (!code && ((info.acknowledged && (!push || !info.bound || !info.attempted)) ||
      (info.completed && (!info.bound || !info.attempted || (push && !info.acknowledged))) ||
      (summary && ((!strcmp(summary, "completed") && !info.completed) ||
          (!strcmp(summary, "pre_mutation_failed") && info.acknowledged) ||
          (info.completed && strcmp(summary, "completed")) ||
          (!strcmp(summary, "attempt") || !strcmp(summary, "acknowledged"))))))
    code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "contradictory operation evidence");
  if (!code) {
    info.classification = info.completed ? DML_OPERATION_COMPLETED :
        summary && !strcmp(summary, "outcome_unknown") ? DML_OPERATION_OUTCOME_UNKNOWN :
        info.acknowledged ? DML_OPERATION_ACKNOWLEDGED :
        summary && !strcmp(summary, "pre_mutation_failed") ? DML_OPERATION_PRE_MUTATION_FAILED :
        summary ? DML_OPERATION_PAUSED : info.attempted ? DML_OPERATION_OUTCOME_UNKNOWN : DML_OPERATION_PAUSED;
    *out = info; dml_service_error_clear(error);
  }
  for (size_t i = 0; i < 5; i++) yyjson_doc_free(documents[i]);
  yyjson_doc_free(intent_doc); return code;
}

static bool alias_handle(const dml_operation_handle *h, const void *p, size_t n) {
  return h && (overlap(h, sizeof(*h), p, n) || overlap(h->intent.data, h->intent.len, p, n) ||
      (h->directory.path && overlap(h->directory.path, strlen(h->directory.path) + 1, p, n)));
}
dml_service_code dml_operation_path_identity(const char *path, bool repository,
    dml_buffer *out, dml_service_error *error) {
  if (overlap(out, sizeof(*out), error, sizeof(*error)) ||
      (path && (overlap(path, strlen(path)+1, out, sizeof(*out)) ||
                overlap(path, strlen(path)+1, error, sizeof(*error))))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || out->data || out->len) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "nonempty/null identity output");
  dml_fs_handle h; dml_fs_init(&h);
  dml_service_code code = dml_fs_open(path, repository, &h, error);
  if (!code) {
    size_t n = strlen(h.identity); uint8_t *p = state_malloc(n);
    if (!p) code = fail(error, DML_SERVICE_RESOURCE_ERROR, "identity output allocation");
    else { memcpy(p, h.identity, n); *out = (dml_buffer){p, n}; }
  }
  dml_fs_close(&h); return code;
}
static dml_service_code local_identity(dml_operation_handle *h, bool allow_missing, dml_service_error *error) {
  yyjson_doc *doc = parse(span(&h->intent));
  if (!doc) return fail(error, DML_SERVICE_RESOURCE_ERROR, "state parse allocation");
  yyjson_val *root = yyjson_doc_get_root(doc), *local = yyjson_obj_get(root, "local");
  dml_service_code code = DML_SERVICE_OK;
  if (!yyjson_is_null(local)) {
    bool deferred_source = allow_missing && h->push &&
        yyjson_is_null(yyjson_obj_get(root, "stream_sha256")) &&
        yyjson_is_null(yyjson_obj_get(root, "manifest_sha256"));
    /* A packed push's source is attached only after receipt absence. Even an
     * unreadable/replaced source cannot block exact read-only history. */
    if (!deferred_source) {
      dml_fs_handle repo; dml_fs_init(&repo);
      code = dml_fs_open(yyjson_get_str(yyjson_obj_get(local, "repository")), true, &repo, error);
      if (allow_missing && code == DML_SERVICE_NOT_FOUND) { code = DML_SERVICE_OK; dml_service_error_clear(error); }
      else if (!code && !equal(yyjson_obj_get(local, "repository_identity"), repo.identity))
        code = fail(error, DML_SERVICE_CONFLICT, "copied/replaced local repository");
      dml_fs_close(&repo);
    }
    yyjson_val *owned = yyjson_obj_get(local, "owned_directory");
    if (!code && !yyjson_is_null(owned) &&
        (!equal(yyjson_obj_get(owned, "path"), h->directory.path) ||
         !equal(yyjson_obj_get(owned, "identity"), h->directory.identity)))
      code = fail(error, DML_SERVICE_CONFLICT, "copied/replaced owned state directory");
  }
  yyjson_doc_free(doc); return code;
}
static void identity_document(const dml_operation_handle *h, char out[256]) {
  snprintf(out, 256, "{\"identity\":\"%s\",\"profile\":\"dml-operation-directory-v1\",\"version\":1}", h->directory.identity);
}
static void marker(const dml_operation_handle *h, const char *stage, char out[256]) {
  snprintf(out, 256, "{\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-state-v1\",\"stage\":\"%s\",\"version\":1}", h->digest, stage);
}
static dml_service_code canonical_file(dml_operation_handle *h, const char *name,
    dml_operation_document kind, dml_buffer *out, dml_service_error *error) {
  dml_buffer raw = {0};
  dml_service_code code = dml_fs_read(&h->directory, name,
      kind == DML_OPERATION_INTENT ? DML_OPERATION_MAX_SIZE : DML_OPERATION_MARKER_MAX_SIZE,
      false, &raw, error);
  if (code == DML_SERVICE_NOT_FOUND) return fail(error, DML_SERVICE_INTEGRITY_ERROR, "incomplete saved operation");
  if (!code) code = dml_operation_canonicalize(kind, span(&raw), true, out, error);
  dml_buffer_free(&raw);
  if (code && code != DML_SERVICE_RESOURCE_ERROR && code != DML_SERVICE_PERMISSION_DENIED && code != DML_SERVICE_INVALID_BOUNDS &&
      !(kind == DML_OPERATION_INTENT && code == DML_SERVICE_UNSUPPORTED_PROFILE))
    return fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered saved operation");
  return code;
}
static dml_service_code inspect(dml_operation_handle *h, dml_operation_info *out, dml_service_error *error) {
  dml_service_code code = dml_fs_attached(&h->directory, error);
  dml_buffer id = {0}, intent = {0}, seal = {0}, legacy = {0}, docs[5] = {{0}};
  char expected[256]; identity_document(h, expected);
  if (!code) code = dml_fs_read(&h->directory, "identity.json", DML_OPERATION_MARKER_MAX_SIZE, false, &id, error);
  if (code == DML_SERVICE_NOT_FOUND) code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "incomplete directory identity");
  if (!code && (id.len != strlen(expected) || memcmp(id.data, expected, id.len))) {
    dml_buffer normalized = {0};
    dml_structured_options options = {DML_OPERATION_MARKER_MAX_SIZE, DML_OPERATION_MARKER_MAX_SIZE, true};
    code = dml_structured_canonicalize(span(&id), &options, &normalized, error);
    yyjson_doc *identity = code ? NULL : parse(span(&normalized));
    if (!code && !identity) code = fail(error, DML_SERVICE_RESOURCE_ERROR, "directory identity parse allocation");
    if (!code) {
      yyjson_val *root = yyjson_doc_get_root(identity), *value = yyjson_obj_get(root, "identity"), *v = yyjson_obj_get(root, "version");
      bool shape = yyjson_is_obj(root) && yyjson_obj_size(root) == 3 &&
          equal(yyjson_obj_get(root, "profile"), "dml-operation-directory-v1") &&
          yyjson_is_raw(v) && yyjson_get_len(v) == 1 && yyjson_get_raw(v)[0] == '1' &&
          yyjson_is_str(value) && valid_identity((dml_bytes){(const uint8_t *)yyjson_get_str(value), yyjson_get_len(value)}, true);
      code = fail(error, shape ? DML_SERVICE_CONFLICT : DML_SERVICE_INTEGRITY_ERROR,
          shape ? "copied/replaced directory identity" : "altered directory identity document");
    } else if (code != DML_SERVICE_RESOURCE_ERROR && code != DML_SERVICE_INVALID_BOUNDS)
      code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered directory identity document");
    yyjson_doc_free(identity); dml_buffer_free(&normalized);
  }
  const char *old[] = {"porcelain.json", "porcelain-seal.json"};
  for (size_t i = 0; !code && i < 2; i++) {
    code = dml_fs_read(&h->directory, old[i], 0, true, &legacy, error);
    if (!code && legacy.data) code = fail(error, DML_SERVICE_UNSUPPORTED_PROFILE, "unsupported porcelain state");
  }
  if (!code) code = canonical_file(h, "intent.json", DML_OPERATION_INTENT, &intent, error);
  if (!code && (intent.len != h->intent.len || memcmp(intent.data, h->intent.data, intent.len)))
    code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered original intent/guards");
  if (!code) code = canonical_file(h, "seal.json", DML_OPERATION_SEAL, &seal, error);
  yyjson_doc *parsed_seal = NULL;
  if (!code) code = document(DML_OPERATION_SEAL, span(&seal), h->digest, NULL, &parsed_seal, error);
  static const char *names[] = {"binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"};
  for (size_t i = 0; !code && i < 5; i++)
    code = dml_fs_read(&h->directory, names[i], DML_OPERATION_MARKER_MAX_SIZE, true, &docs[i], error);
  dml_operation_evidence ev = {span(&docs[0]), span(&docs[1]), span(&docs[2]), span(&docs[3]), span(&docs[4])};
  if (!code) code = dml_operation_classify(span(&intent), &ev, out, error);
  /* Invalid spans from API callers are argument errors; here they originate
   * from persisted empty evidence files and are storage-integrity failures. */
  if (code == DML_SERVICE_INVALID_ARGUMENT)
    code = fail(error, DML_SERVICE_INTEGRITY_ERROR, "altered/empty operation evidence");
  if (!code) code = local_identity(h, true, error);
  if (!code) code = dml_fs_attached(&h->directory, error);
  /* Never publish a partial info result on an identity failure. */
  if (code) memset(out, 0, sizeof(*out));
  yyjson_doc_free(parsed_seal); dml_buffer_free(&id); dml_buffer_free(&intent);
  dml_buffer_free(&seal); dml_buffer_free(&legacy);
  for (size_t i = 0; i < 5; i++) dml_buffer_free(&docs[i]);
  return code;
}
static dml_service_code new_handle(const char *path, dml_operation_handle **out, dml_service_error *error) {
  dml_operation_handle *h = state_malloc(sizeof(*h));
  if (!h) return fail(error, DML_SERVICE_RESOURCE_ERROR, "state handle allocation");
  memset(h, 0, sizeof(*h)); dml_fs_init(&h->directory);
  dml_service_code code = dml_fs_open(path, false, &h->directory, error);
  if (code) { dml_operation_destroy(h); return code; }
  *out = h; return DML_SERVICE_OK;
}
static dml_service_code setup(dml_operation_handle *h, dml_service_error *error) {
  hash(span(&h->intent), h->digest);
  yyjson_doc *doc = parse(span(&h->intent));
  if (!doc) return fail(error, DML_SERVICE_RESOURCE_ERROR, "state parse allocation");
  h->push = equal(yyjson_obj_get(yyjson_doc_get_root(doc), "action"), "push");
  yyjson_doc_free(doc); return DML_SERVICE_OK;
}
static bool output_alias(const char *path, dml_operation_handle **out, dml_service_error *error) {
  return overlap(out, sizeof(*out), error, sizeof(*error)) ||
      (path && (overlap(path, strlen(path)+1, out, sizeof(*out)) || overlap(path, strlen(path)+1, error, sizeof(*error))));
}
dml_service_code dml_operation_create(const char *path, dml_bytes input,
    dml_operation_handle **out, dml_service_error *error) {
  if (output_alias(path, out, error) || overlap(input.data, input.len, out, sizeof(*out)) ||
      overlap(input.data, input.len, error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "nonempty/null state output");
  dml_buffer intent = {0};
  dml_service_code code = dml_operation_canonicalize(DML_OPERATION_INTENT, input, false, &intent, error);
  if (code) return code;
  dml_operation_handle *h = NULL;
  code = new_handle(path, &h, error);
  if (!code) { h->intent = intent; memset(&intent, 0, sizeof(intent)); code = setup(h, error); }
  if (!code) code = local_identity(h, false, error);
  static const char *names[] = {"identity.json", "intent.json", "seal.json", "binding.json", "attempt.json",
      "acknowledged.json", "completed.json", "lifecycle.json", "porcelain.json", "porcelain-seal.json"};
  for (size_t i = 0; !code && i < sizeof(names)/sizeof(*names); i++) {
    dml_buffer existing = {0};
    code = dml_fs_read(&h->directory, names[i], DML_OPERATION_MAX_SIZE, true, &existing, error);
    if (!code && existing.data) code = fail(error, DML_SERVICE_CONFLICT, "existing/incomplete operation, never fresh");
    dml_buffer_free(&existing);
  }
  char value[256];
  if (!code) { identity_document(h, value); code = dml_fs_write(&h->directory, "identity.json", string(value), false, error); }
  if (!code) code = dml_fs_write(&h->directory, "intent.json", span(&h->intent), false, error);
  if (!code) {
    snprintf(value, sizeof(value), "{\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-seal-v1\",\"version\":1}", h->digest);
    code = dml_fs_write(&h->directory, "seal.json", string(value), false, error);
  }
  if (!code) { marker(h, "paused", value); code = dml_fs_write(&h->directory, "lifecycle.json", string(value), false, error); }
  dml_buffer_free(&intent);
  if (code) { dml_operation_destroy(h); return code; }
  *out = h; dml_service_error_clear(error); return DML_SERVICE_OK;
}
/* Payload grammar/integrity is deliberately deferred until receipt absence.
 * Offline administration validates it independently. Loading an identity must
 * not read damaged/missing saved packs before exact historical lookup. */
dml_service_code dml_operation_load(const char *path, dml_operation_handle **out, dml_service_error *error) {
  if (output_alias(path, out, error)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "nonempty/null state output");
  dml_operation_handle *h = NULL;
  dml_service_code code = new_handle(path, &h, error);
  if (!code) code = canonical_file(h, "intent.json", DML_OPERATION_INTENT, &h->intent, error);
  if (!code) code = setup(h, error);
  dml_operation_info info = {0};
  if (!code) code = inspect(h, &info, error);
  if (code) { dml_operation_destroy(h); return code; }
  *out = h; dml_service_error_clear(error); return DML_SERVICE_OK;
}
void dml_operation_destroy(dml_operation_handle *h) {
  if (!h) return;
  dml_fs_close(&h->directory); dml_buffer_free(&h->intent); free(h);
}
dml_service_code dml_operation_inspect(dml_operation_handle *h, dml_operation_info *out, dml_service_error *error) {
  if (alias_handle(h, out, sizeof(*out)) || alias_handle(h, error, sizeof(*error)) ||
      overlap(out, sizeof(*out), error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !empty_info(out)) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "invalid handle/nonempty info");
  return inspect(h, out, error);
}
dml_service_code dml_operation_intent_copy(dml_operation_handle *h, dml_buffer *out, dml_service_error *error) {
  if (alias_handle(h, out, sizeof(*out)) || alias_handle(h, error, sizeof(*error)) ||
      overlap(out, sizeof(*out), error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !out || out->data || out->len) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "invalid handle/nonempty intent output");
  dml_operation_info info = {0}; dml_service_code code = inspect(h, &info, error);
  if (code) return code;
  uint8_t *p = state_malloc(h->intent.len);
  if (!p) return fail(error, DML_SERVICE_RESOURCE_ERROR, "intent copy allocation");
  memcpy(p, h->intent.data, h->intent.len); *out = (dml_buffer){p, h->intent.len};
  dml_service_error_clear(error); return DML_SERVICE_OK;
}
static dml_service_code binding(dml_operation_handle *h, dml_bytes receiver, dml_bytes destination,
    bool create, dml_service_error *error) {
  if (alias_handle(h, error, sizeof(*error)) || overlap(receiver.data, receiver.len, error, sizeof(*error)) ||
      overlap(destination.data, destination.len, error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !valid_identity(receiver, false) || (!destination.data && destination.len) ||
      (destination.data && !valid_identity(destination, true)))
    return fail(error, DML_SERVICE_INVALID_ARGUMENT, "invalid binding operand");
  yyjson_doc *intent = parse(span(&h->intent));
  if (!intent) return fail(error, DML_SERVICE_RESOURCE_ERROR, "binding allocation");
  yyjson_val *local = yyjson_obj_get(yyjson_doc_get_root(intent), "local");
  const char *expected = h->push ? NULL : yyjson_get_str(yyjson_obj_get(local, "repository_identity"));
  bool matches = h->push ? destination.len == 0 : expected && destination.len == strlen(expected) &&
      !memcmp(destination.data, expected, destination.len);
  yyjson_doc_free(intent);
  if (!matches) return fail(error, DML_SERVICE_CONFLICT, "changed destination identity");
  dml_operation_info info = {0}; dml_service_code code = inspect(h, &info, error);
  if (code) return code;
  char value[512], dest[80] = "null";
  if (destination.data) snprintf(dest, sizeof(dest), "\"%.*s\"", (int)destination.len, destination.data);
  snprintf(value, sizeof(value), "{\"destination_identity\":%s,\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-binding-v1\",\"receiver_identity\":\"%.*s\",\"version\":1}",
      dest, h->digest, (int)receiver.len, receiver.data);
  if (info.bound) {
    dml_buffer stored = {0}; code = dml_fs_read(&h->directory, "binding.json", DML_OPERATION_MARKER_MAX_SIZE, false, &stored, error);
    if (!code && (stored.len != strlen(value) || memcmp(stored.data, value, stored.len)))
      code = fail(error, DML_SERVICE_CONFLICT, "changed receiver/destination binding");
    dml_buffer_free(&stored);
  } else if (create) code = dml_fs_write(&h->directory, "binding.json", string(value), false, error);
  if (!code) dml_service_error_clear(error);
  return code;
}
dml_service_code dml_operation_bind(dml_operation_handle *h, dml_bytes receiver, dml_bytes destination, dml_service_error *error) {
  return binding(h, receiver, destination, true, error);
}
dml_service_code dml_operation_check_binding(dml_operation_handle *h, dml_bytes receiver, dml_bytes destination, dml_service_error *error) {
  return binding(h, receiver, destination, false, error);
}
static dml_service_code event(dml_operation_handle *h, const char *stage, dml_service_error *error) {
  if (alias_handle(h, error, sizeof(*error))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h) return fail(error, DML_SERVICE_INVALID_ARGUMENT, "null operation handle");
  dml_operation_info info = {0}; dml_service_code code = inspect(h, &info, error);
  if (code) return code;
  if (info.completed) { dml_service_error_clear(error); return DML_SERVICE_OK; }
  bool attempt = !strcmp(stage, "attempt"), ack = !strcmp(stage, "acknowledged"), complete = !strcmp(stage, "completed");
  if ((ack && (!h->push || !info.bound || !info.attempted)) ||
      (complete && (!info.bound || !info.attempted || (h->push && !info.acknowledged))) ||
      (!strcmp(stage, "pre_mutation_failed") && (info.acknowledged || info.classification == DML_OPERATION_OUTCOME_UNKNOWN)))
    return fail(error, DML_SERVICE_CONFLICT, "invalid lifecycle transition");
  if (!strcmp(stage, "paused") && info.classification == DML_OPERATION_OUTCOME_UNKNOWN && !info.acknowledged)
    stage = "outcome_unknown";
  char value[256];
  if (complete) {
    code = dml_fs_remove_summary(&h->directory, error);
    if (code) return code;
  }
  if (attempt || ack || complete) {
    char name[32]; snprintf(name, sizeof(name), "%s.json", stage);
    bool exists = attempt ? info.attempted : ack ? info.acknowledged : info.completed;
    if (!exists) { marker(h, stage, value); code = dml_fs_write(&h->directory, name, string(value), false, error); }
    if (code) return code;
    stage = complete ? "completed" : attempt && info.classification == DML_OPERATION_OUTCOME_UNKNOWN ? "outcome_unknown" : "paused";
  }
  marker(h, stage, value); code = dml_fs_write(&h->directory, "lifecycle.json", string(value), true, error);
  if (!code) dml_service_error_clear(error);
  return code;
}
dml_service_code dml_operation_attempt(dml_operation_handle *h, dml_service_error *e) { return event(h, "attempt", e); }
dml_service_code dml_operation_acknowledge(dml_operation_handle *h, dml_service_error *e) { return event(h, "acknowledged", e); }
dml_service_code dml_operation_complete(dml_operation_handle *h, dml_service_error *e) { return event(h, "completed", e); }
dml_service_code dml_operation_pause(dml_operation_handle *h, dml_service_error *e) { return event(h, "paused", e); }
dml_service_code dml_operation_pre_mutation_failed(dml_operation_handle *h, dml_service_error *e) { return event(h, "pre_mutation_failed", e); }
dml_service_code dml_operation_unknown(dml_operation_handle *h, dml_service_error *e) { return event(h, "outcome_unknown", e); }

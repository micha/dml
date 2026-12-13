#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "dml/sync.h"
#include "commit_graph.h"
#include "service_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#else
#include <sys/stat.h>
#endif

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

#ifdef DML_DRIVER_TEST_ALLOCATOR
extern void *dml_driver_test_malloc(size_t);
#define driver_malloc dml_driver_test_malloc
#else
#define driver_malloc malloc
#endif
static void *json_allocate(void *context, size_t size) {
  (void)context; return driver_malloc(size);
}
static void *json_resize(void *context, void *p, size_t old_size, size_t size) {
  (void)context;
  void *out = driver_malloc(size);
  if (out) { if (p) memcpy(out, p, old_size < size ? old_size : size); free(p); }
  return out;
}
static void json_release(void *context, void *p) { (void)context; free(p); }
static const yyjson_alc driver_allocator = {json_allocate, json_resize, json_release, NULL};

typedef enum {
  P_NEGOTIATE, P_LOOKUP, P_SNAPSHOT, P_SELECT, P_VALIDATE, P_PREFLIGHT, P_RECOVER,
  P_RECOVERY_MANIFEST, P_RECOVERY_ROWS,
  P_MANIFEST, P_MANIFEST_PROBE, P_MANIFEST_STAGE, P_INVENTORY,
  P_MATERIALIZE, P_ROWS, P_ROW_TRANSFER, P_SOURCE_MANIFEST, P_SOURCE_ROWS,
  P_NEXT_MANIFEST, P_UNION, P_PUBLISH, P_CLOSE, P_READY, P_PAUSED, P_DONE
} phase;
typedef struct {
  uint8_t digest[32], stream[32];
  dml_object_id roots[DML_REF_BATCH_MAX];
  size_t root_count;
  dml_ref_kind ref_kind;
} selection;
struct dml_sync {
  dml_sync_options options;
  char *directory, *state_directory, *scratch_parent, *manifest_path, *path;
  dml_buffer intent, destination, target, etag, request, result;
  dml_operation_handle *operation;
  dml_sync_outcome *outcome;
  dml_cas_snapshot *snapshot;
  dml_commit_graph inventory;
  dml_manifest *manifest;
  dml_manifest_info info;
  selection selections[DML_REF_BATCH_MAX + 1];
  size_t selection_count, selection_index;
  dml_manifest_row rows[DML_ENDPOINT_BATCH_MAX], manifest_row;
  bool available[DML_ENDPOINT_BATCH_MAX];
  size_t row_count, row_index;
  uint64_t transferred, sequence;
  phase phase;
  dml_sync_action action;
  bool pending, push, force, historical, attempted, closed, finished, paused;
  bool unknown_saved, local_ready, local_attempted, recovery_allowed, recovery_used;
  bool stage_pending; /* Session-only immutable write, never saved publication. */
  bool publication_ack;
  dml_service_code failure;
};
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y-x < an : x-y < bn;
}
static bool zero(const void *p, size_t n) {
  const unsigned char *b = p;
  for (size_t i = 0; i < n; i++) if (b[i]) return false;
  return true;
}
static dml_service_code fail(dml_service_error *e, dml_service_code c, const char *detail) {
  return dml_service_fail(e, c, c == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      c == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK,
      0, "sync.driver", detail);
}
static dml_bytes span(const dml_buffer *b) { return (dml_bytes){b->data, b->len}; }
static bool same(dml_bytes a, dml_bytes b) {
  return a.len == b.len && (!a.len || !memcmp(a.data, b.data, a.len));
}
static char *copy_string(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s)+1;
  char *out = driver_malloc(n);
  if (out) memcpy(out, s, n);
  return out;
}
static dml_service_code copy_bytes(dml_bytes b, dml_buffer *out, dml_service_error *e) {
  if (!b.len) return DML_SERVICE_OK;
  out->data = driver_malloc(b.len);
  if (!out->data) return fail(e, DML_SERVICE_RESOURCE_ERROR, "copy driver input");
  memcpy(out->data, b.data, b.len); out->len = b.len;
  return DML_SERVICE_OK;
}
static char *join(const char *a, const char *b) {
  size_t n = strlen(a), m = strlen(b);
  if (n > SIZE_MAX-m-2) return NULL;
  char *p = driver_malloc(n+m+2);
  if (p) snprintf(p, n+m+2, "%s/%s", a, b);
  return p;
}
static char *object_path(const dml_sync *h, dml_cas_object object, const uint8_t digest[32]) {
  static const char hex[] = "0123456789abcdef";
  char name[80];
  size_t n = object == DML_CAS_MANIFEST ? 10 : 7;
  memcpy(name, object == DML_CAS_MANIFEST ? "manifests/" : "pieces/", n);
  for (size_t i = 0; i < 32; i++) {
    name[n+i*2] = hex[digest[i]>>4]; name[n+i*2+1] = hex[digest[i]&15];
  }
  name[n+64] = 0;
  return join(h->directory, name);
}
/* Missing is a hint; all other filesystem failures are real failures. */
static dml_service_code file_size(const char *path, bool *exists, uint64_t *size,
                                  dml_service_error *e) {
#ifdef _WIN32
  wchar_t wide[32768]; WIN32_FILE_ATTRIBUTE_DATA data;
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, 32768))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "invalid UTF-8 file path");
  if (!GetFileAttributesExW(wide, GetFileExInfoStandard, &data)) {
    DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) { *exists = false; return DML_SERVICE_OK; }
    return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR, (int)code,
                            "sync.driver", "inspect local immutable file");
  }
  if (data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "nonregular local immutable file");
  *size = ((uint64_t)data.nFileSizeHigh<<32) | data.nFileSizeLow;
#else
  struct stat st;
  if (lstat(path, &st)) {
    if (errno == ENOENT) { *exists = false; return DML_SERVICE_OK; }
    return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR, errno,
                            "sync.driver", "inspect local immutable file");
  }
  if (!S_ISREG(st.st_mode) || st.st_size < 0)
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "nonregular local immutable file");
  *size = (uint64_t)st.st_size;
#endif
  *exists = true; return DML_SERVICE_OK;
}
static bool equals(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) &&
      !memcmp(yyjson_get_str(v), s, strlen(s));
}
static bool decode(yyjson_val *v, uint8_t *out, size_t n) {
  if (!yyjson_is_str(v) || yyjson_get_len(v) != n*2) return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < n*2; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  for (size_t i = 0; i < n; i++) {
    unsigned a = s[i*2] <= '9' ? s[i*2]-'0' : s[i*2]-'a'+10;
    unsigned b = s[i*2+1] <= '9' ? s[i*2+1]-'0' : s[i*2+1]-'a'+10;
    out[i] = (uint8_t)(a*16+b);
  }
  return true;
}
static yyjson_doc *parse(dml_bytes b) {
  return yyjson_read_opts((char *)b.data, b.len, YYJSON_READ_NUMBER_AS_RAW, &driver_allocator, NULL);
}
static dml_service_code read_intent(dml_sync *h, dml_service_error *e) {
  yyjson_doc *doc = parse(span(&h->intent));
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "parse copied intent");
  yyjson_val *root = yyjson_doc_get_root(doc);
  h->push = equals(yyjson_obj_get(root, "action"), "push");
  yyjson_val *updates = yyjson_obj_get(root, "updates");
  for (size_t i = 0; i < yyjson_arr_size(updates); i++)
    h->force |= equals(yyjson_obj_get(yyjson_arr_get(updates, i), "op"), "force_put");
  selection *s = &h->selections[0];
  bool valid = decode(yyjson_obj_get(root, "manifest_sha256"), s->digest, 32) &&
      decode(yyjson_obj_get(root, "stream_sha256"), s->stream, 32);
  yyjson_val *roots = yyjson_obj_get(root, "roots");
  s->root_count = yyjson_arr_size(roots);
  valid &= s->root_count <= DML_REF_BATCH_MAX;
  for (size_t i = 0; valid && i < s->root_count; i++)
    valid = decode(yyjson_arr_get(roots, i), s->roots[i].bytes, DML_OBJECT_ID_SIZE);
  h->selection_count = 1;
  yyjson_val *pointers = yyjson_obj_get(root, "pointers");
  /* Push stages all ordinary pointer manifests, then the union once. CAS fetch
   * consumes per-root pointers and assembles the exact captured union natively. */
  if ((h->push || h->options.protocol == DML_ENDPOINT_CAS_STORE) && valid) {
    for (size_t i = 0; i < yyjson_arr_size(pointers); i++) {
      yyjson_val *p = yyjson_arr_get(pointers, i);
      selection one = {0}; one.root_count = 1;
      valid = decode(yyjson_obj_get(p, "manifest_sha256"), one.digest, 32) &&
          decode(yyjson_obj_get(p, "stream_sha256"), one.stream, 32) &&
          decode(yyjson_obj_get(p, "root"), one.roots[0].bytes, DML_OBJECT_ID_SIZE);
      bool found = false;
      for (size_t j = 0; j < h->selection_count; j++)
        if (!memcmp(h->selections[j].digest, one.digest, 32)) {
          found = true;
          if (memcmp(h->selections[j].stream, one.stream, 32) ||
              h->selections[j].root_count != 1 ||
              memcmp(h->selections[j].roots[0].bytes, one.roots[0].bytes, DML_OBJECT_ID_SIZE)) valid = false;
        }
      if (!valid) break;
      if (!found) h->selections[h->selection_count++] = one;
    }
  }
  size_t length = 0;
  char *target = yyjson_val_write_opts(yyjson_obj_get(root, "target"), YYJSON_WRITE_NOFLAG, &driver_allocator, &length, NULL);
  dml_service_code code = valid ? DML_SERVICE_OK : fail(e, DML_SERVICE_INTEGRITY_ERROR, "captured manifest identity");
  if (!code && h->push && h->destination.len)
    code = fail(e, DML_SERVICE_INVALID_ARGUMENT, "push has no receiving local identity");
  if (!code && !h->push) {
    yyjson_val *local = yyjson_obj_get(root, "local");
    yyjson_val *identity = yyjson_obj_get(local, "repository_identity");
    dml_bytes expected = {(const uint8_t *)yyjson_get_str(identity), yyjson_get_len(identity)};
    if (!h->destination.len || !same(span(&h->destination), expected))
      code = fail(e, DML_SERVICE_CONFLICT, "destination differs from captured repository identity");
  }
  if (!code && !target) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "copy target");
  if (!code) code = copy_bytes((dml_bytes){(const uint8_t *)target, length}, &h->target, e);
  free(target); yyjson_doc_free(doc);
  if (!code && h->options.lookup_only && !h->push)
    code = fail(e, DML_SERVICE_INVALID_ARGUMENT, "lookup requires push");
  return code;
}
static dml_service_code check_operation(dml_sync *h, dml_service_error *e) {
  if (!h->operation) return DML_SERVICE_OK;
  dml_operation_info info = {0};
  return dml_operation_inspect(h->operation, &info, e);
}
static bool alias(const dml_sync *h, const void *p, size_t n) {
  return overlap(h, h ? sizeof(*h) : 0, p, n) || (h &&
      (overlap(h->intent.data, h->intent.len, p, n) ||
       overlap(h->etag.data, h->etag.len, p, n) ||
       overlap(h->request.data, h->request.len, p, n) ||
       overlap(h->result.data, h->result.len, p, n) ||
       overlap(h->target.data, h->target.len, p, n) ||
       overlap(h->destination.data, h->destination.len, p, n) ||
       overlap(h->directory, h->directory ? strlen(h->directory)+1 : 0, p, n) ||
       overlap(h->state_directory, h->state_directory ? strlen(h->state_directory)+1 : 0, p, n) ||
       overlap(h->scratch_parent, h->scratch_parent ? strlen(h->scratch_parent)+1 : 0, p, n) ||
       overlap(h->manifest_path, h->manifest_path ? strlen(h->manifest_path)+1 : 0, p, n) ||
       overlap(h->path, h->path ? strlen(h->path)+1 : 0, p, n)));
}
void dml_sync_destroy(dml_sync *h) {
  if (!h) return;
  dml_manifest_close(h->manifest);
  dml_cas_snapshot_close(h->snapshot);
  dml_operation_destroy(h->operation);
  dml_sync_outcome_destroy(h->outcome);
  dml_graph_close(&h->inventory, NULL);
  dml_buffer_free(&h->intent); dml_buffer_free(&h->destination);
  dml_buffer_free(&h->target); dml_buffer_free(&h->etag);
  dml_buffer_free(&h->request); dml_buffer_free(&h->result);
  free(h->directory); free(h->state_directory); free(h->scratch_parent);
  free(h->manifest_path); free(h->path); free(h);
}
dml_service_code dml_sync_create(const dml_sync_options *o, dml_sync **out,
                                  dml_service_error *e) {
  if (overlap(out, sizeof(*out), e, sizeof(*e)) ||
      overlap(o, sizeof(*o), out, sizeof(*out)) || overlap(o, sizeof(*o), e, sizeof(*e)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!o || !out || *out) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "null/dirty driver output");
  const char *paths[] = {o->directory, o->state_directory, o->scratch_parent, o->manifest_path};
  for (size_t i = 0; i < 4; i++) if (paths[i] &&
      (overlap(paths[i], strlen(paths[i])+1, out, sizeof(*out)) ||
       overlap(paths[i], strlen(paths[i])+1, e, sizeof(*e)))) return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i = 0; i < 4; i++) if (paths[i] && strlen(paths[i]) > 32768)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "driver path exceeds native path bound");
  if (overlap(o->intent.data, o->intent.len, out, sizeof(*out)) ||
      overlap(o->intent.data, o->intent.len, e, sizeof(*e)) ||
      overlap(o->destination_identity.data, o->destination_identity.len, out, sizeof(*out)) ||
      overlap(o->destination_identity.data, o->destination_identity.len, e, sizeof(*e)) ||
      overlap(o->selection.data, o->selection.len, out, sizeof(*out)) ||
      overlap(o->selection.data, o->selection.len, e, sizeof(*e)) ||
      overlap(o->target.data, o->target.len, out, sizeof(*out)) ||
      overlap(o->target.data, o->target.len, e, sizeof(*e)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!o->directory || !*o->directory || o->protocol < DML_ENDPOINT_SSH ||
      o->protocol > DML_ENDPOINT_CAS_STORE ||
      (!o->intent.data && o->intent.len) ||
      (!o->destination_identity.data && o->destination_identity.len) ||
      o->destination_identity.len > 80 || o->probe_max > DML_ENDPOINT_BATCH_MAX ||
      (!o->selection.data && o->selection.len) || (!o->target.data && o->target.len) ||
      (o->transfer_only && (o->select_only || !o->manifest_path || o->intent.len || o->state_directory || o->lookup_only)) ||
      (o->select_only && (o->intent.len || o->state_directory || o->manifest_path || o->lookup_only ||
                          !o->selection.len || !o->target.len)) ||
      (!o->select_only && (o->selection.len || o->target.len)) ||
      (!o->transfer_only && !o->select_only && (!o->intent.len || o->manifest_path)))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "invalid driver options");
  dml_sync *h = driver_malloc(sizeof(*h));
  if (!h) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate driver");
  memset(h, 0, sizeof(*h)); h->options = *o;
  h->directory = copy_string(o->directory); h->state_directory = copy_string(o->state_directory);
  h->scratch_parent = copy_string(o->scratch_parent); h->manifest_path = copy_string(o->manifest_path);
  dml_service_code code = !h->directory || (o->state_directory && !h->state_directory) ||
      (o->scratch_parent && !h->scratch_parent) || (o->manifest_path && !h->manifest_path) ?
      fail(e, DML_SERVICE_RESOURCE_ERROR, "copy driver paths") : DML_SERVICE_OK;
  if (!code) code = copy_bytes(o->destination_identity, &h->destination, e);
  if (!code && !o->transfer_only && !o->select_only)
    code = dml_operation_canonicalize(DML_OPERATION_INTENT, o->intent, true, &h->intent, e);
  if (!code && !o->transfer_only && !o->select_only) code = read_intent(h, e);
  if (!code && o->select_only) {
    code = dml_endpoint_validate_request(DML_ENDPOINT_SSH, o->selection, e);
    yyjson_doc *doc = code ? NULL : parse(o->selection);
    if (!code && !doc) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "selection allocation");
    if (!code && !equals(yyjson_obj_get(yyjson_doc_get_root(doc), "op"), "select_batch"))
      code = fail(e, DML_SERVICE_INVALID_ARGUMENT, "selection requires current select_batch request");
    yyjson_doc_free(doc);
    if (!code) code = copy_bytes(o->selection, &h->request, e);
    dml_cas_snapshot *target = NULL;
    if (!code) code = dml_cas_snapshot_open((dml_bytes){0}, (dml_bytes){0}, o->target, &target, e);
    if (!code) code = dml_cas_snapshot_target(target, &h->target, e);
    dml_cas_snapshot_close(target);
  }
  if (!code && h->state_directory) {
    code = dml_operation_load(h->state_directory, &h->operation, e);
    dml_buffer saved = {0};
    if (!code) code = dml_operation_intent_copy(h->operation, &saved, e);
    if (!code && !same(span(&saved), span(&h->intent)))
      code = fail(e, DML_SERVICE_CONFLICT, "saved intent differs from driver intent");
    dml_buffer_free(&saved);
    dml_operation_info info = {0};
    if (!code) code = dml_operation_inspect(h->operation, &info, e);
    if (!code) h->unknown_saved = info.classification == DML_OPERATION_OUTCOME_UNKNOWN;
  }
  if (!code) code = dml_sync_outcome_create(&h->outcome, e);
  if (!code) code = dml_graph_open_at(&h->inventory, h->scratch_parent, ".dml-sync-", e);
  if (!code) code = dml_graph_flush(&h->inventory, e);
  if (!code && o->transfer_only) {
    h->push = o->push; h->selection_count = 1; h->phase = P_MANIFEST;
  } else h->phase = P_NEGOTIATE;
  /* Never retain borrowed input pointers through the copied options. */
  h->options.intent = span(&h->intent); h->options.directory = h->directory;
  h->options.state_directory = h->state_directory; h->options.scratch_parent = h->scratch_parent;
  h->options.manifest_path = h->manifest_path; h->options.destination_identity = span(&h->destination);
  h->options.selection = span(&h->request); h->options.target = span(&h->target);
  if (code) { dml_sync_destroy(h); return code; }
  *out = h; dml_service_error_clear(e); return DML_SERVICE_OK;
}
const char *dml_sync_action_name(dml_sync_action_kind kind) {
  static const char *const names[] = {"done", "negotiate", "lookup", "snapshot", "validate_retained",
    "preflight", "recover", "get_manifest", "materialize", "probe", "stage", "get_piece",
    "inventory", "publish", "close", "local_ready", "paused", "select"};
  return (unsigned)kind < sizeof(names)/sizeof(*names) ? names[kind] : "invalid";
}
static dml_service_code emit(dml_sync *h, dml_sync_action_kind kind, dml_service_error *e) {
  dml_service_code code = dml_graph_flush(&h->inventory, e);
  if (code) return code;
  memset(&h->action, 0, sizeof(h->action));
  h->action.kind = kind; h->action.sequence = ++h->sequence;
  h->action.path = h->path; h->action.intent = span(&h->intent);
  h->action.etag = span(&h->etag); h->action.snapshot = h->snapshot;
  h->action.selection = kind == DML_SYNC_ACTION_LOCAL_READY || kind == DML_SYNC_ACTION_DONE ?
      span(&h->result) : span(&h->request);
  h->action.push = h->push; h->action.attempted = h->attempted;
  h->action.failure = h->failure;
  dml_sync_outcome_info info = {0};
  code = dml_sync_outcome_inspect(h->outcome, &info, e);
  if (code) return code;
  h->action.outcome = info.outcome;
  /* The session reducer records any successful immutable mutation. The driver
   * reports ref publication, never promotes a staging ACK over a lost CAS. */
  if (h->finished && info.outcome == DML_SYNC_ACKNOWLEDGED && !h->historical && !h->publication_ack)
    h->action.outcome = h->attempted ? DML_SYNC_REJECTED : DML_SYNC_NOT_ATTEMPTED;
  h->action.acknowledged = h->finished && !h->failure &&
      (h->historical || (h->publication_ack && info.outcome == DML_SYNC_ACKNOWLEDGED));
  h->pending = true;
  return DML_SERVICE_OK;
}
static dml_service_code set_path(dml_sync *h, dml_cas_object object, const uint8_t digest[32],
                                  dml_service_error *e) {
  char *p = object_path(h, object, digest);
  if (!p) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate immutable path");
  free(h->path); h->path = p; return DML_SERVICE_OK;
}
static dml_service_code open_manifest(dml_sync *h, dml_service_error *e) {
  selection *s = &h->selections[h->selection_index];
  if (!h->path) {
    if (h->options.transfer_only) h->path = copy_string(h->manifest_path);
    else h->path = object_path(h, DML_CAS_MANIFEST, s->digest);
    if (!h->path) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate manifest path");
  }
  bool exists = false; uint64_t size = 0;
  dml_service_code code = file_size(h->path, &exists, &size, e);
  if (code) return code;
  if (!exists) {
    if (h->push || h->options.transfer_only)
      return fail(e, DML_SERVICE_NOT_FOUND, "missing captured manifest");
    code = emit(h, DML_SYNC_ACTION_GET_MANIFEST, e);
    if (!code) {
      h->manifest_row = (dml_manifest_row){0}; memcpy(h->manifest_row.sha256, s->digest, 32);
      h->action.object = DML_CAS_MANIFEST; h->action.rows = &h->manifest_row; h->action.count = 1;
    }
    return code;
  }
  code = dml_manifest_open(h->path, h->options.transfer_only ? NULL : s->digest, &h->manifest, e);
  memset(&h->info, 0, sizeof(h->info));
  if (!code) code = dml_manifest_get_info(h->manifest, &h->info, e);
  if (!code && !h->options.transfer_only &&
      (memcmp(h->info.stream_sha256, s->stream, 32) || h->info.root_count != s->root_count ||
       memcmp(h->info.roots, s->roots, s->root_count*sizeof(dml_object_id))))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "manifest differs from captured selection");
  if (code) return code;
  h->manifest_row = (dml_manifest_row){0}; h->manifest_row.size = h->info.manifest_bytes;
  memcpy(h->manifest_row.sha256, h->info.manifest_sha256, 32);
  h->phase = h->push ? P_MANIFEST_PROBE :
      !h->options.transfer_only && !h->options.select_only &&
      h->options.protocol != DML_ENDPOINT_CAS_STORE && !h->recovery_used ? P_RECOVERY_ROWS : P_MATERIALIZE;
  return DML_SERVICE_OK;
}
static dml_service_code fill_rows(dml_sync *h, dml_service_error *e) {
  h->row_count = h->row_index = 0;
  size_t maximum = h->options.probe_max ? h->options.probe_max : DML_ENDPOINT_BATCH_MAX;
  while (h->row_count < maximum) {
    bool has = false; dml_manifest_row row = {0};
    dml_service_code code = dml_manifest_next(h->manifest, &has, &row, e);
    if (code || !has) return code;
    /* Digest-keyed disk inventory detects inconsistent typed metadata without
     * retaining the closure in the heap. Commit before returning any IO action. */
    uint8_t key[33]; key[0] = 's'; memcpy(key+1, row.sha256, 32);
    dml_manifest_row old = {0}; bool found = false;
    code = dml_graph_get(&h->inventory, key, sizeof(key), &old, sizeof(old), &found, e);
    if (!code && found && (old.kind != row.kind || old.size != row.size ||
        memcmp(old.id.bytes, row.id.bytes, DML_OBJECT_ID_SIZE)))
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "conflicting immutable typed identity");
    if (!code && !found) code = dml_graph_put(&h->inventory, key, sizeof(key), &row, sizeof(row), e);
    if (code) return code;
    h->rows[h->row_count++] = row;
  }
  return DML_SERVICE_OK;
}
static dml_service_code reopen_manifest(dml_sync *h, dml_service_error *e) {
  dml_manifest_close(h->manifest); h->manifest = NULL;
  return dml_manifest_open(h->path, h->info.manifest_sha256, &h->manifest, e);
}
static dml_service_code local_piece(dml_sync *h, const dml_manifest_row *row,
                                    bool *exists, dml_service_error *e) {
  char *p = object_path(h, DML_CAS_PIECE, row->sha256);
  if (!p) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate piece path");
  uint64_t size = 0;
  dml_service_code code = file_size(p, exists, &size, e);
  if (!code && *exists) code = dml_manifest_check_piece(p, row, e);
  free(p); return code;
}
static int selection_compare(const void *left, const void *right) {
  const selection *a = left, *b = right;
  int kind = (int)a->ref_kind - (int)b->ref_kind;
  return kind ? kind : memcmp(a->roots[0].bytes, b->roots[0].bytes, DML_OBJECT_ID_SIZE);
}
static dml_service_code select_cas(dml_sync *h, dml_service_error *e) {
  dml_buffer metadata = {0};
  dml_service_code code = dml_cas_snapshot_metadata(h->snapshot, &metadata, e);
  yyjson_doc *request = code ? NULL : parse(span(&h->request));
  yyjson_doc *snapshot = code ? NULL : parse(span(&metadata));
  selection *values = driver_malloc(sizeof(h->selections));
  if (!code && (!request || !snapshot || !values))
    code = fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate bounded selection plan");
  size_t count = 0;
  if (!code) {
    memset(values, 0, sizeof(h->selections));
    yyjson_val *updates = yyjson_obj_get(yyjson_doc_get_root(request), "updates");
    yyjson_val *state = yyjson_doc_get_root(snapshot);
    for (size_t i = 0; !code && i < yyjson_arr_size(updates); i++) {
      yyjson_val *row = yyjson_arr_get(updates, i);
      bool tag = equals(yyjson_obj_get(row, "kind"), "tag");
      yyjson_val *map = yyjson_obj_get(state, tag ? "tags" : "heads");
      yyjson_val *name = yyjson_obj_get(row, "name");
      yyjson_val *pointer = yyjson_obj_getn(map, yyjson_get_str(name), yyjson_get_len(name));
      if (!pointer) { code = fail(e, DML_SERVICE_NOT_FOUND, "selected CAS ref absent"); break; }
      if (!yyjson_equals(yyjson_obj_get(pointer, "root"), yyjson_obj_get(row, "target"))) {
        code = fail(e, DML_SERVICE_CONFLICT, "selected CAS ref differs from original target"); break;
      }
      selection *one = &values[++count]; one->root_count = 1;
      one->ref_kind = tag ? DML_REF_TAG : DML_REF_HEAD;
      if (!decode(yyjson_obj_get(pointer, "root"), one->roots[0].bytes, DML_OBJECT_ID_SIZE) ||
          !decode(yyjson_obj_get(pointer, "stream_sha256"), one->stream, 32) ||
          !decode(yyjson_obj_get(pointer, "manifest_sha256"), one->digest, 32))
        code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "selected CAS pointer identity");
    }
    if (!code) {
      qsort(values+1, count, sizeof(*values), selection_compare);
      size_t unique = 0;
      for (size_t i = 1; i <= count; i++) {
        if (unique && !selection_compare(&values[unique], &values[i])) {
          if (memcmp(values[unique].digest, values[i].digest, 32) ||
              memcmp(values[unique].stream, values[i].stream, 32)) {
            code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "conflicting selected CAS pointer"); break;
          }
        } else {
          unique++;
          if (unique != i) values[unique] = values[i];
        }
      }
      if (!code) {
        memcpy(h->selections, values, sizeof(h->selections));
        h->selection_count = unique+1; h->selection_index = 1;
        h->phase = unique ? P_MANIFEST : P_UNION;
      }
    }
  }
  free(values); yyjson_doc_free(request); yyjson_doc_free(snapshot); dml_buffer_free(&metadata);
  return code;
}
static dml_service_code selected_repository(dml_sync *h, dml_bytes bytes, dml_service_error *e) {
  if (!bytes.data || !bytes.len || bytes.len > DML_OPERATION_MAX_SIZE)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "selected response bound");
  char *reply = driver_malloc(bytes.len+8);
  if (!reply) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate selected reply");
  memcpy(reply, "{\"ok\":", 6); memcpy(reply+6, bytes.data, bytes.len);
  reply[bytes.len+6] = '}'; reply[bytes.len+7] = 0;
  dml_service_code code = dml_endpoint_validate_reply(DML_ENDPOINT_SSH, span(&h->request),
      (dml_bytes){(const uint8_t *)reply, bytes.len+7}, e);
  free(reply);
  if (!code) code = copy_bytes(bytes, &h->result, e);
  if (!code) h->phase = P_CLOSE;
  return code;
}
static void digest_text(const uint8_t *bytes, size_t n, char *out) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) { out[i*2] = hex[bytes[i]>>4]; out[i*2+1] = hex[bytes[i]&15]; }
  out[n*2] = 0;
}
static dml_service_code selection_result(dml_sync *h, const dml_manifest_info *info, dml_service_error *e) {
  char *text = driver_malloc(DML_OPERATION_MAX_SIZE+1);
  if (!text) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate bounded selection result");
  char manifest[65], stream[65], root[33];
  digest_text(info->manifest_sha256, 32, manifest); digest_text(info->stream_sha256, 32, stream);
  size_t length = (size_t)snprintf(text, DML_OPERATION_MAX_SIZE+1,
      "{\"manifest_sha256\":\"%s\",\"pointers\":[", manifest);
  for (size_t i = 1; i < h->selection_count; i++) {
    const selection *s = &h->selections[i];
    digest_text(s->digest, 32, manifest); digest_text(s->stream, 32, stream);
    digest_text(s->roots[0].bytes, DML_OBJECT_ID_SIZE, root);
    int written = snprintf(text+length, DML_OPERATION_MAX_SIZE+1-length,
        "%s{\"manifest_sha256\":\"%s\",\"ref_kind\":\"%s\",\"root\":\"%s\",\"stream_sha256\":\"%s\"}",
        i == 1 ? "" : ",", manifest, s->ref_kind == DML_REF_TAG ? "tag" : "head", root, stream);
    if (written < 0 || (size_t)written >= DML_OPERATION_MAX_SIZE+1-length) { free(text); return fail(e, DML_SERVICE_INVALID_BOUNDS, "selection result bound"); }
    length += (size_t)written;
  }
  memcpy(text+length, "],\"roots\":[", 11); length += 11;
  for (size_t i = 0; i < info->root_count; i++) {
    digest_text(info->roots[i].bytes, DML_OBJECT_ID_SIZE, root);
    length += (size_t)snprintf(text+length, DML_OPERATION_MAX_SIZE+1-length, "%s\"%s\"", i ? "," : "", root);
  }
  digest_text(info->stream_sha256, 32, stream);
  length += (size_t)snprintf(text+length, DML_OPERATION_MAX_SIZE+1-length, "],\"stream_sha256\":\"%s\"}", stream);
  dml_structured_options options = {DML_OPERATION_MAX_SIZE, DML_OPERATION_MAX_SIZE, true};
  dml_service_code code = dml_structured_canonicalize((dml_bytes){(const uint8_t *)text, length}, &options, &h->result, e);
  free(text); return code;
}
static dml_service_code prepare(dml_sync *h, dml_service_error *e) {
  while (!h->pending) {
    dml_service_code code = DML_SERVICE_OK;
    switch (h->phase) {
      case P_NEGOTIATE: return emit(h, DML_SYNC_ACTION_NEGOTIATE, e);
      case P_LOOKUP: return emit(h, DML_SYNC_ACTION_LOOKUP, e);
      case P_SNAPSHOT: return emit(h, DML_SYNC_ACTION_SNAPSHOT, e);
      case P_SELECT: return emit(h, DML_SYNC_ACTION_SELECT, e);
      case P_VALIDATE: return emit(h, DML_SYNC_ACTION_VALIDATE_RETAINED, e);
      case P_PREFLIGHT: return emit(h, DML_SYNC_ACTION_PREFLIGHT, e);
      case P_RECOVER: return emit(h, DML_SYNC_ACTION_RECOVER, e);
      case P_RECOVERY_MANIFEST:
        h->manifest_row = (dml_manifest_row){0};
        memcpy(h->manifest_row.sha256, h->selections[0].digest, 32);
        code = emit(h, DML_SYNC_ACTION_PROBE, e);
        h->action.object = DML_CAS_MANIFEST; h->action.rows = &h->manifest_row; h->action.count = 1;
        return code;
      case P_MANIFEST: code = open_manifest(h, e); break;
      case P_MANIFEST_PROBE:
      case P_SOURCE_MANIFEST:
        code = emit(h, DML_SYNC_ACTION_PROBE, e);
        h->action.object = DML_CAS_MANIFEST; h->action.rows = &h->manifest_row; h->action.count = 1;
        return code;
      case P_MANIFEST_STAGE:
        code = emit(h, DML_SYNC_ACTION_STAGE, e);
        h->action.object = DML_CAS_MANIFEST; h->action.rows = &h->manifest_row; h->action.count = 1;
        return code;
      case P_INVENTORY: return emit(h, DML_SYNC_ACTION_INVENTORY, e);
      case P_MATERIALIZE:
        if (h->options.transfer_only || h->options.select_only) { h->phase = P_ROWS; break; }
        return emit(h, DML_SYNC_ACTION_MATERIALIZE, e);
      case P_ROWS:
      case P_SOURCE_ROWS:
      case P_RECOVERY_ROWS:
        code = fill_rows(h, e);
        if (code) break;
        if (!h->row_count) {
          if (h->phase == P_RECOVERY_ROWS) {
            code = reopen_manifest(h, e);
            if (!code) h->phase = P_MATERIALIZE;
          } else h->phase = h->phase == P_SOURCE_ROWS ? P_NEXT_MANIFEST :
              h->push || (h->options.transfer_only && !h->options.verify_source) ? P_NEXT_MANIFEST : P_SOURCE_MANIFEST;
          break;
        }
        if (h->push || h->phase == P_SOURCE_ROWS || h->phase == P_RECOVERY_ROWS) {
          code = emit(h, DML_SYNC_ACTION_PROBE, e);
          h->action.object = DML_CAS_PIECE; h->action.rows = h->rows; h->action.count = h->row_count;
          return code;
        }
        memset(h->available, 0, sizeof(h->available)); h->phase = P_ROW_TRANSFER; break;
      case P_ROW_TRANSFER:
        while (h->row_index < h->row_count) {
          dml_manifest_row *row = &h->rows[h->row_index]; bool exists = false;
          code = local_piece(h, row, &exists, e);
          if (code) break;
          if (h->push && !exists) { code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "captured piece disappeared"); break; }
          if ((h->push && h->available[h->row_index]) || (!h->push && exists)) { h->row_index++; continue; }
          if (h->options.bounded_budget && h->transferred >= h->options.piece_budget) {
            h->paused = true; h->phase = h->options.transfer_only ? P_PAUSED : P_CLOSE; break;
          }
          code = set_path(h, DML_CAS_PIECE, row->sha256, e);
          if (!code) code = emit(h, h->push ? DML_SYNC_ACTION_STAGE : DML_SYNC_ACTION_GET_PIECE, e);
          h->action.object = DML_CAS_PIECE; h->action.rows = row; h->action.count = 1;
          return code;
        }
        if (!code && h->phase == P_ROW_TRANSFER) {
          /* Restore the manifest path after single-piece IO. */
          free(h->path); h->path = h->options.transfer_only ? copy_string(h->manifest_path) :
              object_path(h, DML_CAS_MANIFEST, h->selections[h->selection_index].digest);
          if (!h->path) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "restore manifest path");
          else h->phase = P_ROWS;
        }
        break;
      case P_NEXT_MANIFEST:
        dml_manifest_close(h->manifest); h->manifest = NULL;
        free(h->path); h->path = NULL;
        if (h->push) {
          /* Ordinary per-root manifests only need immutable staging; pieces are
           * enumerated once by the union manifest at selection index zero. */
          if (h->selection_index) { h->selection_index--; h->phase = P_MANIFEST; }
          else h->phase = h->options.transfer_only ? P_DONE : P_PUBLISH;
        } else if (h->options.protocol == DML_ENDPOINT_CAS_STORE && !h->options.transfer_only) {
          if (++h->selection_index < h->selection_count) h->phase = P_MANIFEST;
          else h->phase = P_UNION;
        } else h->phase = h->options.transfer_only ? P_DONE : P_CLOSE;
        break;
      case P_UNION: {
        const char *paths[DML_REF_BATCH_MAX]; char *owned[DML_REF_BATCH_MAX] = {0};
        size_t count = 0;
        /* A scalar pointer may equal its union. Then index zero was fetched. */
        size_t first = h->options.select_only ? 1 : h->selection_count == 1 ? 0 : 1;
        for (size_t i = first; i < h->selection_count; i++) {
          owned[count] = object_path(h, DML_CAS_MANIFEST, h->selections[i].digest);
          if (!owned[count]) { code = fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate union paths"); break; }
          paths[count] = owned[count]; count++;
        }
        char *output = join(h->inventory.directory, "union.dmlm");
        if (!output && !code) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate union output");
        dml_manifest_info info = {0};
        if (!code) code = dml_manifest_union(paths, count, h->directory, output, h->scratch_parent, &info, e);
        if (!code && !h->options.select_only && (memcmp(info.manifest_sha256, h->selections[0].digest, 32) ||
            memcmp(info.stream_sha256, h->selections[0].stream, 32) ||
            info.root_count != h->selections[0].root_count ||
            memcmp(info.roots, h->selections[0].roots, info.root_count*sizeof(dml_object_id))))
          code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "reconstructed union differs from captured selection");
        if (!code && h->options.select_only) code = selection_result(h, &info, e);
        if (output) remove(output);
        free(output); for (size_t i = 0; i < count; i++) free(owned[i]);
        if (!code) h->phase = P_CLOSE;
        break;
      }
      case P_PUBLISH: return emit(h, DML_SYNC_ACTION_PUBLISH, e);
      case P_CLOSE: return emit(h, DML_SYNC_ACTION_CLOSE, e);
      case P_READY: return emit(h, DML_SYNC_ACTION_LOCAL_READY, e);
      case P_PAUSED: return emit(h, DML_SYNC_ACTION_PAUSED, e);
      case P_DONE: return emit(h, DML_SYNC_ACTION_DONE, e);
    }
    if (code) return code;
  }
  return DML_SERVICE_OK;
}
dml_service_code dml_sync_next_action(dml_sync *h, dml_sync_action *out,
                                       dml_service_error *e) {
  if (alias(h, out, sizeof(*out)) || alias(h, e, sizeof(*e)) ||
      overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !out || !zero(out, sizeof(*out)))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "null/dirty action output");
  dml_service_code code = check_operation(h, e);
  if (!code) code = prepare(h, e);
  if (code) {
    /* Even a failed advance may be followed by host cleanup/IO. */
    if (h->inventory.txn) mdb_txn_abort(h->inventory.txn);
    h->inventory.txn = NULL; h->inventory.dirty = 0;
    return code;
  }
  *out = h->action; dml_service_error_clear(e); return DML_SERVICE_OK;
}
static dml_service_code check_captured_manifests(dml_sync *h, dml_service_error *e) {
  /* Receipt lookup precedes all source reads. Once it misses, validate the
   * captured local manifest operands before remote preflight/guard policy. */
  for (size_t i = 0; i < h->selection_count; i++) {
    const selection *s = &h->selections[i];
    char *path = object_path(h, DML_CAS_MANIFEST, s->digest);
    if (!path) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocate captured manifest path");
    dml_manifest *manifest = NULL; dml_manifest_info info = {0};
    dml_service_code code = dml_manifest_open(path, s->digest, &manifest, e);
    if (!code) code = dml_manifest_get_info(manifest, &info, e);
    if (!code && (memcmp(info.stream_sha256, s->stream, 32) || info.root_count != s->root_count ||
        memcmp(info.roots, s->roots, s->root_count*sizeof(dml_object_id))))
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "captured source manifest identity");
    dml_manifest_close(manifest); free(path);
    if (code) return code;
  }
  return DML_SERVICE_OK;
}
static dml_service_code capabilities(dml_sync *h, dml_bytes bytes, dml_service_error *e) {
  dml_service_code code = dml_endpoint_validate_capabilities(h->options.protocol, bytes, e);
  if (code) return code;
  yyjson_doc *doc = parse(bytes);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "capability allocation");
  yyjson_val *root = yyjson_doc_get_root(doc), *features = yyjson_obj_get(root, "features");
  bool force = h->options.protocol == DML_ENDPOINT_CAS_STORE, recovery = false;
  for (size_t i = 0; i < yyjson_arr_size(features); i++) {
    force |= equals(yyjson_arr_get(features, i), "force_push");
    recovery |= equals(yyjson_arr_get(features, i), "reachable_recovery");
  }
  if (h->force && !force) code = fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, "force permission absent before staging");
  yyjson_val *identity = yyjson_obj_get(root, "identity");
  dml_bytes receiver = {(const uint8_t *)yyjson_get_str(identity), yyjson_get_len(identity)};
  if (!code && h->operation)
    code = h->options.lookup_only ? dml_operation_check_binding(h->operation, receiver, span(&h->destination), e) :
        dml_operation_bind(h->operation, receiver, span(&h->destination), e);
  if (!code) h->recovery_allowed = recovery;
  yyjson_doc_free(doc); return code;
}
static dml_service_code record_failure(dml_sync *h, dml_service_code failure,
                                       dml_service_error *e) {
  dml_service_code code = dml_sync_outcome_event(h->outcome,
      failure == DML_SERVICE_CANCELLED ? DML_SYNC_CANCEL : DML_SYNC_TRANSPORT, e);
  if (code) return code;
  if (!h->failure) h->failure = failure;
  h->phase = h->options.transfer_only ? P_DONE : P_CLOSE;
  return DML_SERVICE_OK;
}
static bool event_shape(const dml_sync_event *v) {
  if (v->kind < DML_SYNC_EVENT_COMPLETE || v->kind > DML_SYNC_EVENT_SELECTED ||
      (!v->bytes.data && v->bytes.len) || (!v->etag.data && v->etag.len)) return false;
  if (v->kind != DML_SYNC_EVENT_CAPABILITIES && v->kind != DML_SYNC_EVENT_METADATA &&
      v->kind != DML_SYNC_EVENT_SELECTED &&
      (v->bytes.data || v->bytes.len)) return false;
  if (v->kind != DML_SYNC_EVENT_METADATA && (v->etag.data || v->etag.len)) return false;
  if (v->kind != DML_SYNC_EVENT_AVAILABLE && (v->available || v->count)) return false;
  if (v->kind != DML_SYNC_EVENT_FAILURE && v->kind != DML_SYNC_EVENT_NOT_FOUND && v->failure) return false;
  if (v->failure < DML_SERVICE_OK || v->failure > DML_SERVICE_CORE_ERROR) return false;
  if (v->kind != DML_SYNC_EVENT_CLOSED && (v->close_ack || v->eof || v->exit_ok || v->reaped)) return false;
  return true;
}
dml_service_code dml_sync_accept_event(dml_sync *h, const dml_sync_event *v,
                                        dml_service_error *e) {
  if (alias(h, v, sizeof(*v)) || alias(h, e, sizeof(*e)) ||
      overlap(v, sizeof(*v), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !v) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "null driver event");
  if (alias(h, v->bytes.data, v->bytes.len) || alias(h, v->etag.data, v->etag.len) ||
      alias(h, v->available, v->count <= DML_ENDPOINT_BATCH_MAX ? v->count*sizeof(bool) : 0) ||
      overlap(v->bytes.data, v->bytes.len, e, sizeof(*e)) ||
      overlap(v->etag.data, v->etag.len, e, sizeof(*e)) ||
      overlap(v->available, v->count <= DML_ENDPOINT_BATCH_MAX ? v->count*sizeof(bool) : 0, e, sizeof(*e)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!h->pending || v->sequence != h->action.sequence || !event_shape(v))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "event does not match pending action");
  dml_service_code code = check_operation(h, e);
  if (code) return code;
  if (v->kind == DML_SYNC_EVENT_FAILURE || v->kind == DML_SYNC_EVENT_CANCEL) {
    if (h->phase == P_DONE || h->phase == P_PAUSED || h->finished ||
        (v->kind == DML_SYNC_EVENT_FAILURE && (v->failure <= DML_SERVICE_OK || v->failure > DML_SERVICE_CORE_ERROR)))
      return fail(e, DML_SERVICE_INVALID_ARGUMENT, "invalid host failure event");
    code = record_failure(h, v->kind == DML_SYNC_EVENT_CANCEL ? DML_SERVICE_CANCELLED : v->failure, e);
    if (!code) h->pending = false;
    return code;
  }
  switch (h->action.kind) {
    case DML_SYNC_ACTION_NEGOTIATE:
      if (v->kind != DML_SYNC_EVENT_CAPABILITIES) goto invalid;
      code = capabilities(h, v->bytes, e);
      if (!code) {
        h->selection_index = h->push ? h->selection_count-1 :
            h->options.protocol == DML_ENDPOINT_CAS_STORE && h->selection_count > 1 ? 1 : 0;
        h->phase = h->options.select_only ?
            h->options.protocol == DML_ENDPOINT_CAS_STORE ? P_SNAPSHOT : P_SELECT :
            h->push ? P_LOOKUP : h->options.protocol == DML_ENDPOINT_CAS_STORE ? P_MANIFEST : P_RECOVERY_MANIFEST;
      }
      break;
    case DML_SYNC_ACTION_LOOKUP:
      if (v->failure) goto invalid;
      if (v->kind == DML_SYNC_EVENT_FOUND) { h->historical = true; h->phase = P_CLOSE; }
      else if (v->kind == DML_SYNC_EVENT_NOT_FOUND) {
        if (h->options.lookup_only || h->unknown_saved) {
          h->failure = DML_SERVICE_NOT_FOUND; h->phase = P_CLOSE;
        } else {
          code = check_captured_manifests(h, e);
          if (!code) h->phase = h->options.protocol == DML_ENDPOINT_CAS_STORE ? P_SNAPSHOT : P_PREFLIGHT;
        }
      } else goto invalid;
      break;
    case DML_SYNC_ACTION_SNAPSHOT:
      if (v->kind != DML_SYNC_EVENT_METADATA || h->snapshot) goto invalid;
      {
        dml_cas_snapshot *snapshot = NULL;
        dml_buffer etag = {0};
        code = dml_cas_snapshot_open(v->bytes, v->etag, span(&h->target), &snapshot, e);
        if (!code) code = dml_cas_snapshot_etag(snapshot, &etag, e);
        if (!code) {
          h->snapshot = snapshot; h->etag = etag;
          h->phase = h->options.select_only ? P_SELECT : P_PREFLIGHT;
        } else {
          dml_cas_snapshot_close(snapshot); dml_buffer_free(&etag);
        }
      }
      break;
    case DML_SYNC_ACTION_SELECT:
      if (h->options.protocol == DML_ENDPOINT_CAS_STORE) {
        if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
        code = select_cas(h, e);
      } else {
        if (v->kind != DML_SYNC_EVENT_SELECTED) goto invalid;
        code = selected_repository(h, v->bytes, e);
      }
      break;
    case DML_SYNC_ACTION_VALIDATE_RETAINED:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      h->phase = P_MANIFEST; break;
    case DML_SYNC_ACTION_PREFLIGHT:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      h->phase = h->options.protocol == DML_ENDPOINT_CAS_STORE ? P_VALIDATE : P_MANIFEST; break;
    case DML_SYNC_ACTION_RECOVER:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      dml_manifest_close(h->manifest); h->manifest = NULL;
      h->phase = P_MANIFEST; break;
    case DML_SYNC_ACTION_GET_MANIFEST:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      {
        bool exists = false; uint64_t size = 0;
        code = file_size(h->path, &exists, &size, e);
        if (!code && !exists) code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "manifest IO made no progress");
        if (!code) h->phase = P_MANIFEST;
      }
      break;
    case DML_SYNC_ACTION_MATERIALIZE:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      h->phase = P_ROWS; break;
    case DML_SYNC_ACTION_PROBE:
      if (v->kind != DML_SYNC_EVENT_AVAILABLE || !v->available || v->count != h->action.count ||
          v->count > DML_ENDPOINT_BATCH_MAX) goto invalid;
      if (h->phase == P_RECOVERY_MANIFEST || h->phase == P_RECOVERY_ROWS) {
        bool missing = false;
        for (size_t i = 0; i < v->count; i++) missing |= !v->available[i];
        if (missing) {
          if (!h->recovery_allowed || h->recovery_used)
            return fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, "missing source staging requires exact-root recovery grant");
          h->recovery_used = true; h->phase = P_RECOVER;
        } else if (h->phase == P_RECOVERY_MANIFEST) h->phase = P_MANIFEST;
      } else if (h->phase == P_MANIFEST_PROBE) h->phase = v->available[0] ?
          h->selection_index ? P_NEXT_MANIFEST : P_INVENTORY : P_MANIFEST_STAGE;
      else if (h->phase == P_SOURCE_MANIFEST) {
        if (!v->available[0]) return fail(e, DML_SERVICE_INTEGRITY_ERROR, "missing selected source manifest");
        code = reopen_manifest(h, e);
        if (!code) h->phase = P_SOURCE_ROWS;
      } else if (h->phase == P_SOURCE_ROWS) {
        for (size_t i = 0; i < v->count; i++) if (!v->available[i])
          return fail(e, DML_SERVICE_INTEGRITY_ERROR, "missing selected source piece");
      } else if (h->phase == P_ROWS) {
        memcpy(h->available, v->available, v->count*sizeof(bool));
        h->row_index = 0; h->phase = P_ROW_TRANSFER;
      } else goto invalid;
      break;
    case DML_SYNC_ACTION_STAGE:
      if (v->kind == DML_SYNC_EVENT_ATTEMPT) {
        if (h->options.protocol != DML_ENDPOINT_CAS_STORE || h->stage_pending) goto invalid;
        code = dml_sync_outcome_event(h->outcome, DML_SYNC_MUTATION_ATTEMPT, e);
        if (!code) h->stage_pending = true;
        return code;
      }
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      if (h->stage_pending) {
        code = dml_sync_outcome_event(h->outcome, DML_SYNC_REPLY_ACK, e);
        if (code) return code;
        h->stage_pending = false;
      }
      if (h->phase == P_MANIFEST_STAGE) h->phase = h->selection_index ? P_NEXT_MANIFEST : P_INVENTORY;
      else if (h->phase == P_ROW_TRANSFER) { h->transferred++; h->row_index++; }
      else goto invalid;
      break;
    case DML_SYNC_ACTION_GET_PIECE:
      if (v->kind != DML_SYNC_EVENT_COMPLETE || h->phase != P_ROW_TRANSFER) goto invalid;
      code = dml_manifest_check_piece(h->path, &h->rows[h->row_index], e);
      if (!code) { h->transferred++; h->row_index++; }
      break;
    case DML_SYNC_ACTION_INVENTORY:
      if (v->kind != DML_SYNC_EVENT_COMPLETE) goto invalid;
      h->phase = P_ROWS; break;
    case DML_SYNC_ACTION_PUBLISH:
      if (v->kind == DML_SYNC_EVENT_FOUND && !h->attempted) {
        /* A matching receipt may appear after the initial read-only lookup.
         * Historical acknowledgment is not a new mutation attempt. */
        h->historical = true; h->phase = P_CLOSE; break;
      }
      if (v->kind == DML_SYNC_EVENT_ATTEMPT) {
        if (h->attempted || h->unknown_saved) goto invalid;
        if (h->operation) code = dml_operation_attempt(h->operation, e);
        if (!code && h->operation) code = dml_operation_unknown(h->operation, e);
        if (!code) code = dml_sync_outcome_event(h->outcome, DML_SYNC_MUTATION_ATTEMPT, e);
        if (!code) { h->attempted = true; h->action.attempted = true; }
        return code;
      }
      if (!h->attempted || (v->kind != DML_SYNC_EVENT_COMPLETE && v->kind != DML_SYNC_EVENT_NOT_FOUND)) goto invalid;
      code = dml_sync_outcome_event(h->outcome, v->kind == DML_SYNC_EVENT_COMPLETE ?
          DML_SYNC_REPLY_ACK : DML_SYNC_REPLY_REJECT, e);
      if (!code) {
        if (v->kind == DML_SYNC_EVENT_NOT_FOUND)
          h->failure = v->failure ? v->failure : DML_SERVICE_CONFLICT;
        else h->publication_ack = true;
        h->phase = P_CLOSE;
      }
      break;
    case DML_SYNC_ACTION_CLOSE:
      if (v->kind == DML_SYNC_EVENT_CLOSED) {
        if (h->closed || !v->reaped) goto invalid;
        dml_sync_outcome_info info = {0};
        code = dml_sync_outcome_inspect(h->outcome, &info, e);
        if (!code && !info.failure) code = dml_sync_outcome_event(h->outcome, DML_SYNC_CLOSE_REQUEST, e);
        if (!code && !info.failure) code = dml_sync_outcome_event(h->outcome,
            v->close_ack ? DML_SYNC_CLOSE_ACK : DML_SYNC_CLOSE_FAILED, e);
        if (!code && v->eof) code = dml_sync_outcome_event(h->outcome, DML_SYNC_EOF, e);
        if (!code) code = dml_sync_outcome_event(h->outcome, v->exit_ok ? DML_SYNC_EXIT_OK : DML_SYNC_EXIT_FAILED, e);
        if (!code) h->closed = true;
        return code;
      }
      if (v->kind != DML_SYNC_EVENT_FINISH || !h->closed || h->finished) goto invalid;
      code = dml_sync_outcome_event(h->outcome, DML_SYNC_FINISH, e);
      if (!code) {
        dml_sync_outcome_info info = {0}; code = dml_sync_outcome_inspect(h->outcome, &info, e);
        if (!code) {
          h->finished = true;
          if (!h->failure) h->failure = info.failure;
          if (!h->failure && h->push && h->operation && !h->options.lookup_only &&
              (h->historical || (h->publication_ack && info.outcome == DML_SYNC_ACKNOWLEDGED))) {
            if (h->historical && !h->attempted) code = dml_operation_attempt(h->operation, e);
            /* Finalized remote evidence survives local marker failure. Never
             * authorize LOCAL_READY when persistence failed, or retry FINISH. */
            h->action.outcome = info.outcome;
            h->action.acknowledged = true;
#ifdef DML_DRIVER_TEST_ALLOCATOR
            extern dml_service_code dml_driver_test_acknowledge(
                dml_operation_handle *, dml_service_error *);
            if (!code) code = dml_driver_test_acknowledge(h->operation, e);
#else
            if (!code) code = dml_operation_acknowledge(h->operation, e);
#endif
          }
          if (!code && h->paused && h->operation) code = dml_operation_pause(h->operation, e);
          if (code) {
            h->failure = code;
            h->action.kind = DML_SYNC_ACTION_DONE;
            h->action.failure = code;
          }
          h->phase = h->failure ? P_DONE : h->paused ? P_PAUSED : P_READY;
        }
      }
      break;
    case DML_SYNC_ACTION_LOCAL_READY:
      if (v->kind == DML_SYNC_EVENT_ATTEMPT && !h->push && !h->options.select_only) {
        if (h->local_attempted) goto invalid;
        if (h->operation) code = dml_operation_attempt(h->operation, e);
        if (!code && h->operation) code = dml_operation_unknown(h->operation, e);
        if (!code) h->local_attempted = true;
        return code;
      }
      if (v->kind != DML_SYNC_EVENT_INTEGRATED ||
          (h->operation && !h->push && !h->local_attempted)) goto invalid;
      if (h->operation && !h->options.lookup_only)
        code = dml_operation_complete(h->operation, e);
      if (!code) { h->local_ready = true; h->phase = P_DONE; }
      break;
    case DML_SYNC_ACTION_DONE:
    case DML_SYNC_ACTION_PAUSED: goto invalid;
  }
  if (code) return code;
  h->pending = false; dml_service_error_clear(e); return DML_SERVICE_OK;
invalid:
  return fail(e, DML_SERVICE_INVALID_ARGUMENT, "event kind/order does not match action");
}

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif
#include "endpoint_json.h"
#include "fs_identity.h"
#include "sha256.h"

struct dml_endpoint {
  dml_endpoint_options options;
  char *path, *directory, *temporary, *target;
  dml_buffer identity, reply;
  bool negotiated, closed, after_reply_close;
  FILE *payload;
  uint64_t remaining, payload_size;
  bool receiving, temporary_owned;
  uint8_t digest[32], block[DML_ENDPOINT_BLOCK_MAX];
  dml_sha256_context hash;
  dml_endpoint_action_kind action;
};
#ifdef DML_ENDPOINT_TEST_LIMITS
#define EP_LIST_MAX 4096u
#else
#define EP_LIST_MAX DML_ENDPOINT_LIST_MAX
#endif
static atomic_uint serial;
static char *join_path(const char *a, const char *b) {
  size_t an = strlen(a), bn = strlen(b);
  if (an > SIZE_MAX - bn - 2)
    return NULL;
  char *out = ep_malloc(an + bn + 2);
  if (out) {
    memcpy(out, a, an);
    out[an] = '/';
    memcpy(out + an + 1, b, bn + 1);
  }
  return out;
}
#ifdef _WIN32
static bool wide_path(const char *path, wchar_t out[32768]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out,
                             32768) != 0;
}
static FILE *open_path(const char *path, const char *mode) {
  wchar_t p[32768], m[16];
  if (!wide_path(path, p)) {
    errno = EINVAL;
    return NULL;
  }
  size_t n = strlen(mode);
  for (size_t i = 0; i <= n; ++i)
    m[i] = (wchar_t)mode[i];
  return _wfopen(p, m);
}
static int remove_path(const char *path) {
  wchar_t p[32768];
  return wide_path(path, p) ? _wremove(p) : -1;
}
static int mkdir_path(const char *path) {
  wchar_t p[32768];
  return wide_path(path, p) ? _wmkdir(p) : -1;
}
static int link_path(const char *from, const char *to) {
  wchar_t f[32768], t[32768];
  if (!wide_path(from, f) || !wide_path(to, t))
    return -1;
  if (CreateHardLinkW(t, f, NULL))
    return 0;
  errno = GetLastError() == ERROR_ALREADY_EXISTS ? EEXIST : EIO;
  return -1;
}
#define file_sync(f) _commit(_fileno(f))
#else
#define open_path fopen
#define remove_path remove
#define mkdir_path(p) mkdir((p), 0700)
#define link_path link
#define file_sync(f) fsync(fileno(f))
#endif
static dml_service_code storage(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_CORE_ERROR, DML_STORAGE_ERROR, errno,
                          "endpoint.file", detail);
}
static dml_service_code core_code(dml_status status, dml_error *cause,
                                  dml_service_error *error) {
  if (status == DML_OK)
    return DML_SERVICE_OK;
  if (!cause->code)
    cause->code = status;
  if (status == DML_INVALID_BOUNDS)
    return dml_service_fail(error, DML_SERVICE_INVALID_BOUNDS, status, 0,
                            "endpoint.bounds", "reply envelope bound");
  return dml_service_from_core(error, cause, "endpoint.repository", false);
}
static void discard_payload(dml_endpoint *h) {
  if (h->payload)
    fclose(h->payload);
  h->payload = NULL;
  if (h->temporary && h->temporary_owned)
    remove_path(h->temporary);
  free(h->temporary);
  free(h->target);
  h->temporary = NULL;
  h->target = NULL;
  h->remaining = 0;
  h->receiving = false;
  h->temporary_owned = false;
}
void dml_endpoint_destroy(dml_endpoint *h) {
  if (!h)
    return;
  discard_payload(h);
  dml_buffer_free(&h->reply);
  dml_buffer_free(&h->identity);
  free(h->directory);
  free(h->path);
  free(h);
}
static dml_service_code sync_directory(const char *path, dml_service_error *e) {
  dml_fs_handle directory;
  dml_fs_init(&directory);
  dml_service_code code = dml_fs_open(path, false, &directory, e);
  if (!code)
    code = dml_fs_sync(&directory, e);
  dml_fs_close(&directory);
  return code;
}
static dml_service_code ensure_directory(dml_endpoint *h,
                                         dml_service_error *e) {
  if (mkdir_path(h->directory) != 0 && errno != EEXIST)
    return storage(e, "staging directory");
  for (size_t i = 0; i < 2; ++i) {
    char *p = join_path(h->directory, i ? "manifests" : "pieces");
    if (!p)
      return ep_fail(e, DML_SERVICE_RESOURCE_ERROR, "path allocation");
    int result = mkdir_path(p);
    if (result != 0 && errno != EEXIST) {
      free(p);
      return storage(e, "staging kind directory");
    }
    dml_service_code code = sync_directory(p, e);
    free(p);
    if (code)
      return code;
  }
  dml_service_code code = sync_directory(h->directory, e);
  if (!code)
    code = sync_directory(h->path, e);
  return code;
}
static char *artifact_path(dml_endpoint *h, yyjson_val *kind,
                           yyjson_val *digest) {
  char *dir = join_path(h->directory, yyjson_get_str(kind));
  if (!dir)
    return NULL;
  char *path = join_path(dir, yyjson_get_str(digest));
  free(dir);
  return path;
}
static char *unique_path(dml_endpoint *h, const char *prefix) {
  char name[100];
#ifdef _WIN32
  unsigned process = (unsigned)GetCurrentProcessId();
#else
  unsigned process = (unsigned)getpid();
#endif
  snprintf(name, sizeof(name), "%s%08x%08x%08x", prefix, process,
           (unsigned)time(NULL), atomic_fetch_add(&serial, 1));
  return join_path(h->directory, name);
}
/* Reuse native no-follow authority, then transfer its opened file to the
 * bounded stdio payload bridge. No Python path/type policy is retained. */
static dml_service_code open_staged(const char *path, FILE **out,
                                    dml_service_error *error) {
  char *parent = ep_malloc(strlen(path) + 1);
  if (!parent)
    return ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "staged parent");
  strcpy(parent, path);
  char *slash = strrchr(parent, '/');
  if (!slash) {
    free(parent);
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT, "staged path");
  }
  *slash = 0;
  const char *name = path + (slash - parent) + 1;
  dml_fs_handle directory;
  dml_fs_init(&directory);
  dml_fs_metadata info = {0};
  dml_fs_file file;
  bool opened = false;
  dml_service_code code = dml_fs_open(parent, false, &directory, error);
  if (!code)
    code = dml_fs_stat(&directory, name, &info, error);
  if (!code && info.type != DML_FS_FILE)
    code = ep_fail(error, DML_SERVICE_INTEGRITY_ERROR, "staged file type");
  if (!code) {
    code = dml_fs_file_open(&directory, name, &info, &file, error);
    opened = !code;
  }
  if (!code) {
#ifdef _WIN32
    int fd = _open_osfhandle((intptr_t)file.native, _O_RDONLY | _O_BINARY);
    if (fd < 0)
      code = storage(error, "staged descriptor");
    else {
      opened = false;
      *out = _fdopen(fd, "rb");
      if (!*out) {
        _close(fd);
        code = storage(error, "staged stream");
      }
    }
#else
    *out = fdopen(file.native, "rb");
    if (!*out)
      code = storage(error, "staged stream");
    else
      opened = false;
#endif
  }
  if (opened)
    dml_fs_file_close(&file);
  dml_fs_close(&directory);
  free(parent);
  return code;
}
static dml_service_code file_check(const char *path, uint64_t maximum,
                                   yyjson_val *size, const uint8_t digest[32],
                                   bool *present, uint64_t *length,
                                   dml_service_error *e) {
  FILE *f = NULL;
  dml_service_code opened = open_staged(path, &f, e);
  if (opened == DML_SERVICE_NOT_FOUND) {
    *present = false;
    dml_service_error_clear(e);
    return DML_SERVICE_OK;
  }
  if (opened)
    return opened;
  dml_sha256_context hash;
  dml_sha256_init(&hash);
  uint8_t block[65536], actual[32];
  uint64_t total = 0, expected = 0;
  bool has_size = ep_uint(size, &expected);
  dml_service_code code = DML_SERVICE_OK;
  for (;;) {
    size_t n = fread(block, 1, sizeof(block), f);
    if (n) {
      if (total > maximum - n) {
        code = ep_fail(e, DML_SERVICE_INTEGRITY_ERROR, "staged length");
        break;
      }
      total += n;
      dml_sha256_update(&hash, block, n);
    }
    if (n < sizeof(block)) {
      if (ferror(f))
        code = storage(e, "staged read");
      break;
    }
  }
  if (fclose(f) != 0 && !code)
    code = storage(e, "staged close");
  dml_sha256_final(&hash, actual);
  if (!code && ((has_size && total != expected) || memcmp(actual, digest, 32)))
    code = ep_fail(e, DML_SERVICE_INTEGRITY_ERROR, "staged digest/size");
  if (!code) {
    *present = true;
    if (length)
      *length = total;
  }
  return code;
}
static dml_service_code repo_open(dml_endpoint *h, bool readonly,
                                  dml_repo **out, dml_service_error *error) {
  dml_error e = {0};
  dml_repo_options options = {false, h->options.map_size};
  dml_status s = readonly ? dml_repo_open_readonly(h->path, out, &e)
                          : dml_repo_open(h->path, &options, out, &e);
  return core_code(s, &e, error);
}
dml_service_code dml_endpoint_create(const dml_endpoint_options *o,
                                     dml_endpoint **out,
                                     dml_service_error *error) {
  if (!o || !out || ep_overlap(o, sizeof(*o), out, sizeof(*out)) ||
      ep_overlap(o, sizeof(*o), error, sizeof(*error)) ||
      ep_overlap(out, sizeof(*out), error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (o->path &&
      (ep_overlap(o->path, strlen(o->path) + 1, out, sizeof(*out)) ||
       ep_overlap(o->path, strlen(o->path) + 1, error, sizeof(*error))))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (*out || !o->path || !*o->path || o->grants & ~DML_ENDPOINT_ALL_GRANTS ||
      (o->protocol != DML_ENDPOINT_SSH &&
       o->protocol != DML_ENDPOINT_REPOSITORY) ||
      (o->receipt_ttl_seconds && !(o->grants & DML_ENDPOINT_RECEIPT_EXPIRY)))
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT, "endpoint options");
  dml_endpoint *h = ep_malloc(sizeof(*h));
  if (!h)
    return ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "endpoint allocation");
  memset(h, 0, sizeof(*h));
  h->options = *o;
  h->path = ep_malloc(strlen(o->path) + 1);
  if (h->path)
    strcpy(h->path, o->path);
  h->directory =
      h->path ? join_path(h->path, ".dml-incremental-sync-v1") : NULL;
  h->options.path = h->path;
  dml_service_code code =
      (!h->path || !h->directory)
          ? ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "path allocation")
          : dml_operation_path_identity(h->path, true, &h->identity, error);
  if (code) {
    dml_endpoint_destroy(h);
    return code;
  }
  *out = h;
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
static yyjson_mut_val *caps(dml_endpoint *h, yyjson_mut_doc *doc) {
  yyjson_mut_val *v = yyjson_mut_obj(doc),
                 *limits = h->options.protocol == DML_ENDPOINT_SSH
                               ? v
                               : yyjson_mut_obj(doc),
                 *features = yyjson_mut_arr(doc), *refs = yyjson_mut_arr(doc);
  bool ok = v && limits && features && refs &&
            ep_put(doc, v, "identity",
                   yyjson_mut_strncpy(doc, (const char *)h->identity.data,
                                      h->identity.len));
  if (h->options.protocol == DML_ENDPOINT_SSH)
    ok = ok &&
         yyjson_mut_obj_add_str(doc, v, "profile", "dml-incremental-sync-v1") &&
         yyjson_mut_obj_add_str(doc, v, "inventory_scope", "typed-sha256");
  else
    ok = ok &&
         yyjson_mut_obj_add_str(doc, v, "protocol", "dml-remote-adapter-v1") &&
         yyjson_mut_obj_add_str(doc, v, "mode", "repository") &&
         ep_put(doc, v, "limits", limits);
  ok =
      ok &&
      yyjson_mut_obj_add_uint(doc, limits, "piece_max",
                              (UINT64_C(16) << 20) + 24) &&
      yyjson_mut_obj_add_uint(doc, limits, "manifest_max", UINT64_C(2) << 30) &&
      yyjson_mut_obj_add_uint(doc, limits, "count_max", 16777216) &&
      yyjson_mut_obj_add_uint(doc, limits, "total_max", UINT64_C(1) << 40) &&
      yyjson_mut_obj_add_uint(doc, limits, "batch_max", 256);
  const char *base[] = {"has_batch", "list_heads", "push_receipts",
                        "atomic_batch"};
  for (size_t i = 0; i < 4 && ok; ++i)
    ok = yyjson_mut_arr_add_str(doc, features, base[i]);
  const char *optional[] = {
      "force_push", "receipt_expiry", "reachable_recovery", "head_delete",
      "tag_delete", "native_gc",      "staging_admin"};
  for (size_t i = 0; i < 7 && ok; ++i)
    if (h->options.grants & (1u << i))
      ok = yyjson_mut_arr_add_str(doc, features, optional[i]);
  ok = ok && yyjson_mut_arr_add_str(doc, refs, "head") &&
       yyjson_mut_arr_add_str(doc, refs, "tag") &&
       ep_put(doc, v, "features", features) &&
       ep_put(doc, v, "ref_kinds", refs);
  return ok ? v : NULL;
}
static bool required_grant(dml_endpoint *h, yyjson_val *request) {
  yyjson_val *op = GET(request, "op");
  unsigned grant = 0;
  if (ep_eq(op, "gc_inspect") || ep_eq(op, "gc_collect"))
    grant = DML_ENDPOINT_GC;
  if (ep_eq(op, "staging_inspect") || ep_eq(op, "staging_cleanup"))
    grant = DML_ENDPOINT_STAGING;
  if (ep_eq(op, "recover_select"))
    grant = DML_ENDPOINT_RECOVERY;
  if (ep_eq(op, "prune_receipts_older_than"))
    grant = DML_ENDPOINT_RECEIPT_EXPIRY;
  if (ep_eq(op, "delete_head"))
    grant = DML_ENDPOINT_HEAD_DELETE;
  if (ep_eq(op, "delete_tag"))
    grant = DML_ENDPOINT_TAG_DELETE;
  yyjson_val *rows = GET(GET(request, "intent"), "updates");
  for (size_t i = 0; i < yyjson_arr_size(rows); ++i) {
    yyjson_val *r = yyjson_arr_get(rows, i);
    if (ep_eq(GET(r, "op"), "force_put"))
      grant |= DML_ENDPOINT_FORCE;
    if (ep_eq(GET(r, "op"), "delete"))
      grant |= ep_eq(GET(r, "kind"), "tag") ? DML_ENDPOINT_TAG_DELETE
                                            : DML_ENDPOINT_HEAD_DELETE;
  }
  return (h->options.grants & grant) == grant;
}
typedef struct {
  yyjson_mut_doc *doc;
  yyjson_mut_val *value;
  bool failed;
  size_t bytes;
} list_context;
static dml_status ref_visit(void *context, dml_bytes name,
                            const dml_object_id *id, dml_error *error) {
  (void)error;
  list_context *c = context;
  size_t added = name.len + 37 + (yyjson_mut_obj_size(c->value) ? 1 : 0);
  if (added > EP_LIST_MAX - c->bytes)
    return DML_INVALID_BOUNDS;
  c->bytes += added;
  yyjson_mut_val *key = yyjson_mut_strncpy(c->doc, (const char *)name.data,
                                           name.len),
                 *value = ep_hex_value(c->doc, id->bytes, 16);
  if (!key || !value || !yyjson_mut_obj_add(c->value, key, value)) {
    c->failed = true;
    return DML_OUT_OF_MEMORY;
  }
  return DML_OK;
}
static yyjson_mut_val *update_json(yyjson_mut_doc *doc,
                                   const dml_push_receipt_update *r) {
  yyjson_mut_val *v = yyjson_mut_obj(doc);
  return v &&
                 yyjson_mut_obj_add_str(doc, v, "kind",
                                        r->kind == DML_REF_HEAD ? "head"
                                                                : "tag") &&
                 ep_put(doc, v, "name",
                        yyjson_mut_strncpy(doc, (const char *)r->name.data,
                                           r->name.len)) &&
                 yyjson_mut_obj_add_str(doc, v, "op",
                                        r->op == DML_REF_PUT ? "put"
                                        : r->op == DML_REF_FORCE_PUT
                                            ? "force_put"
                                            : "delete") &&
                 ep_put(doc, v, "expected",
                        r->expected_present
                            ? ep_hex_value(doc, r->expected.bytes, 16)
                            : yyjson_mut_null(doc)) &&
                 ep_put(doc, v, "target",
                        r->target_present
                            ? ep_hex_value(doc, r->target.bytes, 16)
                            : yyjson_mut_null(doc))
             ? v
             : NULL;
}
static yyjson_mut_val *receipt_json(yyjson_mut_doc *doc, dml_bytes name,
                                    dml_bytes bytes, dml_error *error) {
  dml_push_receipt_view *view = NULL;
  dml_push_receipt_info info = {0};
  if (dml_push_receipt_view_open(bytes, &view, error) != DML_OK)
    return NULL;
  dml_status s = dml_push_receipt_view_info(view, &info, error);
  yyjson_mut_val *v = yyjson_mut_obj(doc), *updates = yyjson_mut_arr(doc),
                 *roots = yyjson_mut_arr(doc);
  bool ok = s == DML_OK && v && updates && roots;
  size_t position = 0;
  bool found = false;
  dml_push_receipt_update row = {0};
  while (ok) {
    s = dml_push_receipt_view_next(view, &position, &row, &found, error);
    if (s != DML_OK) {
      ok = false;
      break;
    }
    if (!found)
      break;
    yyjson_mut_val *one = update_json(doc, &row);
    ok = one && yyjson_mut_arr_add_val(updates, one);
  }
  for (size_t i = 0; ok && i < info.root_count; ++i) {
    yyjson_mut_val *one = ep_hex_value(doc, info.roots[i].bytes, 16);
    ok = one && yyjson_mut_arr_add_val(roots, one);
  }
  char *token = ep_malloc(bytes.len * 2 + 1);
  if (!token)
    ok = false;
  if (token)
    for (size_t i = 0; i < bytes.len; ++i) {
      token[i * 2] = "0123456789abcdef"[bytes.data[i] >> 4];
      token[i * 2 + 1] = "0123456789abcdef"[bytes.data[i] & 15];
    }
  ok = ok && yyjson_mut_obj_add_str(doc, v, "profile", "dml-push-receipt-v1") &&
       ep_put(doc, v, "operation_id",
              yyjson_mut_strncpy(doc, (const char *)name.data, name.len)) &&
       yyjson_mut_obj_add_uint(doc, v, "created_at", info.created_at) &&
       ep_put(doc, v, "updates", updates) && ep_put(doc, v, "roots", roots) &&
       ep_put(doc, v, "updates_sha256",
              ep_hex_value(doc, info.updates_sha256, 32)) &&
       ep_put(doc, v, "stream_sha256",
              ep_hex_value(doc, info.stream_sha256, 32)) &&
       ep_put(doc, v, "token", yyjson_mut_strncpy(doc, token, bytes.len * 2));
  free(token);
  dml_push_receipt_view_close(&view);
  return ok ? v : NULL;
}
static dml_status receipt_visit(void *context, dml_bytes name,
                                dml_bytes receipt, dml_error *error) {
  list_context *c = context;
  yyjson_mut_val *v = receipt_json(c->doc, name, receipt, error);
  if (!v) {
    c->failed = true;
    return error && error->code ? error->code : DML_OUT_OF_MEMORY;
  }
  dml_buffer encoded = {0};
  dml_service_code code = ep_encode(v, DML_ENDPOINT_ADMIN_MAX, &encoded, NULL);
  if (code) {
    dml_buffer_free(&encoded);
    return code == DML_SERVICE_INVALID_BOUNDS ? DML_INVALID_BOUNDS
                                              : DML_OUT_OF_MEMORY;
  }
  size_t added = encoded.len + (yyjson_mut_arr_size(c->value) ? 1 : 0);
  dml_buffer_free(&encoded);
  if (added > EP_LIST_MAX - c->bytes)
    return DML_INVALID_BOUNDS;
  c->bytes += added;
  if (!yyjson_mut_arr_add_val(c->value, v)) {
    c->failed = true;
    return DML_OUT_OF_MEMORY;
  }
  return DML_OK;
}
static bool read_updates(yyjson_val *rows, dml_ref_update updates[256],
                         dml_object_id expected[256],
                         dml_object_id target[256]) {
  for (size_t i = 0; i < yyjson_arr_size(rows); ++i) {
    yyjson_val *r = yyjson_arr_get(rows, i);
    dml_ref_update *u = &updates[i];
    memset(u, 0, sizeof(*u));
    u->kind = ep_eq(GET(r, "kind"), "head") ? DML_REF_HEAD : DML_REF_TAG;
    u->name = ep_bytes(GET(r, "name"));
    u->op = ep_eq(GET(r, "op"), "put")      ? DML_REF_PUT
            : ep_eq(GET(r, "op"), "delete") ? DML_REF_DELETE
                                            : DML_REF_FORCE_PUT;
    if (ep_hex(GET(r, "expected"), 32)) {
      ep_unhex(GET(r, "expected"), expected[i].bytes);
      u->expected = &expected[i];
    }
    if (ep_hex(GET(r, "target"), 32)) {
      ep_unhex(GET(r, "target"), target[i].bytes);
      u->target = &target[i];
    }
  }
  return true;
}
static yyjson_mut_val *batch_result(yyjson_mut_doc *doc,
                                    const dml_ref_update *updates, size_t n) {
  yyjson_mut_val *v = yyjson_mut_obj(doc), *heads = yyjson_mut_obj(doc),
                 *tags = yyjson_mut_obj(doc);
  bool ok = v && heads && tags && ep_put(doc, v, "heads", heads) &&
            ep_put(doc, v, "tags", tags);
  for (size_t i = 0; ok && i < n; ++i)
    if (updates[i].target) {
      yyjson_mut_val *k = yyjson_mut_strncpy(doc,
                                             (const char *)updates[i].name.data,
                                             updates[i].name.len),
                     *id = ep_hex_value(doc, updates[i].target->bytes, 16);
      ok = k && id &&
           yyjson_mut_obj_add(updates[i].kind == DML_REF_HEAD ? heads : tags, k,
                              id);
    }
  return ok ? v : NULL;
}
static yyjson_mut_val *
pointer(yyjson_mut_doc *doc, const dml_manifest_info *info, const char *kind) {
  yyjson_mut_val *v = yyjson_mut_obj(doc);
  bool ok =
      v && info->root_count == 1 &&
      ep_put(doc, v, "root", ep_hex_value(doc, info->roots[0].bytes, 16)) &&
      ep_put(doc, v, "manifest_sha256",
             ep_hex_value(doc, info->manifest_sha256, 32)) &&
      ep_put(doc, v, "stream_sha256",
             ep_hex_value(doc, info->stream_sha256, 32));
  if (kind)
    ok = ok && yyjson_mut_obj_add_str(doc, v, "ref_kind", kind);
  return ok ? v : NULL;
}
static yyjson_mut_val *capture_json(yyjson_mut_doc *doc,
                                    const dml_capture_result *captured,
                                    const dml_ref_update *updates,
                                    size_t count) {
  yyjson_mut_val *v = yyjson_mut_obj(doc), *roots = yyjson_mut_arr(doc),
                 *pointers = yyjson_mut_arr(doc);
  bool ok =
      v && roots && pointers && ep_put(doc, v, "roots", roots) &&
      ep_put(doc, v, "pointers", pointers) &&
      ep_put(doc, v, "manifest_sha256",
             ep_hex_value(doc, captured->union_manifest.manifest_sha256, 32)) &&
      ep_put(doc, v, "stream_sha256",
             ep_hex_value(doc, captured->union_manifest.stream_sha256, 32));
  for (size_t i = 0; ok && i < captured->union_manifest.root_count; ++i) {
    yyjson_mut_val *id =
        ep_hex_value(doc, captured->union_manifest.roots[i].bytes, 16);
    ok = id && yyjson_mut_arr_add_val(roots, id);
  }
  for (size_t kind = 0; ok && kind < 2; ++kind)
    for (size_t i = 0; ok && i < captured->per_root_count; ++i) {
      const dml_manifest_info *one = &captured->per_root[i];
      bool needed = false;
      for (size_t j = 0; j < count; ++j)
        if (updates[j].kind == (dml_ref_kind)kind && updates[j].target &&
            !memcmp(updates[j].target->bytes, one->roots[0].bytes, 16))
          needed = true;
      if (needed) {
        yyjson_mut_val *p = pointer(doc, one, kind ? "tag" : "head");
        ok = p && yyjson_mut_arr_add_val(pointers, p);
      }
    }
  return ok ? v : NULL;
}
static dml_service_code capture_request(dml_endpoint *h, yyjson_val *request,
                                        yyjson_mut_doc *doc,
                                        yyjson_mut_val **out,
                                        dml_service_error *error) {
  yyjson_val *op = GET(request, "op"), *rows = GET(request, "updates");
  bool batch = yyjson_is_arr(rows), recovery = ep_eq(op, "recover_select");
  dml_ref_update updates[256];
  dml_object_id expected[256], target[256], root;
  size_t count = batch ? yyjson_arr_size(rows) : 1;
  dml_export_selection selections[256];
  dml_object_id roots[256];
  size_t root_count = 0;
  if (batch)
    read_updates(rows, updates, expected, target);
  else {
    ep_unhex(GET(request, "root"), root.bytes);
    updates[0] =
        (dml_ref_update){.kind = (ep_eq(op, "select_tag") ||
                                  ep_eq(GET(request, "ref_kind"), "tag"))
                                     ? DML_REF_TAG
                                     : DML_REF_HEAD,
                         .name = ep_bytes(GET(request, "ref")),
                         .target = &root};
  }
  for (size_t i = 0; i < count; ++i) {
    roots[root_count++] = *updates[i].target;
    selections[i] = (dml_export_selection){updates[i].kind, updates[i].name,
                                           updates[i].target};
  }
  dml_export_options options = {roots, root_count, recovery ? NULL : selections,
                                recovery ? 0 : count, recovery};
  dml_service_code code = ensure_directory(h, error);
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error e = {0};
  if (!code)
    code = repo_open(h, false, &repo, error);
  if (!code)
    code = core_code(dml_txn_begin(repo, DML_TXN_READ, &txn, &e), &e, error);
  dml_capture_result *result = NULL;
  if (!code) {
    result = ep_malloc(sizeof(*result));
    if (!result)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "capture allocation");
    else
      memset(result, 0, sizeof(*result));
  }
  if (!code)
    code = dml_manifest_capture(txn, h->directory, NULL, &options, batch,
                                result, error);
  if (!code && recovery) {
    uint8_t stream[32], manifest[32];
    ep_unhex(GET(request, "stream_sha256"), stream);
    ep_unhex(GET(request, "manifest_sha256"), manifest);
    if (memcmp(stream, result->union_manifest.stream_sha256, 32) ||
        memcmp(manifest, result->union_manifest.manifest_sha256, 32))
      code = ep_fail(error, DML_SERVICE_CONFLICT, "changed recovery selection");
  }
  if (!code) {
    *out = batch ? capture_json(doc, result, updates, count)
                 : pointer(doc, &result->union_manifest, NULL);
    if (!*out)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR,
                     "selection JSON allocation");
  }
  free(result);
  if (txn)
    dml_txn_abort(&txn);
  if (repo)
    dml_repo_close(&repo, NULL);
  return code;
}
static dml_service_code publication(dml_endpoint *h, yyjson_val *request,
                                    yyjson_mut_doc *doc, yyjson_mut_val **out,
                                    dml_service_error *error) {
  yyjson_val *intent = GET(request, "intent"), *rows = GET(intent, "updates"),
             *op = GET(request, "op");
  if (!ep_eq(GET(intent, "action"), "push") ||
      (!ep_eq(op, "publish_batch") && !ep_eq(op, "lookup_batch") &&
       (yyjson_arr_size(rows) != 1 ||
        !ep_hex(GET(yyjson_arr_get(rows, 0), "target"), 32))))
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT, "publication intent");
  dml_ref_update updates[256];
  dml_object_id expected[256], target[256];
  read_updates(rows, updates, expected, target);
  size_t n = yyjson_arr_size(rows);
  dml_repo *repo = NULL;
  dml_error e = {0};
  dml_service_code code = repo_open(h, false, &repo, error);
  uint8_t hash[32];
  ep_unhex(GET(intent, "stream_sha256"), hash);
  bool lookup = ep_eq(op, "lookup") || ep_eq(op, "lookup_batch");
  dml_status s = DML_OK;
  if (!code) {
    s = dml_repo_lookup_batch_push_receipt(
        repo, ep_bytes(GET(intent, "operation_id")), updates, n,
        (dml_bytes){hash, 32}, &e);
    if (s == DML_OK && !lookup && h->options.receipt_ttl_seconds)
      s = DML_NOT_FOUND;
    if (lookup || s != DML_NOT_FOUND)
      code = core_code(s, &e, error);
  }
  char *stream = NULL, *scratch = NULL, *manifest_path = NULL, *work = NULL;
  bool work_owned = false;
  dml_manifest *manifest = NULL;
  if (!code && !lookup && s == DML_NOT_FOUND) {
    char *dir = join_path(h->directory, "manifests");
    manifest_path =
        dir ? join_path(dir, yyjson_get_str(GET(intent, "manifest_sha256")))
            : NULL;
    free(dir);
    work = unique_path(h, ".publish-");
    if (!work)
      code =
          ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "publication workspace");
    else if (mkdir_path(work) != 0)
      code = storage(error, "publication workspace");
    else
      work_owned = true;
    if (!code) {
      stream = join_path(work, "input.dmll");
      scratch = join_path(work, "scratch");
    }
    if (!code && (!manifest_path || !stream || !scratch))
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "publication paths");
    uint8_t digest[32];
    ep_unhex(GET(intent, "manifest_sha256"), digest);
    if (!code)
      code = dml_manifest_open(manifest_path, digest, &manifest, error);
    dml_manifest_info info = {0};
    if (!code)
      code = dml_manifest_get_info(manifest, &info, error);
    if (!code && memcmp(info.stream_sha256, hash, 32))
      code = ep_fail(error, DML_SERVICE_INTEGRITY_ERROR,
                     "publication stream identity");
    if (!code)
      code = dml_manifest_assemble(manifest, h->directory, stream, NULL, error);
    if (!code)
      code = core_code(dml_repo_apply_batch_file_receipt(
                           repo, stream, scratch, updates, n,
                           ep_bytes(GET(intent, "operation_id")),
                           (uint64_t)time(NULL), h->options.receipt_ttl_seconds,
                           &e),
                       &e, error);
  }
  if (!code) {
    *out = (ep_eq(op, "publish") || ep_eq(op, "lookup"))
               ? ep_hex_value(doc, updates[0].target->bytes, 16)
               : batch_result(doc, updates, n);
    if (!*out)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR,
                     "publication JSON allocation");
  }
  dml_manifest_close(manifest);
  if (stream)
    remove_path(stream);
  if (scratch)
    remove_path(scratch);
  if (work && work_owned) {
#ifdef _WIN32
    wchar_t w[32768];
    if (wide_path(work, w))
      _wrmdir(w);
#else
    rmdir(work);
#endif
  }
  free(work);
  free(stream);
  free(scratch);
  free(manifest_path);
  if (repo)
    dml_repo_close(&repo, NULL);
  return code;
}
static dml_service_code repository_request(dml_endpoint *h, yyjson_val *request,
                                           yyjson_mut_doc *doc,
                                           yyjson_mut_val **out,
                                           dml_service_error *error) {
  yyjson_val *op = GET(request, "op");
  dml_service_code code = DML_SERVICE_OK;
  if (ep_eq(op, "capabilities")) {
    *out = caps(h, doc);
    return *out ? DML_SERVICE_OK
                : ep_fail(error, DML_SERVICE_RESOURCE_ERROR,
                          "capabilities allocation");
  }
  if (ep_eq(op, "close")) {
    *out = yyjson_mut_null(doc);
    return *out
               ? DML_SERVICE_OK
               : ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "close allocation");
  }
  if (ep_eq(op, "select") || ep_eq(op, "select_tag") ||
      ep_eq(op, "select_batch") || ep_eq(op, "recover_select"))
    return capture_request(h, request, doc, out, error);
  if (ep_eq(op, "publish") || ep_eq(op, "lookup") ||
      ep_eq(op, "publish_batch") || ep_eq(op, "lookup_batch"))
    return publication(h, request, doc, out, error);
  if (ep_eq(op, "has") || ep_eq(op, "get") || ep_eq(op, "put") ||
      ep_eq(op, "has_batch")) {
    yyjson_val *kind = GET(request, "kind"), *items = GET(request, "items");
    size_t count = ep_eq(op, "has_batch") ? yyjson_arr_size(items) : 1;
    yyjson_mut_val *values =
        ep_eq(op, "has_batch") ? yyjson_mut_arr(doc) : NULL;
    for (size_t i = 0; !code && i < count; ++i) {
      yyjson_val *item = values ? yyjson_arr_get(items, i) : request,
                 *digest = GET(item, "digest"), *size = GET(item, "size");
      uint8_t hash[32];
      ep_unhex(digest, hash);
      char *path = artifact_path(h, kind, digest);
      bool present = false;
      uint64_t length = 0;
      if (!path) {
        code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "artifact path");
        break;
      }
      uint64_t maximum =
          ep_eq(kind, "pieces") ? (UINT64_C(16) << 20) + 24 : UINT64_C(2) << 30;
      if (ep_eq(op, "put")) {
        code = ensure_directory(h, error);
        if (!code) {
          h->temporary = ep_malloc(strlen(path) + 64);
          h->target = path;
          path = NULL;
          if (!h->temporary)
            code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "incoming path");
          else {
            snprintf(h->temporary, strlen(h->target) + 64, "%s.incoming-%08x",
                     h->target, atomic_fetch_add(&serial, 1));
            /* Keep recognized incoming names in the artifact directory. */
            char *fresh = unique_path(h, ".incoming-");
            if (!fresh)
              code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR,
                             "incoming filename");
            else {
              char *slash = strrchr(h->temporary, '/'),
                   *name = strrchr(fresh, '/');
              if (slash && name)
                snprintf(slash + 1, 63, "%s", name + 1);
              free(fresh);
              h->payload = open_path(h->temporary, "wbx");
              if (!h->payload)
                code = storage(error, "incoming create");
              else
                h->temporary_owned = true;
            }
          }
        }
        if (!code) {
          ep_uint(size, &h->remaining);
          h->payload_size = h->remaining;
          h->receiving = true;
          memcpy(h->digest, hash, 32);
          dml_sha256_init(&h->hash);
          h->action = DML_ENDPOINT_READ;
        }
      } else
        code = file_check(path, maximum, size, hash, &present, &length, error);
      if (!code && ep_eq(op, "get")) {
        if (!present)
          code = ep_fail(error, DML_SERVICE_NOT_FOUND, "missing artifact");
        else {
          code = open_staged(path, &h->payload, error);
          if (!code) {
            h->remaining = length;
            h->receiving = false;
            dml_sha256_init(&h->hash);
            memcpy(h->digest, hash, 32);
            *out = yyjson_mut_obj(doc);
            if (!*out || !yyjson_mut_obj_add_uint(doc, *out, "size", length))
              code =
                  ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "download JSON");
          }
        }
      }
      if (!code && (ep_eq(op, "has") || values)) {
        yyjson_mut_val *value = yyjson_mut_bool(doc, present);
        if (!value || (values && !yyjson_mut_arr_add_val(values, value)))
          code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "probe JSON");
        else if (!values)
          *out = value;
      }
      free(path);
    }
    if (!code && values)
      *out = values;
    return code;
  }
  if (ep_eq(op, "staging_inspect") || ep_eq(op, "staging_cleanup")) {
    dml_admin_handle *admin = NULL;
    dml_buffer report = {0};
    code = dml_admin_inspect(h->path, DML_ADMIN_STAGING, &admin, error);
    if (!code)
      code = dml_admin_report_copy(admin, &report, error);
    if (!code && ep_eq(op, "staging_inspect")) {
      yyjson_doc *parsed = NULL;
      code = ep_parse((dml_bytes){report.data, report.len},
                      DML_ENDPOINT_ADMIN_MAX, &parsed, error);
      if (!code) {
        *out = yyjson_val_mut_copy(doc, yyjson_doc_get_root(parsed));
        if (!*out)
          code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "admin JSON");
      }
      yyjson_doc_free(parsed);
    }
    if (!code && ep_eq(op, "staging_cleanup")) {
      dml_admin_cleanup_result removed = {0};
      code = dml_admin_cleanup(admin, yyjson_get_str(GET(request, "expected")),
                               true, false, &removed, error);
      if (!code) {
        *out = yyjson_mut_obj(doc);
        yyjson_doc *parsed = NULL;
        code = ep_parse((dml_bytes){report.data, report.len},
                        DML_ENDPOINT_ADMIN_MAX, &parsed, error);
        bool ok = !code && *out &&
                  ep_put(doc, *out, "path",
                         yyjson_val_mut_copy(
                             doc, GET(yyjson_doc_get_root(parsed), "path"))) &&
                  yyjson_mut_obj_add_uint(doc, *out, "removed_files",
                                          removed.removed_files) &&
                  yyjson_mut_obj_add_uint(doc, *out, "removed_directories",
                                          removed.removed_directories) &&
                  yyjson_mut_obj_add_uint(doc, *out, "removed_bytes",
                                          removed.removed_bytes);
        yyjson_doc_free(parsed);
        if (!code && !ok)
          code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "cleanup JSON");
      }
    }
    dml_buffer_free(&report);
    dml_admin_destroy(admin);
    return code;
  }
  dml_repo *repo = NULL;
  dml_txn *txn = NULL;
  dml_error e = {0};
  bool write = ep_eq(op, "delete_head") || ep_eq(op, "delete_tag") ||
               ep_eq(op, "prune_receipt") ||
               ep_eq(op, "prune_receipts_older_than") ||
               ep_eq(op, "gc_collect");
  code = repo_open(h, ep_eq(op, "gc_inspect"), &repo, error);
  if (!code)
    code = core_code(
        dml_txn_begin(repo, write ? DML_TXN_WRITE : DML_TXN_READ, &txn, &e), &e,
        error);
  if (!code && ep_eq(op, "inventory")) {
    uint8_t digest[32];
    ep_unhex(GET(request, "manifest_sha256"), digest);
    char *dir = join_path(h->directory, "manifests"),
         *path = dir ? join_path(
                           dir, yyjson_get_str(GET(request, "manifest_sha256")))
                     : NULL;
    free(dir);
    dml_manifest *manifest = NULL;
    if (!path)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "manifest path");
    else
      code = dml_manifest_open(path, digest, &manifest, error);
    if (!code)
      code = dml_manifest_inventory(txn, manifest, h->directory, NULL, error);
    dml_manifest_close(manifest);
    free(path);
    *out = yyjson_mut_null(doc);
  } else if (!code && (ep_eq(op, "tip") || ep_eq(op, "tip_tag"))) {
    dml_object_id id;
    dml_status s =
        ep_eq(op, "tip")
            ? dml_txn_ref_get(txn, ep_bytes(GET(request, "ref")), &id, &e)
            : dml_txn_tag_get(txn, ep_bytes(GET(request, "ref")), &id, &e);
    code = core_code(s, &e, error);
    if (!code)
      *out = ep_hex_value(doc, id.bytes, 16);
  } else if (!code && (ep_eq(op, "list_heads") || ep_eq(op, "list_refs"))) {
    yyjson_mut_val *heads = yyjson_mut_obj(doc), *tags = yyjson_mut_obj(doc);
    list_context c = {doc, heads, false, ep_eq(op, "list_refs") ? 29 : 9};
    if (!heads || !tags)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "ref list JSON");
    else
      code = core_code(dml_txn_ref_list(txn, ref_visit, &c, &e), &e, error);
    if (!code && ep_eq(op, "list_refs")) {
      c.value = tags;
      code = core_code(dml_txn_tag_list(txn, ref_visit, &c, &e), &e, error);
      *out = yyjson_mut_obj(doc);
      if (!code && (!*out || !ep_put(doc, *out, "heads", heads) ||
                    !ep_put(doc, *out, "tags", tags)))
        code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "ref JSON");
    } else
      *out = heads;
  } else if (!code && (ep_eq(op, "delete_head") || ep_eq(op, "delete_tag"))) {
    dml_object_id id;
    ep_unhex(GET(request, "expected"), id.bytes);
    dml_status s = ep_eq(op, "delete_head")
                       ? dml_txn_ref_delete_expected(
                             txn, ep_bytes(GET(request, "ref")), &id, &e)
                       : dml_txn_tag_delete_expected(
                             txn, ep_bytes(GET(request, "ref")), &id, &e);
    code = core_code(s, &e, error);
    *out = yyjson_mut_null(doc);
  } else if (!code && ep_eq(op, "list_receipts")) {
    *out = yyjson_mut_arr(doc);
    list_context c = {doc, *out, false, 9};
    if (!*out)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "receipt list JSON");
    else
      code = core_code(dml_txn_push_receipt_list(txn, receipt_visit, &c, &e),
                       &e, error);
  } else if (!code && ep_eq(op, "inspect_receipt")) {
    dml_buffer receipt = {0};
    code = core_code(
        dml_txn_push_receipt_get(txn, ep_bytes(GET(request, "operation_id")),
                                 &receipt, &e),
        &e, error);
    if (!code) {
      *out = receipt_json(doc, ep_bytes(GET(request, "operation_id")),
                          (dml_bytes){receipt.data, receipt.len}, &e);
      if (!*out)
        code = e.code
                   ? core_code(e.code, &e, error)
                   : ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "receipt JSON");
    }
    dml_buffer_free(&receipt);
  } else if (!code && ep_eq(op, "prune_receipt")) {
    size_t n = yyjson_get_len(GET(request, "token")) / 2;
    uint8_t *bytes = ep_malloc(n);
    if (!bytes)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "receipt token");
    else {
      ep_unhex(GET(request, "token"), bytes);
      code = core_code(dml_txn_push_receipt_delete_expected(
                           txn, ep_bytes(GET(request, "operation_id")),
                           (dml_bytes){bytes, n}, &e),
                       &e, error);
      free(bytes);
    }
    *out = yyjson_mut_null(doc);
  } else if (!code && ep_eq(op, "prune_receipts_older_than")) {
    uint64_t cutoff;
    size_t removed = 0;
    ep_uint(GET(request, "cutoff"), &cutoff);
    code = core_code(
        dml_txn_push_receipt_prune_older_than(txn, cutoff, &removed, &e), &e,
        error);
    if (!code)
      *out = yyjson_mut_uint(doc, removed);
  } else if (!code && ep_eq(op, "gc_collect")) {
    size_t removed = 0;
    code = core_code(dml_txn_collect_garbage(txn, &removed, &e), &e, error);
    *out = yyjson_mut_obj(doc);
    if (!code &&
        (!*out || !yyjson_mut_obj_add_uint(doc, *out, "removed", removed)))
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "GC JSON");
  } else if (!code && ep_eq(op, "gc_inspect")) {
    dml_repo_integrity report = {0};
    dml_repo_stats stats = {0};
    code = core_code(dml_txn_check_integrity(txn, &report, NULL, NULL, &e), &e,
                     error);
    if (!code)
      code = core_code(dml_txn_stats(txn, &stats, &e), &e, error);
    yyjson_mut_val *r = yyjson_mut_obj(doc), *s = yyjson_mut_obj(doc);
    bool ok = r && s;
#define REPORT(k) ok = ok && yyjson_mut_obj_add_uint(doc, r, #k, report.k)
    REPORT(refs);
    REPORT(broken_refs);
    REPORT(invalid_entries);
    REPORT(invalid_objects);
    REPORT(reachable_objects);
    REPORT(broken_reachable_edges);
    REPORT(broken_unreachable_edges);
    REPORT(intact_unreachable_objects);
    REPORT(broken_unreachable_objects);
#undef REPORT
#define STATS(k) ok = ok && yyjson_mut_obj_add_uint(doc, s, #k, stats.k)
    STATS(map_size);
    STATS(page_size);
    STATS(depth);
    STATS(branch_pages);
    STATS(leaf_pages);
    STATS(overflow_pages);
    STATS(entries);
    STATS(snapshot_txn_id);
    STATS(last_page_number);
    STATS(last_txn_id);
    STATS(max_readers);
    STATS(num_readers);
    STATS(schema);
    STATS(datums);
    STATS(nodes);
    STATS(dags);
    STATS(trees);
    STATS(commits);
    STATS(heads);
    STATS(tags);
    STATS(index);
    STATS(tracking);
    STATS(named_remotes);
    STATS(push_receipts);
    STATS(unknown_malformed);
#undef STATS
    bool clean =
        !(report.broken_refs || report.invalid_entries ||
          report.invalid_objects || report.broken_reachable_edges ||
          report.broken_unreachable_edges || report.broken_unreachable_objects);
    *out = yyjson_mut_obj(doc);
    ok = ok && *out && ep_put(doc, *out, "report", r) &&
         ep_put(doc, *out, "stats", s) &&
         yyjson_mut_obj_add_bool(doc, *out, "clean", clean);
    if (!code && !ok)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "integrity JSON");
  } else if (!code)
    code = ep_fail(error, DML_SERVICE_PROTOCOL_ERROR, "operation dispatch");
  if (!code && !*out)
    code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "reply allocation");
  if (!code && write)
    code = core_code(dml_txn_commit(&txn, &e), &e, error);
  if (txn)
    dml_txn_abort(&txn);
  if (repo)
    dml_repo_close(&repo, NULL);
  return code;
}
static bool output_empty(dml_endpoint_action *out) {
  return out && out->kind == DML_ENDPOINT_DONE && !out->bytes.data &&
         !out->bytes.len && !out->size;
}
static bool output_alias(dml_endpoint *h, dml_bytes input,
                         dml_endpoint_action *out, dml_service_error *error) {
  if (h) {
    const void *owned[] = {
        h,         h->path,          h->directory, h->temporary,
        h->target, h->identity.data, h->reply.data};
    size_t lengths[] = {sizeof(*h),
                        h->path ? strlen(h->path) + 1 : 0,
                        h->directory ? strlen(h->directory) + 1 : 0,
                        h->temporary ? strlen(h->temporary) + 1 : 0,
                        h->target ? strlen(h->target) + 1 : 0,
                        h->identity.len,
                        h->reply.len};
    for (size_t i = 0; i < sizeof(owned) / sizeof(*owned); ++i)
      if (ep_overlap(owned[i], lengths[i], out, sizeof(*out)) ||
          ep_overlap(owned[i], lengths[i], error, sizeof(*error)))
        return true;
  }
  return ep_overlap(input.data, input.len, out, sizeof(*out)) ||
         ep_overlap(input.data, input.len, error, sizeof(*error)) ||
         ep_overlap(out, sizeof(*out), error, sizeof(*error));
}
static dml_service_code success_reply(dml_endpoint *h, yyjson_mut_doc *doc,
                                      yyjson_mut_val *value,
                                      dml_endpoint_action *out,
                                      dml_service_error *error) {
  yyjson_mut_val *envelope = yyjson_mut_obj(doc);
  if (!envelope || !ep_put(doc, envelope, "ok", value))
    return ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "reply JSON");
  dml_service_code code = ep_encode(envelope, EP_LIST_MAX, &h->reply, error);
  if (code)
    return code;
  h->action = DML_ENDPOINT_REPLY;
  out->kind = h->action;
  out->bytes = (dml_bytes){h->reply.data, h->reply.len};
  return DML_SERVICE_OK;
}
dml_service_code dml_endpoint_request(dml_endpoint *h, dml_bytes request,
                                      dml_endpoint_action *out,
                                      dml_service_error *error) {
  if (output_alias(h, request, out, error))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !output_empty(out) || h->closed || h->action != DML_ENDPOINT_DONE)
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT,
                   "endpoint request state/output");
  dml_service_code code =
      dml_endpoint_validate_request(h->options.protocol, request, error);
  if (code)
    return code;
  dml_buffer current_identity = {0};
  code = dml_operation_path_identity(h->path, true, &current_identity, error);
  if (!code &&
      (current_identity.len != h->identity.len ||
       memcmp(current_identity.data, h->identity.data, h->identity.len)))
    code = ep_fail(error, DML_SERVICE_CONFLICT,
                   "endpoint repository identity changed");
  dml_buffer_free(&current_identity);
  if (code)
    return code;
  yyjson_doc *parsed = NULL;
  code = ep_parse(request, DML_ENDPOINT_ADMIN_MAX, &parsed, error);
  if (code)
    return code;
  yyjson_val *v = yyjson_doc_get_root(parsed), *op = GET(v, "op");
  bool handshake = ep_eq(op, "capabilities");
  if (!h->negotiated && !handshake)
    code =
        ep_fail(error, DML_SERVICE_UNSUPPORTED_PROFILE, "endpoint negotiation");
  if (!code && !required_grant(h, v))
    code =
        ep_fail(error, DML_SERVICE_UNSUPPORTED_PROFILE, "endpoint privilege");
  yyjson_mut_doc *doc = NULL;
  yyjson_mut_val *value = NULL;
  if (!code) {
    doc = yyjson_mut_doc_new(&ep_allocator);
    if (!doc)
      code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "reply allocation");
  }
  if (!code)
    code = repository_request(h, v, doc, &value, error);
  if (!code && h->action == DML_ENDPOINT_READ) {
    out->kind = DML_ENDPOINT_READ;
    out->size = h->remaining > 65536 ? 65536 : (size_t)h->remaining;
  } else if (!code)
    code = success_reply(h, doc, value, out, error);
  if (!code && out->kind == DML_ENDPOINT_REPLY) {
    code = dml_endpoint_validate_reply(h->options.protocol, request, out->bytes,
                                       error);
    if (code) {
      memset(out, 0, sizeof(*out));
      h->action = DML_ENDPOINT_DONE;
      dml_buffer_free(&h->reply);
    }
  }
  if (!code) {
    if (handshake)
      h->negotiated = true;
    h->after_reply_close = ep_eq(op, "close");
  }
  yyjson_mut_doc_free(doc);
  yyjson_doc_free(parsed);
  if (code) {
    discard_payload(h);
    h->action = DML_ENDPOINT_DONE;
  } else
    dml_service_error_clear(error);
  return code;
}
dml_service_code dml_endpoint_advance(dml_endpoint *h, dml_bytes input,
                                      dml_endpoint_action *out,
                                      dml_service_error *error) {
  if (output_alias(h, input, out, error))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !output_empty(out) || h->closed || h->action == DML_ENDPOINT_DONE ||
      (input.len && !input.data) ||
      (h->action != DML_ENDPOINT_READ && input.len))
    return ep_fail(error, DML_SERVICE_INVALID_ARGUMENT,
                   "endpoint event state/output");
  dml_service_code code = DML_SERVICE_OK;
  if (h->action == DML_ENDPOINT_READ) {
    if (!input.len || input.len > 65536 || input.len > h->remaining)
      code = ep_fail(error, DML_SERVICE_PROTOCOL_ERROR,
                     "truncated/oversized payload");
    else if (fwrite(input.data, 1, input.len, h->payload) != input.len)
      code = storage(error, "incoming write");
    else {
      dml_sha256_update(&h->hash, input.data, input.len);
      h->remaining -= input.len;
    }
    if (!code && h->remaining) {
      out->kind = DML_ENDPOINT_READ;
      out->size = h->remaining > 65536 ? 65536 : (size_t)h->remaining;
      dml_service_error_clear(error);
      return DML_SERVICE_OK;
    }
    if (!code) {
      uint8_t digest[32];
      dml_sha256_final(&h->hash, digest);
      if (memcmp(digest, h->digest, 32))
        code = ep_fail(error, DML_SERVICE_INTEGRITY_ERROR, "incoming digest");
    }
    if (!code && (fflush(h->payload) != 0 || file_sync(h->payload) != 0))
      code = storage(error, "incoming sync");
    if (h->payload) {
      int result = fclose(h->payload);
      h->payload = NULL;
      if (!code && result)
        code = storage(error, "incoming close");
    }
    if (!code && link_path(h->temporary, h->target) != 0) {
      if (errno != EEXIST)
        code = storage(error, "immutable install");
      else {
        bool present = false;
        uint64_t length = 0;
        code = file_check(h->target, UINT64_C(2) << 30, NULL, h->digest,
                          &present, &length, error);
        if (!code && (!present || length != h->payload_size))
          code = ep_fail(error, DML_SERVICE_INTEGRITY_ERROR,
                         "immutable length changed");
      }
    }
    if (!code) {
      char *parent = ep_malloc(strlen(h->target) + 1);
      if (!parent)
        code = ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "payload parent");
      else {
        strcpy(parent, h->target);
        char *slash = strrchr(parent, '/');
        if (slash)
          *slash = 0;
        code = sync_directory(parent, error);
        free(parent);
      }
    }
    if (!code) {
      discard_payload(h);
      yyjson_mut_doc *doc = yyjson_mut_doc_new(&ep_allocator);
      if (!doc)
        code =
            ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "put reply allocation");
      else {
        code = success_reply(h, doc, yyjson_mut_null(doc), out, error);
        yyjson_mut_doc_free(doc);
      }
    }
  } else {
    if (h->action == DML_ENDPOINT_REPLY)
      dml_buffer_free(&h->reply);
    if (h->payload && !h->receiving && h->remaining) {
      size_t n = h->remaining > 65536 ? 65536 : (size_t)h->remaining;
      if (fread(h->block, 1, n, h->payload) != n)
        code = storage(error, "download read");
      else {
        h->remaining -= n;
        dml_sha256_update(&h->hash, h->block, n);
        h->action = DML_ENDPOINT_WRITE;
        out->kind = DML_ENDPOINT_WRITE;
        out->bytes = (dml_bytes){h->block, n};
      }
    } else {
      if (h->payload) {
        uint8_t digest[32];
        dml_sha256_final(&h->hash, digest);
        if (fgetc(h->payload) != EOF || ferror(h->payload) ||
            memcmp(digest, h->digest, 32))
          code =
              ep_fail(error, DML_SERVICE_INTEGRITY_ERROR, "download changed");
        discard_payload(h);
      }
      if (!code) {
        h->action = DML_ENDPOINT_DONE;
        if (h->after_reply_close) {
          h->closed = true;
          out->kind = DML_ENDPOINT_CLOSE;
        }
      }
    }
  }
  if (code) {
    discard_payload(h);
    dml_buffer_free(&h->reply);
    h->action = DML_ENDPOINT_DONE;
    memset(out, 0, sizeof(*out));
  } else
    dml_service_error_clear(error);
  return code;
}

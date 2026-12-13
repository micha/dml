#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "dml/cas.h"
#include "cas_internal.h"
#include "dml/operation.h"
#include "commit_graph.h"
#include "service_internal.h"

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
#define CAS_BYTE_LIMIT dml_cas_test_byte_limit
#define cas_malloc dml_cas_test_malloc
#define cas_realloc dml_cas_test_realloc
#else
#define cas_malloc malloc
#define cas_realloc realloc
#define CAS_BYTE_LIMIT (UINT64_C(1) << 40)
#endif
static void *allocate(void *ctx, size_t n) { (void)ctx; return cas_malloc(n); }
static void *resize(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx; (void)old; return cas_realloc(p, n);
}
static void release(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc allocator = {allocate, resize, release, NULL};

struct dml_cas_snapshot {
  dml_buffer metadata, etag, target;
  dml_cas_pointer pointers[DML_REF_BATCH_MAX];
  size_t count;
  bool busy;
};
static dml_service_code fail(dml_service_error *e, dml_service_code code, const char *detail) {
  return dml_service_fail(e, code,
      code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      code == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK,
      0, "cas.metadata", detail);
}
static dml_service_code io(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR,
      errno, "cas.scratch", detail);
}
static bool overlaps(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y-x < an : x-y < bn;
}
static bool empty(const void *p, size_t n) {
  const uint8_t *b = p;
  for (size_t i = 0; i < n; i++) if (b[i]) return false;
  return true;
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
static bool name(yyjson_val *v) {
  return yyjson_is_str(v) && dml_name_validate((dml_bytes){
      (const uint8_t *)yyjson_get_str(v), yyjson_get_len(v)}, NULL) == DML_OK;
}
static bool uint64_value(yyjson_val *v, uint64_t *out) {
  if (!yyjson_is_raw(v)) return false;
  const char *s = yyjson_get_raw(v); size_t n = yyjson_get_len(v);
  uint64_t value = 0;
  if (!n) return false;
  for (size_t i = 0; i < n; i++) {
    if (s[i] < '0' || s[i] > '9' || value > (UINT64_MAX - (unsigned)(s[i]-'0')) / 10) return false;
    value = value * 10 + (unsigned)(s[i]-'0');
  }
  if (out) *out = value;
  return true;
}
static bool hex_decode(yyjson_val *v, uint8_t *out, size_t size) {
  if (!yyjson_is_str(v) || yyjson_get_len(v) != size * 2) return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < size * 2; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  for (size_t i = 0; i < size; i++) {
    unsigned a = s[i*2] <= '9' ? s[i*2]-'0' : s[i*2]-'a'+10;
    unsigned b = s[i*2+1] <= '9' ? s[i*2+1]-'0' : s[i*2+1]-'a'+10;
    out[i] = (uint8_t)(a*16+b);
  }
  return true;
}
static dml_service_code copy(dml_bytes bytes, dml_buffer *out, dml_service_error *e) {
  dml_buffer result = {0};
  if (bytes.len) {
    result.data = cas_malloc(bytes.len);
    if (!result.data) return fail(e, DML_SERVICE_RESOURCE_ERROR, "allocation failed");
    memcpy(result.data, bytes.data, bytes.len); result.len = bytes.len;
  }
  *out = result;
  dml_service_error_clear(e);
  return DML_SERVICE_OK;
}
static dml_service_code value_bytes(yyjson_val *value, dml_buffer *out, dml_service_error *e) {
  size_t size = 0; yyjson_write_err error;
  char *bytes = yyjson_val_write_opts(value, 0, &allocator, &size, &error);
  if (!bytes) return fail(e, DML_SERVICE_RESOURCE_ERROR, "JSON allocation failed");
  dml_structured_options options = {DML_CAS_METADATA_MAX_SIZE, DML_CAS_METADATA_MAX_SIZE, false};
  dml_service_code code = dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes, size}, &options, out, e);
  free(bytes);
  return code;
}
static dml_service_code target(dml_bytes input, dml_buffer *out, dml_service_error *e) {
  /* The 4096-byte target contract excludes the explicit backend selector.
   * Do not accidentally narrow accepted operation targets by counting it twice. */
  dml_structured_options options = {DML_OPERATION_MAX_SIZE,
      DML_STRUCTURED_TARGET_MAX_SIZE + DML_NAME_MAX_SIZE + 16u, false};
  dml_buffer canonical = {0};
  dml_service_code code = dml_structured_canonicalize(input, &options, &canonical, e);
  if (code) return code;
  yyjson_doc *doc = yyjson_read_opts((char *)canonical.data, canonical.len,
      YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL);
  yyjson_mut_doc *mut = NULL;
  if (!doc) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "target allocation failed");
  yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
  yyjson_val *backend = yyjson_obj_get(root, "backend");
  if (!code && (!yyjson_is_obj(root) || !name(backend)))
    code = fail(e, DML_SERVICE_INVALID_ARGUMENT, "explicit target backend required");
  if (!code) {
    mut = yyjson_mut_doc_new(&allocator);
    yyjson_mut_val *body = mut ? yyjson_val_mut_copy(mut, root) : NULL;
    if (!body) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "target allocation failed");
    else {
      yyjson_mut_obj_remove_key(body, "backend");
      size_t size = 0;
      char *bytes = yyjson_mut_val_write_opts(body, 0, &allocator, &size, NULL);
      if (!bytes) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "target allocation failed");
      else {
        dml_buffer checked = {0};
        code = dml_structured_target((dml_bytes){(const uint8_t *)yyjson_get_str(backend), yyjson_get_len(backend)},
            (dml_bytes){(uint8_t *)bytes, size}, false, &checked, e);
        dml_buffer_free(&checked); free(bytes);
      }
    }
  }
  yyjson_mut_doc_free(mut); yyjson_doc_free(doc);
  if (code) dml_buffer_free(&canonical); else *out = canonical;
  return code;
}
static int pointer_compare(const void *a, const void *b) {
  const dml_cas_pointer *x = a, *y = b;
  int c = (x->ref_kind > y->ref_kind) - (x->ref_kind < y->ref_kind);
  if (!c) c = memcmp(x->root.bytes, y->root.bytes, 16);
  if (!c) c = memcmp(x->manifest_sha256, y->manifest_sha256, 32);
  return c ? c : memcmp(x->stream_sha256, y->stream_sha256, 32);
}
static dml_service_code add_pointer(dml_cas_snapshot *s, yyjson_val *v,
    int expected, dml_service_error *e) {
  dml_cas_pointer pointer = {0};
  yyjson_val *kind = yyjson_obj_get(v, "ref_kind");
  if (equals(kind, "head")) pointer.ref_kind = DML_REF_HEAD;
  else if (equals(kind, "tag")) pointer.ref_kind = DML_REF_TAG;
  else return fail(e, DML_SERVICE_INTEGRITY_ERROR, "explicit pointer kind required");
  if (!FIELDS(v, "ref_kind", "root", "manifest_sha256", "stream_sha256") ||
      (expected >= 0 && pointer.ref_kind != (dml_ref_kind)expected) ||
      !hex_decode(yyjson_obj_get(v, "root"), pointer.root.bytes, 16) ||
      !hex_decode(yyjson_obj_get(v, "manifest_sha256"), pointer.manifest_sha256, 32) ||
      !hex_decode(yyjson_obj_get(v, "stream_sha256"), pointer.stream_sha256, 32))
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid typed publication pointer");
  for (size_t i = 0; i < s->count; i++) {
    const dml_cas_pointer *p = &s->pointers[i];
    if (!pointer_compare(p, &pointer)) return DML_SERVICE_OK;
  }
  if (s->count == DML_REF_BATCH_MAX)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "publication root plan exceeds 256 pointers");
  s->pointers[s->count++] = pointer;
  return DML_SERVICE_OK;
}
static dml_service_code parse(dml_cas_snapshot *s, dml_service_error *e) {
  yyjson_doc *doc = yyjson_read_opts((char *)s->metadata.data, s->metadata.len,
      YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "metadata parser allocation failed");
  yyjson_val *root = yyjson_doc_get_root(doc);
  uint64_t version = 0, ttl = 0;
  dml_service_code code = DML_SERVICE_OK;
  if (!equals(yyjson_obj_get(root, "profile"), "dml-cas-typed-refs-v1") ||
      !equals(yyjson_obj_get(root, "inventory_scope"), "typed-sha256") ||
      !uint64_value(yyjson_obj_get(root, "version"), &version) || version != 1)
    code = fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, "unsupported CAS metadata profile/version");
  bool has_ttl = yyjson_obj_get(root, "receipt_ttl_seconds") != NULL;
  if (!code && !(has_ttl ? FIELDS(root, "profile", "inventory_scope", "version", "heads", "tags", "receipts", "receipt_ttl_seconds") :
      FIELDS(root, "profile", "inventory_scope", "version", "heads", "tags", "receipts")))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "unknown/missing metadata fields");
  if (!code && has_ttl && (!uint64_value(yyjson_obj_get(root, "receipt_ttl_seconds"), &ttl) || !ttl))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid receipt TTL");
  const char *namespaces[] = {"heads", "tags", "receipts"};
  for (size_t k = 0; !code && k < 3; k++) {
    yyjson_val *map = yyjson_obj_get(root, namespaces[k]);
    if (!yyjson_is_obj(map)) { code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "metadata maps required"); break; }
    size_t i, maximum; yyjson_val *key, *value;
    yyjson_obj_foreach(map, i, maximum, key, value) {
      if (!name(key)) { code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid metadata name"); break; }
      if (k < 2) code = add_pointer(s, value, k ? DML_REF_TAG : DML_REF_HEAD, e);
      else {
        dml_buffer bytes = {0}, checked = {0}, receipt_target = {0};
        code = value_bytes(value, &bytes, e);
        if (!code) code = dml_operation_canonicalize(DML_OPERATION_RECEIPT,
            (dml_bytes){bytes.data, bytes.len}, true, &checked, e);
        yyjson_val *intent = yyjson_obj_get(value, "intent"), *id = yyjson_obj_get(intent, "operation_id");
        if (!code && (!yyjson_is_str(id) || yyjson_get_len(key) != yyjson_get_len(id) ||
            memcmp(yyjson_get_str(key), yyjson_get_str(id), yyjson_get_len(key))))
          code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "receipt operation ID mismatch");
        if (!code) code = value_bytes(yyjson_obj_get(intent, "target"), &receipt_target, e);
        if (!code && (receipt_target.len != s->target.len || memcmp(receipt_target.data, s->target.data, s->target.len)))
          code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "foreign receipt target");
        dml_buffer_free(&bytes); dml_buffer_free(&checked); dml_buffer_free(&receipt_target);
        if (code && code != DML_SERVICE_RESOURCE_ERROR && code != DML_SERVICE_INVALID_BOUNDS)
          code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "damaged stored receipt");
        yyjson_val *pointers = yyjson_obj_get(intent, "pointers"), *pointer;
        size_t j, n;
        if (!code) yyjson_arr_foreach(pointers, j, n, pointer) {
          code = add_pointer(s, pointer, -1, e);
          if (code) break;
        }
      }
      if (code) break;
    }
  }
  yyjson_doc_free(doc);
  if (!code) qsort(s->pointers, s->count, sizeof(*s->pointers), pointer_compare);
  return code;
}
void dml_cas_snapshot_close(dml_cas_snapshot *s) {
  if (!s || s->busy) return;
  dml_buffer_free(&s->metadata); dml_buffer_free(&s->etag); dml_buffer_free(&s->target);
  free(s);
}
dml_service_code dml_cas_snapshot_open(dml_bytes metadata, dml_bytes etag,
    dml_bytes selector, dml_cas_snapshot **out, dml_service_error *e) {
  dml_bytes inputs[] = {metadata, etag, selector};
  for (size_t i = 0; i < 3; i++)
    if (overlaps(inputs[i].data, inputs[i].len, out, sizeof(*out)) ||
        overlaps(inputs[i].data, inputs[i].len, e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (overlaps(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out || !selector.data || !selector.len || (!metadata.data && metadata.len) ||
      (!etag.data && etag.len) || (metadata.data && !metadata.len) || (etag.data && !etag.len))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "invalid snapshot arguments");
  if (metadata.len > DML_CAS_METADATA_MAX_SIZE || etag.len > DML_CAS_ETAG_MAX_SIZE)
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "metadata/ETag bounds");
  if ((!metadata.data && etag.len) || (metadata.data && (etag.len < 2 || etag.data[0] != '"' || etag.data[etag.len-1] != '"')))
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "original metadata ETag required");
  for (size_t i = 1; i + 1 < etag.len; i++)
    if (etag.data[i] < 0x21 || etag.data[i] > 0x7e || etag.data[i] == '"')
      return fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid metadata ETag");
  dml_cas_snapshot *s = cas_malloc(sizeof(*s));
  if (!s) return fail(e, DML_SERVICE_RESOURCE_ERROR, "snapshot allocation failed");
  *s = (dml_cas_snapshot){0};
  dml_service_code code = target(selector, &s->target, e);
  static const char initial[] = "{\"heads\":{},\"inventory_scope\":\"typed-sha256\",\"profile\":\"dml-cas-typed-refs-v1\",\"receipts\":{},\"tags\":{},\"version\":1}";
  if (!code && !metadata.data) code = copy((dml_bytes){(const uint8_t *)initial, sizeof(initial)-1}, &s->metadata, e);
  else if (!code) {
    dml_structured_options options = {DML_CAS_METADATA_MAX_SIZE, DML_CAS_METADATA_MAX_SIZE, false};
    code = dml_structured_canonicalize(metadata, &options, &s->metadata, e);
    if (!code && (s->metadata.len != metadata.len || memcmp(s->metadata.data, metadata.data, metadata.len)))
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "noncanonical metadata");
    if (code && code != DML_SERVICE_RESOURCE_ERROR && code != DML_SERVICE_INVALID_BOUNDS)
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid canonical metadata");
  }
  if (!code) code = copy(etag, &s->etag, e);
  if (!code) code = parse(s, e);
  if (code) dml_cas_snapshot_close(s);
  else { *out = s; dml_service_error_clear(e); }
  return code;
}
bool dml_cas_snapshot_alias(const dml_cas_snapshot *s,const void *storage,size_t size) {
  if (overlaps(storage,size,s,s ? sizeof(*s) : 0)) return true;
  if (s) {
    const dml_buffer *buffers[] = {&s->metadata, &s->etag, &s->target};
    for (size_t i = 0; i < 3; i++)
      if (overlaps(storage,size,buffers[i]->data,buffers[i]->len)) return true;
  }
  return false;
}
static dml_service_code output(const dml_cas_snapshot *s, void *out, size_t n,
    dml_service_error *e) {
  if (overlaps(out,n,e,sizeof(*e)) || dml_cas_snapshot_alias(s,out,n) ||
      dml_cas_snapshot_alias(s,e,sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!s || !out || !empty(out, n)) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "empty snapshot output required");
  return DML_SERVICE_OK;
}
#define COPY_ACCESSOR(name, field) \
dml_service_code name(const dml_cas_snapshot *s, dml_buffer *out, dml_service_error *e) { \
  dml_service_code code = output(s, out, sizeof(*out), e); \
  return code ? code : copy((dml_bytes){s->field.data, s->field.len}, out, e); \
}
COPY_ACCESSOR(dml_cas_snapshot_metadata, metadata)
COPY_ACCESSOR(dml_cas_snapshot_etag, etag)
COPY_ACCESSOR(dml_cas_snapshot_target, target)
size_t dml_cas_snapshot_pointer_count(const dml_cas_snapshot *s) { return s ? s->count : 0; }
dml_service_code dml_cas_snapshot_pointer(const dml_cas_snapshot *s, size_t i,
    dml_cas_pointer *out, dml_service_error *e) {
  dml_service_code code = output(s, out, sizeof(*out), e);
  if (code) return code;
  if (i >= s->count) return fail(e, DML_SERVICE_INVALID_BOUNDS, "pointer index outside plan");
  *out = s->pointers[i]; dml_service_error_clear(e); return DML_SERVICE_OK;
}

static char *join(const char *a, const char *b) {
  size_t x = strlen(a), y = strlen(b);
  if (x > SIZE_MAX-y-2) return NULL;
  char *p = cas_malloc(x+y+2);
  if (p) { memcpy(p, a, x); p[x] = '/'; memcpy(p+x+1, b, y+1); }
  return p;
}
static void digest_hex(const uint8_t digest[32], char text[65]) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) { text[i*2] = hex[digest[i]>>4]; text[i*2+1] = hex[digest[i]&15]; }
  text[64] = 0;
}
static char *object_path(const char *directory, const uint8_t digest[32]) {
  char text[65]; digest_hex(digest, text); return join(directory, text);
}
#ifdef _WIN32
static bool wide(const char *p, wchar_t w[32768]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, w, 32768) != 0;
}
static int make_dir(const char *p) {
  wchar_t w[32768];
  if (wide(p, w) && CreateDirectoryW(w, NULL)) return 0;
  errno = EIO; return -1;
}
static int remove_file(const char *p) {
  wchar_t w[32768];
  if (wide(p, w) && DeleteFileW(w)) return 0;
  DWORD code = GetLastError(); errno = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? ENOENT : EIO;
  return -1;
}
static int remove_dir(const char *p) {
  wchar_t w[32768];
  if (wide(p, w) && RemoveDirectoryW(w)) return 0;
  DWORD code = GetLastError(); errno = code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? ENOENT : EIO;
  return -1;
}
#else
static int make_dir(const char *p) { return mkdir(p, 0700); }
#define remove_file remove
#define remove_dir rmdir
#endif
static void cleanup_failure(dml_service_error *e, dml_service_code *code, int native) {
  if (!*code) *code = dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR,
      native, "cas.cleanup", "owned scratch cleanup failed");
  if (e && !e->cleanup_native_code) {
    e->cleanup_native_code = native;
    snprintf(e->cleanup_detail, sizeof(e->cleanup_detail), "owned CAS scratch cleanup incomplete");
  }
}
static void remove_owned(const char *p, bool directory, dml_service_code *code, dml_service_error *e) {
  if (p && (directory ? remove_dir(p) : remove_file(p)) != 0 && errno != ENOENT)
    cleanup_failure(e, code, errno);
}
/* Enumerate only this owned one-level object directory. Never follow a link or
 * recurse through adapter-created paths; unknown nested entries cause a visible
 * cleanup failure rather than deletion outside the private directory. */
static void clean_objects(const char *p, dml_service_code *code, dml_service_error *e) {
  if (!p) return;
#ifdef _WIN32
  char pattern[65536]; wchar_t w[32768];
  int length = snprintf(pattern, sizeof(pattern), "%s/*", p);
  if (length < 0 || (size_t)length >= sizeof(pattern)) { cleanup_failure(e, code, ENAMETOOLONG); return; }
  WIN32_FIND_DATAW entry;
  HANDLE find = wide(pattern, w) ? FindFirstFileW(w, &entry) : INVALID_HANDLE_VALUE;
  if (find != INVALID_HANDLE_VALUE) {
    do {
      if (!wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
      char name[1024];
      if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, entry.cFileName, -1, name, sizeof(name), NULL, NULL)) {
        cleanup_failure(e, code, EIO); continue;
      }
      char child[65536];
      int length = snprintf(child, sizeof(child), "%s/%s", p, name);
      if (length < 0 || (size_t)length >= sizeof(child)) cleanup_failure(e, code, ENAMETOOLONG);
      else remove_owned(child, false, code, e);
    } while (FindNextFileW(find, &entry));
    DWORD end = GetLastError(); FindClose(find);
    if (end != ERROR_NO_MORE_FILES) cleanup_failure(e, code, EIO);
  } else if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND)
    cleanup_failure(e, code, EIO);
#else
  DIR *dir = opendir(p);
  if (dir) {
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(dir))) {
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
      char child[65536];
      int length = snprintf(child, sizeof(child), "%s/%s", p, entry->d_name);
      if (length < 0 || (size_t)length >= sizeof(child)) cleanup_failure(e, code, ENAMETOOLONG);
      else remove_owned(child, false, code, e);
      errno = 0;
    }
    int failure = errno;
    if (closedir(dir) != 0 && !failure) failure = errno;
    if (failure) cleanup_failure(e, code, failure);
  } else if (errno != ENOENT) cleanup_failure(e, code, errno);
#endif
  remove_owned(p, true, code, e);
}
static dml_service_code core(dml_status status, const dml_error *cause, dml_service_error *e) {
  if (status == DML_OK) return DML_SERVICE_OK;
  if (status == DML_OUT_OF_MEMORY || status == DML_MAP_FULL || status == DML_STORAGE_ERROR)
    return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, status, cause->native_code,
        "cas.import", cause->detail);
  return dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, status, cause->native_code,
      "cas.import", cause->detail);
}
static dml_service_code collect_manifest(dml_commit_graph *g, const dml_cas_pointer *p,
    const char *manifests, dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, void *ctx,
    uint64_t *piece_count, uint64_t *piece_bytes, dml_service_error *e) {
  char *path = object_path(manifests, p->manifest_sha256);
  if (!path) return fail(e, DML_SERVICE_RESOURCE_ERROR, "path allocation failed");
  dml_service_code code = dml_graph_flush(g, e);
  if (!code) code = fetch(ctx, DML_CAS_MANIFEST, p->manifest_sha256, 0, path, e);
  dml_manifest *m = NULL; dml_manifest_info info = {0};
  if (!code) code = dml_manifest_open(path, p->manifest_sha256, &m, e);
  if (!code) code = dml_manifest_get_info(m, &info, e);
  if (!code && (info.root_count != 1 || memcmp(info.roots[0].bytes, p->root.bytes, 16) ||
      memcmp(info.stream_sha256, p->stream_sha256, 32)))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "published manifest pointer mismatch");
  if (!code && probe) {
    dml_manifest_row row = {.size = info.manifest_bytes};
    memcpy(row.sha256, p->manifest_sha256, 32);
    code = probe(ctx, DML_CAS_MANIFEST, &row, 1, e);
  }
  for (uint64_t i = 0; !code && i < info.record_count; i++) {
    bool has = false, found = false; dml_manifest_row row = {0}, previous = {0};
    code = dml_manifest_next(m, &has, &row, e);
    if (!code && !has) code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "manifest rows disappeared");
    uint8_t key[33] = {'P'}; memcpy(key+1, row.sha256, 32);
    if (!code) code = dml_graph_get(g, key, sizeof(key), &previous, sizeof(previous), &found, e);
    if (!code && found && (previous.kind != row.kind || previous.size != row.size ||
        memcmp(previous.id.bytes, row.id.bytes, 16)))
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "conflicting published typed piece");
    if (!code && !found && *piece_count == DML_GRAPH_MAX_COUNT)
      code = fail(e, DML_SERVICE_INVALID_BOUNDS, "piece plan exceeds record bound");
    if (!code && !found && (row.size > CAS_BYTE_LIMIT || *piece_bytes > CAS_BYTE_LIMIT-row.size))
      code = fail(e, DML_SERVICE_INVALID_BOUNDS, "distinct piece plan exceeds 1 TiB");
    if (!code && !found) {
      code = dml_graph_put(g, key, sizeof(key), &row, sizeof(row), e);
      if (!code) { ++*piece_count; *piece_bytes += row.size; }
    }
  }
  dml_manifest_close(m); free(path); return code;
}
static dml_service_code fetch_pieces(dml_commit_graph *g, const char *pieces,
    dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, void *ctx, dml_service_error *e) {
  uint8_t key[33] = {0}; size_t keylen = 0; bool eof = false;
  dml_service_code code = DML_SERVICE_OK;
  while (!code && !eof) {
    dml_manifest_row rows[DML_REF_BATCH_MAX]; size_t count = 0;
    while (!code && count < DML_REF_BATCH_MAX) {
      bool found = false;
      code = dml_graph_scan(g, 'P', key, &keylen, sizeof(key), &rows[count], sizeof(rows[count]), &found, e);
      if (code || !found) { eof = !found; break; }
      count++;
    }
    if (!code) code = dml_graph_flush(g, e);
    if (!code && count && probe) code = probe(ctx, DML_CAS_PIECE, rows, count, e);
    for (size_t i = 0; !code && i < count; i++) {
      char *path = object_path(pieces, rows[i].sha256);
      if (!path) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "path allocation failed");
      if (!code) code = fetch(ctx, DML_CAS_PIECE, rows[i].sha256, rows[i].size, path, e);
      if (!code) code = dml_manifest_check_piece(path, &rows[i], e);
      free(path);
    }
  }
  return code;
}
dml_service_code dml_cas_validate_then(dml_cas_snapshot *s, dml_cas_fetch_fn fetch,
    dml_cas_probe_fn probe, void *ctx, const char *parent, size_t map_size,
    dml_cas_checked_fn checked, void *checked_ctx, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e) e = &local;
  if (overlaps(e, sizeof(*e), s, s ? sizeof(*s) : 0) ||
      overlaps(e, sizeof(*e), parent, parent ? strlen(parent)+1 : 0)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!s || s->busy || !fetch || (parent && !*parent))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "snapshot, fetch and scratch parent required");
  if (map_size < 1048576) return fail(e, DML_SERVICE_INVALID_BOUNDS, "explicit import map must be at least 1 MiB");
  dml_service_error_clear(e);
  /* Metadata-only administration can release dangling refs. Cross-pointer
   * closure claims belong to planning, not pointer grammar at snapshot open. */
  for (size_t i = 0; i < s->count; i++)
    for (size_t j = 0; j < i; j++) {
      const dml_cas_pointer *a = &s->pointers[i], *b = &s->pointers[j];
      if (!memcmp(a->manifest_sha256, b->manifest_sha256, 32) &&
          (memcmp(a->root.bytes, b->root.bytes, 16) || memcmp(a->stream_sha256, b->stream_sha256, 32)))
        return fail(e, DML_SERVICE_INTEGRITY_ERROR, "conflicting manifest identity");
    }
  s->busy = true;
  dml_commit_graph g = {0};
  dml_service_code code = dml_graph_open_at(&g, parent, ".dml-cas-", e);
  char *pieces = NULL, *manifests = NULL, *stream = NULL, *repository = NULL, *scratch = NULL;
  if (!code) {
    pieces = join(g.directory, "pieces"); manifests = join(g.directory, "manifests");
    stream = join(g.directory, "stream"); repository = join(g.directory, "repository");
    scratch = join(g.directory, "import-index");
    if (!pieces || !manifests || !stream || !repository || !scratch)
      code = fail(e, DML_SERVICE_RESOURCE_ERROR, "scratch path allocation failed");
  }
  bool pieces_owned = false, manifests_owned = false;
  if (!code) { if (make_dir(pieces)) code = io(e, "pieces directory create failed"); else pieces_owned = true; }
  if (!code) { if (make_dir(manifests)) code = io(e, "manifest directory create failed"); else manifests_owned = true; }
  size_t unique[DML_REF_BATCH_MAX], count = 0; uint64_t piece_count = 0, piece_bytes = 0;
  for (size_t i = 0; !code && i < s->count; i++) {
    bool seen = false;
    for (size_t j = 0; j < count; j++) if (!memcmp(s->pointers[i].manifest_sha256, s->pointers[unique[j]].manifest_sha256, 32)) seen = true;
    if (seen) continue;
    unique[count++] = i;
    code = collect_manifest(&g, &s->pointers[i], manifests, fetch, probe, ctx, &piece_count, &piece_bytes, e);
  }
  if (!code) code = fetch_pieces(&g, pieces, fetch, probe, ctx, e);
  if (!code) code = dml_graph_flush(&g, e);
  dml_repo *repo = NULL; dml_error cause = {0}; bool repo_owned = false;
  if (!code && (count || checked)) {
    dml_repo_options options = {.create = true, .map_size = map_size};
    /* A fresh private path only. Even partially failed initialization is ours. */
    repo_owned = true;
    code = core(dml_repo_open(repository, &options, &repo, &cause), &cause, e);
  }
  for (size_t i = 0; !code && i < count; i++) {
    const dml_cas_pointer *p = &s->pointers[unique[i]];
    char *path = object_path(manifests, p->manifest_sha256);
    dml_manifest *m = NULL;
    if (!path) code = fail(e, DML_SERVICE_RESOURCE_ERROR, "path allocation failed");
    if (!code) code = dml_manifest_open(path, p->manifest_sha256, &m, e);
    if (!code) code = dml_manifest_assemble(m, g.directory, stream, parent, e);
    dml_manifest_close(m); free(path);
    dml_object_id root = {0};
    if (!code) code = core(dml_repo_import_file(repo, stream, scratch, &root, &cause), &cause, e);
    if (!code && memcmp(root.bytes, p->root.bytes, 16))
      code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "scratch imported root mismatch");
    remove_owned(stream, false, &code, e);
  }
  if (!code && checked) code = checked(repo, g.directory, checked_ctx, e);
  if (repo) {
    dml_status status = dml_repo_close(&repo, &cause);
    if (status != DML_OK) {
      if (!code) code = core(status, &cause, e);
      else cleanup_failure(e, &code, cause.native_code ? cause.native_code : EIO);
    }
  }
  if (repo_owned) clean_objects(repository, &code, e);
  remove_owned(stream, false, &code, e);
  if (pieces_owned) clean_objects(pieces, &code, e);
  if (manifests_owned) clean_objects(manifests, &code, e);
  free(pieces); free(manifests); free(stream); free(repository); free(scratch);
  int cleanup = dml_graph_close(&g, e);
  if (cleanup) cleanup_failure(e, &code, cleanup);
  s->busy = false;
  if (!code) dml_service_error_clear(e);
  return code;
}
dml_service_code dml_cas_snapshot_validate(dml_cas_snapshot *s, dml_cas_fetch_fn fetch,
    dml_cas_probe_fn probe, void *ctx, const char *parent, size_t map_size, dml_service_error *e) {
  return dml_cas_validate_then(s, fetch, probe, ctx, parent, map_size, NULL, NULL, e);
}
char *dml_cas_private_join(const char *parent, const char *name) { return join(parent, name); }
char *dml_cas_private_object_path(const char *directory, const uint8_t digest[32]) { return object_path(directory, digest); }
void dml_cas_private_remove(const char *path, bool directory, dml_service_code *code, dml_service_error *e) {
  remove_owned(path, directory, code, e);
}

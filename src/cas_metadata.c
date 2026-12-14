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
#include "cas_pack_internal.h"
#include "fs_identity.h"
#include "admin_internal.h"
#include "sha256.h"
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
  size_t count;
  bool busy;
};
static dml_service_code fail(dml_service_error *e, dml_service_code code, const char *detail) {
  return dml_service_fail(e, code,
      code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY :
      code == DML_SERVICE_INTEGRITY_ERROR ? DML_INTEGRITY_ERROR : DML_OK,
      0, "cas.metadata", detail);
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
static bool pack_descriptor(yyjson_val *key, yyjson_val *v, dml_cas_pack_info *p) {
  uint64_t records = 0;
  if (!FIELDS(v, "index_offset", "index_sha256", "records", "size") ||
      !hex_decode(key, p->sha256, 32) ||
      !hex_decode(yyjson_obj_get(v, "index_sha256"), p->index_sha256, 32) ||
      !uint64_value(yyjson_obj_get(v, "index_offset"), &p->index_offset) ||
      !uint64_value(yyjson_obj_get(v, "size"), &p->size) ||
      !uint64_value(yyjson_obj_get(v, "records"), &records)) return false;
  if (p->size <= 56 || p->size > (UINT64_C(1)<<31) || p->index_offset < 12 ||
      p->index_offset > p->size-44 || p->size-p->index_offset > (UINT64_C(64)<<20) ||
      !records || records > DML_GRAPH_MAX_COUNT || records > (UINT64_C(64)<<20)/36) return false;
  p->records = (uint32_t)records;
  return true;
}
static dml_service_code parse(dml_cas_snapshot *s, dml_service_error *e) {
  yyjson_doc *doc = yyjson_read_opts((char *)s->metadata.data, s->metadata.len,
      YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "metadata parser allocation failed");
  yyjson_val *root = yyjson_doc_get_root(doc);
  uint64_t version = 0, ttl = 0;
  dml_service_code code = DML_SERVICE_OK;
  if (!equals(yyjson_obj_get(root, "profile"), "dml-cas-packed-v1") ||
      !uint64_value(yyjson_obj_get(root, "version"), &version) || version != 1)
    code = fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, "unsupported CAS metadata profile/version");
  bool has_ttl = yyjson_obj_get(root, "receipt_ttl_seconds") != NULL;
  if (!code && !(has_ttl ? FIELDS(root, "profile", "version", "heads", "tags", "receipts", "packs", "receipt_ttl_seconds") :
      FIELDS(root, "profile", "version", "heads", "tags", "receipts", "packs")))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "unknown/missing metadata fields");
  if (!code && has_ttl && !yyjson_is_null(yyjson_obj_get(root, "receipt_ttl_seconds")) &&
      (!uint64_value(yyjson_obj_get(root, "receipt_ttl_seconds"), &ttl) || !ttl))
    code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid receipt TTL");
  const char *namespaces[] = {"heads", "tags", "receipts", "packs"};
  for (size_t k = 0; !code && k < 4; k++) {
    yyjson_val *map = yyjson_obj_get(root, namespaces[k]);
    if (!yyjson_is_obj(map)) { code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "metadata maps required"); break; }
    size_t i, maximum; yyjson_val *key, *value;
    yyjson_obj_foreach(map, i, maximum, key, value) {
      if (k != 3 && !name(key)) { code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid metadata name"); break; }
      if (k < 2) {
        uint8_t id[16];
        if (!hex_decode(value, id, sizeof(id))) code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "raw commit ID required");
      } else if (k == 3) {
        dml_cas_pack_info pack = {0};
        if (!pack_descriptor(key, value, &pack)) code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "invalid pack descriptor");
        else ++s->count;
      } else {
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
        if (!code && (!yyjson_is_null(yyjson_obj_get(intent, "stream_sha256")) ||
            !yyjson_is_null(yyjson_obj_get(intent, "manifest_sha256")) ||
            yyjson_arr_size(yyjson_obj_get(intent, "pointers"))))
          code = fail(e, DML_SERVICE_INTEGRITY_ERROR, "packed receipt payload mode required");
      }
      if (code) break;
    }
  }
  yyjson_doc_free(doc);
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
  static const char initial[] = "{\"heads\":{},\"packs\":{},\"profile\":\"dml-cas-packed-v1\",\"receipts\":{},\"tags\":{},\"version\":1}";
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
size_t dml_cas_snapshot_pack_count(const dml_cas_snapshot *s) { return s ? s->count : 0; }
dml_service_code dml_cas_snapshot_pack(const dml_cas_snapshot *s, size_t i,
    dml_cas_pack_info *out, dml_service_error *e) {
  dml_service_code code = output(s, out, sizeof(*out), e);
  if (code) return code;
  if (i >= s->count) return fail(e, DML_SERVICE_INVALID_BOUNDS, "pack index outside catalog");
  yyjson_doc *doc = yyjson_read_opts((char *)s->metadata.data, s->metadata.len,
      YYJSON_READ_NUMBER_AS_RAW, &allocator, NULL);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "metadata allocation failed");
  yyjson_val *map = yyjson_obj_get(yyjson_doc_get_root(doc), "packs"), *key, *value;
  size_t index, maximum; dml_cas_pack_info pack = {0};
  yyjson_obj_foreach(map, index, maximum, key, value) {
    if (index == i) { (void)pack_descriptor(key, value, &pack); break; }
  }
  yyjson_doc_free(doc); *out = pack; dml_service_error_clear(e); return DML_SERVICE_OK;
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
dml_service_code dml_cas_catalog_open(dml_cas_catalog *c,
    const dml_cas_snapshot *s, const char *repository, const char *cache,
    const char *parent, dml_service_error *e) {
  if (!c || !empty(c,sizeof(*c)) || !s) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"fresh catalog and snapshot required");
  dml_service_code code=dml_graph_open_at(&c->graph,parent,".dml-cas-catalog-",e);
  if (!code) { c->snapshot=s; c->cache_repository=repository; c->cache_override=cache; c->parent=parent; }
  return code;
}
static void member_key(uint8_t key[18],dml_record_type type,const dml_object_id *id) {
  key[0]='i'; key[1]=(uint8_t)type; memcpy(key+2,id->bytes,16);
}
dml_service_code dml_cas_catalog_member(dml_cas_catalog *c,
    dml_record_type type,const dml_object_id *id,dml_cas_member *member,
    bool *found,dml_service_error *e) {
  uint8_t key[18]; member_key(key,type,id);
  return dml_graph_get(&c->graph,key,sizeof(key),member,sizeof(*member),found,e);
}
dml_service_code dml_cas_catalog_index(dml_cas_catalog *c,
    const dml_cas_pack_info *pack,dml_cas_pack_index *index,dml_service_error *e) {
  uint64_t position=0; bool found=false; uint8_t indexed[33]={'k'},present=0;
  memcpy(indexed+1,pack->sha256,32);
  dml_service_code code=dml_graph_get(&c->graph,indexed,sizeof(indexed),&present,1,&found,e);
  if (code || found) return code;
  while (!code) {
    dml_cas_pack_entry entry={0};
    code=dml_cas_pack_index_next(index,&position,&entry,&found,e);
    if (code || !found) break;
    dml_cas_member old={0},row={.pack=*pack,.entry=entry}; bool present=false;
    code=dml_cas_catalog_member(c,entry.type,&entry.id,&old,&present,e);
    if (!code && c->entries==DML_GRAPH_MAX_COUNT)
      code=fail(e,DML_SERVICE_INVALID_BOUNDS,"catalog entry limit");
    if (!code) {
      uint8_t alternate[50]; member_key(alternate,entry.type,&entry.id);
      alternate[0]='d'; memcpy(alternate+18,pack->sha256,32);
      code=dml_graph_put(&c->graph,alternate,sizeof(alternate),&row,sizeof(row),e);
      if (!code) c->entries++;
    }
    if (!code && (!present || memcmp(pack->sha256,old.pack.sha256,32)<0)) {
      uint8_t key[18]; member_key(key,entry.type,&entry.id);
      code=dml_graph_put(&c->graph,key,sizeof(key),&row,sizeof(row),e);
    }
  }
  if (!code) { present=1; code=dml_graph_put(&c->graph,indexed,sizeof(indexed),&present,1,e); }
  return code;
}
dml_service_code dml_cas_catalog_load(dml_cas_catalog *c,
    dml_cas_fetch_fn fetch,void *ctx,dml_service_error *e) {
  if (!c || !c->snapshot || !fetch) return fail(e,DML_SERVICE_INVALID_ARGUMENT,"catalog and fetch required");
  dml_service_code code=DML_SERVICE_OK;
  for (size_t i=0; !code && i<dml_cas_snapshot_pack_count(c->snapshot); i++) {
    dml_cas_pack_info pack={0}; dml_cas_pack_index *index=NULL; bool hit=false;
    code=dml_cas_snapshot_pack(c->snapshot,i,&pack,e);
    if (!code) code=dml_graph_flush(&c->graph,e);
    if (!code) code=dml_cas_pack_cache_open(c->cache_repository,c->cache_override,&pack,c->parent,&index,&hit,e);
    char *path=NULL;
    if (!code && !hit) {
      path=object_path(c->graph.directory,pack.sha256);
      if (!path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"index path allocation failed");
      if (!code) {
        code=fetch(ctx,pack.sha256,pack.size,true,pack.index_offset,pack.size-1,path,e);
        if (code==DML_SERVICE_NOT_FOUND) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"catalogued pack index is missing");
      }
      if (!code) code=dml_cas_pack_index_open(path,&pack,c->parent,&index,e);
      if (!code) code=dml_cas_pack_cache_store(c->cache_repository,c->cache_override,path,&pack,c->parent,e);
    }
    if (!code) code=dml_cas_catalog_index(c,&pack,index,e);
    dml_cas_pack_index_close(index); remove_owned(path,false,&code,e); free(path);
  }
  if (!code) code=dml_graph_flush(&c->graph,e);
  return code;
}
dml_service_code dml_cas_catalog_roots(dml_cas_catalog *c,dml_service_error *e) {
  yyjson_doc *doc=yyjson_read_opts((char *)c->snapshot->metadata.data,c->snapshot->metadata.len,
      YYJSON_READ_NUMBER_AS_RAW,&allocator,NULL);
  if (!doc) return fail(e,DML_SERVICE_RESOURCE_ERROR,"root metadata allocation failed");
  dml_service_code code=DML_SERVICE_OK;
  const char *namespaces[]={"heads","tags"};
  for (size_t k=0; !code && k<2; k++) {
    yyjson_val *map=yyjson_obj_get(yyjson_doc_get_root(doc),namespaces[k]),*key,*value;
    size_t i,n;
    yyjson_obj_foreach(map,i,n,key,value) {
      (void)key; dml_object_id id={0}; (void)hex_decode(value,id.bytes,16);
      dml_cas_member member={0}; bool found=false;
      code=dml_cas_catalog_member(c,DML_REC_COMMIT,&id,&member,&found,e);
      if (!code && !found) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"live ref root absent from catalog");
      if (code) break;
    }
  }
  yyjson_doc_free(doc); return code;
}
static bool body_name(const char *name) {
  if (strlen(name)!=69 || strcmp(name+64,".pack")) return false;
  for (size_t i=0;i<64;i++) if (!((name[i]>='0'&&name[i]<='9')||(name[i]>='a'&&name[i]<='f'))) return false;
  return true;
}
static void clean_bodies(const char *directory,dml_service_code *code,dml_service_error *e) {
  if (!directory) return;
#ifdef _WIN32
  char pattern[65536]; wchar_t w[32768];
  int n=snprintf(pattern,sizeof(pattern),"%s/*",directory);
  if (n<0||(size_t)n>=sizeof(pattern)) { cleanup_failure(e,code,ENAMETOOLONG); return; }
  WIN32_FIND_DATAW entry; HANDLE find=wide(pattern,w)?FindFirstFileW(w,&entry):INVALID_HANDLE_VALUE;
  if (find==INVALID_HANDLE_VALUE) return;
  do {
    char name[1024];
    if (!WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,entry.cFileName,-1,name,sizeof(name),NULL,NULL)) { cleanup_failure(e,code,EIO); continue; }
    if (!body_name(name)) continue;
    char path[65536]; n=snprintf(path,sizeof(path),"%s/%s",directory,name);
    if (n<0||(size_t)n>=sizeof(path)) cleanup_failure(e,code,ENAMETOOLONG);
    else remove_owned(path,false,code,e);
  } while (FindNextFileW(find,&entry));
  DWORD end=GetLastError(); FindClose(find); if (end!=ERROR_NO_MORE_FILES) cleanup_failure(e,code,EIO);
#else
  DIR *dir=opendir(directory); if (!dir) { if (errno!=ENOENT) cleanup_failure(e,code,errno); return; }
  struct dirent *entry; errno=0;
  while ((entry=readdir(dir))) {
    if (body_name(entry->d_name)) {
      char path[65536]; int n=snprintf(path,sizeof(path),"%s/%s",directory,entry->d_name);
      if (n<0||(size_t)n>=sizeof(path)) cleanup_failure(e,code,ENAMETOOLONG);
      else remove_owned(path,false,code,e);
    }
    errno=0;
  }
  int failure=errno; if (closedir(dir)&&!failure) failure=errno;
  if (failure) cleanup_failure(e,code,failure);
#endif
}
int dml_cas_catalog_close(dml_cas_catalog *c,dml_service_error *e) {
  dml_service_code code=DML_SERVICE_OK; dml_service_error cleanup={0};
  if (c->graph.owned) clean_bodies(c->graph.directory,&code,&cleanup);
  int result=dml_graph_close(&c->graph,&cleanup);
  if (!result && code) result=cleanup.native_code?cleanup.native_code:EIO;
  if (result&&e) {
    if (!e->code) *e=cleanup;
    else if (!e->cleanup_native_code) {
      e->cleanup_native_code=cleanup.cleanup_native_code?cleanup.cleanup_native_code:result;
      snprintf(e->cleanup_detail,sizeof(e->cleanup_detail),"%s",cleanup.cleanup_detail[0]?cleanup.cleanup_detail:"owned catalog cleanup failed");
    }
  }
  memset(c,0,sizeof(*c)); return result;
}
dml_service_code dml_cas_snapshot_validate(dml_cas_snapshot *s,bool deep,
    dml_cas_fetch_fn fetch,void *ctx,const char *parent,size_t map_size,dml_service_error *e) {
  if (dml_cas_snapshot_alias(s,e,sizeof(*e)) || overlaps(e,sizeof(*e),parent,parent?strlen(parent)+1:0))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!s || s->busy || !fetch || (parent && !*parent))
    return fail(e,DML_SERVICE_INVALID_ARGUMENT,"snapshot, fetch and scratch parent required");
  if (map_size<1048576) return fail(e,DML_SERVICE_INVALID_BOUNDS,"import map must be at least 1 MiB");
  s->busy=true; dml_cas_catalog catalog={0};
  dml_service_code code=dml_cas_catalog_open(&catalog,s,NULL,NULL,parent,e);
  if (!code) code=dml_cas_catalog_load(&catalog,fetch,ctx,e);
  if (!code) code=dml_cas_catalog_roots(&catalog,e);
  if (!code && deep) code=dml_cas_catalog_validate_deep(&catalog,fetch,ctx,map_size,e);
  int cleanup=dml_cas_catalog_close(&catalog,e);
  if (cleanup) cleanup_failure(e,&code,cleanup);
  s->busy=false;
  if (!code) dml_service_error_clear(e);
  return code;
}
static bool saved_descriptor(yyjson_val *v,dml_cas_pack_info *p) {
  uint64_t records=0;
  return FIELDS(v,"sha256","size","index_offset","index_sha256","records") &&
      hex_decode(yyjson_obj_get(v,"sha256"),p->sha256,32) &&
      hex_decode(yyjson_obj_get(v,"index_sha256"),p->index_sha256,32) &&
      uint64_value(yyjson_obj_get(v,"size"),&p->size) &&
      uint64_value(yyjson_obj_get(v,"index_offset"),&p->index_offset) &&
      uint64_value(yyjson_obj_get(v,"records"),&records) &&
      p->size>56 && p->size<=(UINT64_C(1)<<31) && p->index_offset>=12 &&
      p->index_offset<=p->size-44 && p->size-p->index_offset<=(UINT64_C(64)<<20) &&
      records && records<=DML_GRAPH_MAX_COUNT && records<=(UINT64_C(64)<<20)/36 &&
      (p->records=(uint32_t)records,true);
}
dml_service_code dml_cas_plan_load(const char *directory,dml_bytes intent,bool push,
    const char *parent,dml_commit_graph *rows,uint8_t prefix,bool *found,bool *complete,dml_service_error *e) {
  dml_fs_handle data,artifacts; dml_fs_init(&data); dml_fs_init(&artifacts);
  dml_buffer raw={0},canonical={0}; yyjson_doc *doc=NULL;
  dml_service_code code=dml_admin_packed_data_validate(directory,intent,e);
  if (!code) code=dml_fs_open(directory,false,&data,e);
  if (!code) code=dml_fs_read(&data,"plan.json",DML_CAS_METADATA_MAX_SIZE,true,&raw,e);
  bool exists=raw.data!=NULL,all=true;
  if (!code && exists) {
    dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false};
    code=dml_structured_canonicalize((dml_bytes){raw.data,raw.len},&options,&canonical,e);
    if (!code && (raw.len!=canonical.len || memcmp(raw.data,canonical.data,raw.len))) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"noncanonical saved packed plan");
    if (!code) { doc=yyjson_read_opts((char *)raw.data,raw.len,YYJSON_READ_NUMBER_AS_RAW,&allocator,NULL); if (!doc) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved plan allocation failed"); }
  }
  yyjson_val *root=doc?yyjson_doc_get_root(doc):NULL,*packs=yyjson_obj_get(root,"packs");
  if (!code && exists) {
    uint64_t version=0; uint8_t wanted[32],actual[32],metadata[32];
    code=dml_operation_digest(intent,wanted,e);
    if (!code && (!FIELDS(root,"profile","version","action","intent_sha256","metadata_sha256","packs") ||
        !equals(yyjson_obj_get(root,"profile"),"dml-packed-plan-v1") ||
        !uint64_value(yyjson_obj_get(root,"version"),&version) || version!=1 ||
        !equals(yyjson_obj_get(root,"action"),push?"push":"fetch") ||
        !hex_decode(yyjson_obj_get(root,"intent_sha256"),actual,32) || memcmp(wanted,actual,32) ||
        !hex_decode(yyjson_obj_get(root,"metadata_sha256"),metadata,32) || !yyjson_is_arr(packs)))
      code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"saved plan identity or grammar differs");
    uint8_t previous[32]={0}; size_t i,n; yyjson_val *row;
    yyjson_arr_foreach(packs,i,n,row) {
      if (code) break;
      dml_cas_pack_info pack={0};
      if (!saved_descriptor(row,&pack) || (i&&memcmp(previous,pack.sha256,32)>=0)) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"invalid or unsorted saved pack descriptor");
      memcpy(previous,pack.sha256,32);
    }
  }
  char *subdirectory=exists&&!code?join(directory,push?"packs":"downloads"):NULL;
  bool has_directory=false;
  if (exists && !code && !subdirectory) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved artifact path allocation failed");
  if (!code && exists) {
    code=dml_fs_open(subdirectory,false,&artifacts,e);
    if (code==DML_SERVICE_NOT_FOUND) { code=DML_SERVICE_OK; dml_service_error_clear(e); }
    else if (!code) has_directory=true;
  }
  size_t i,n; yyjson_val *row;
  yyjson_arr_foreach(packs,i,n,row) {
    if (code) break;
    dml_cas_pack_info pack={0}; (void)saved_descriptor(row,&pack); char digest[65]; digest_hex(pack.sha256,digest);
    dml_fs_metadata before={0},after={0};
    if (!has_directory) { all=false; continue; }
    code=dml_fs_stat(&artifacts,digest,&before,e);
    if (code==DML_SERVICE_NOT_FOUND) { code=DML_SERVICE_OK; all=false; dml_service_error_clear(e); continue; }
    if (!code && (before.type!=DML_FS_FILE || before.links!=1 || before.size!=pack.size)) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"saved pack is not an exact private regular file");
    char *path=!code?join(subdirectory,digest):NULL;
    if (!code&&!path) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved pack path allocation failed");
    dml_cas_pack_info verified={0};
    if (!code) code=dml_cas_pack_complete_descriptor(path,&pack,&verified,e);
    if (!code) code=dml_cas_pack_validate(path,&verified,parent,e);
    if (!code) code=dml_fs_stat(&artifacts,digest,&after,e);
    if (!code&&!dml_fs_same(&before,&after)) code=fail(e,DML_SERVICE_INTEGRITY_ERROR,"saved pack changed during verification");
    if (!code) { uint8_t key[33]; key[0]=prefix; memcpy(key+1,pack.sha256,32); code=dml_graph_put(rows,key,sizeof(key),&verified,sizeof(verified),e); }
    free(path);
  }
  if (!code && exists) code=dml_graph_flush(rows,e);
  dml_fs_close(&artifacts); dml_fs_close(&data); free(subdirectory); yyjson_doc_free(doc); dml_buffer_free(&raw); dml_buffer_free(&canonical);
  if (!code) { *found=exists; *complete=all; dml_service_error_clear(e); }
  return code;
}
dml_service_code dml_cas_plan_save(const char *directory,dml_bytes intent,dml_bytes metadata,
    bool push,dml_commit_graph *rows,uint8_t prefix,dml_service_error *e) {
  yyjson_mut_doc *doc=yyjson_mut_doc_new(&allocator);
  yyjson_mut_val *root=doc?yyjson_mut_obj(doc):NULL,*packs=doc?yyjson_mut_arr(doc):NULL;
  uint8_t digest[32]; char intent_hash[65],metadata_hash[65];
  dml_service_code code=dml_operation_digest(intent,digest,e);
  if (!code) digest_hex(digest,intent_hash);
  dml_sha256(metadata.data,metadata.len,digest); digest_hex(digest,metadata_hash);
  bool ok=!code&&root&&packs&&yyjson_mut_obj_add_str(doc,root,"profile","dml-packed-plan-v1")&&
      yyjson_mut_obj_add_uint(doc,root,"version",1)&&yyjson_mut_obj_add_str(doc,root,"action",push?"push":"fetch")&&
      yyjson_mut_obj_add_strcpy(doc,root,"intent_sha256",intent_hash)&&yyjson_mut_obj_add_strcpy(doc,root,"metadata_sha256",metadata_hash)&&yyjson_mut_obj_add_val(doc,root,"packs",packs);
  if (!code&&!ok) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved plan allocation failed");
  uint8_t key[33]={0}; size_t keylen=0;
  while (!code) {
    dml_cas_pack_info pack={0}; bool has=false;
    code=dml_graph_scan(rows,prefix,key,&keylen,sizeof(key),&pack,sizeof(pack),&has,e);
    if (code||!has) break;
    char sha[65],index[65]; digest_hex(pack.sha256,sha); digest_hex(pack.index_sha256,index);
    yyjson_mut_val *row=yyjson_mut_obj(doc);
    if (!row || !yyjson_mut_obj_add_strcpy(doc,row,"sha256",sha) || !yyjson_mut_obj_add_strcpy(doc,row,"index_sha256",index) ||
        !yyjson_mut_obj_add_uint(doc,row,"size",pack.size) || !yyjson_mut_obj_add_uint(doc,row,"index_offset",pack.index_offset) ||
        !yyjson_mut_obj_add_uint(doc,row,"records",pack.records) || !yyjson_mut_arr_append(packs,row)) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved descriptor allocation failed");
  }
  size_t size=0; char *bytes=!code?yyjson_mut_val_write_opts(root,0,&allocator,&size,NULL):NULL;
  if (!code&&!bytes) code=fail(e,DML_SERVICE_RESOURCE_ERROR,"saved plan JSON allocation failed");
  dml_buffer encoded={0};
  if (!code) { dml_structured_options options={DML_CAS_METADATA_MAX_SIZE,DML_CAS_METADATA_MAX_SIZE,false}; code=dml_structured_canonicalize((dml_bytes){(uint8_t *)bytes,size},&options,&encoded,e); }
  dml_fs_handle data; dml_fs_init(&data);
  if (!code) code=dml_fs_open(directory,false,&data,e);
  if (!code) code=dml_fs_write(&data,"plan.json",(dml_bytes){encoded.data,encoded.len},true,e);
  dml_fs_close(&data); dml_buffer_free(&encoded); free(bytes); yyjson_mut_doc_free(doc); return code;
}
void dml_cas_private_clean(const char *path,dml_service_code *code,dml_service_error *e) {
  clean_objects(path,code,e);
}
char *dml_cas_private_join(const char *parent, const char *name) { return join(parent, name); }
char *dml_cas_private_object_path(const char *directory, const uint8_t digest[32]) { return object_path(directory, digest); }
void dml_cas_private_remove(const char *path, bool directory, dml_service_code *code, dml_service_error *e) {
  remove_owned(path, directory, code, e);
}

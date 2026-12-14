#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/admin.h"
#include "admin_internal.h"
#include "dml/manifest.h"
#include "encoding.h"
#include "fs_identity.h"
#include "service_internal.h"
#include "sha256.h"

#ifdef DML_ADMIN_TEST_LIMITS
#undef DML_ADMIN_MAX_ENTRIES
#undef DML_ADMIN_MAX_METADATA_BYTES
#undef DML_ADMIN_MAX_DEPTH
#define DML_ADMIN_MAX_ENTRIES 32u
#define DML_ADMIN_MAX_METADATA_BYTES (32u * 1024u)
#define DML_ADMIN_MAX_DEPTH 16u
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
#ifdef DML_ADMIN_TEST
extern void *dml_admin_test_malloc(size_t);
#define admin_malloc dml_admin_test_malloc
#else
#define admin_malloc malloc
#endif
#define NO_INDEX SIZE_MAX
#define ARTIFACT_MAX (UINT64_C(1) << 40)
#define MANIFEST_MAX (UINT64_C(2) << 30)
#define PIECE_MAX ((UINT64_C(16) << 20) + 24)
#define PACKED_PLAN_MAX (1u << 20)
#define SIDECAR ".dml-incremental-sync-v1"
#define STAGING_PROFILE "dml-external-staging-admin-v1"
#define STATE_PROFILE "dml-caller-state-admin-v1"

typedef enum { ROOT, PIECES, MANIFESTS, CAPTURE, INVENTORY, PUBLISH, RECEIVE,
  MANIFEST, SPLIT, EXPORT } context;
typedef enum { DIRECTORY_RECORD, PIECE_RECORD, MANIFEST_RECORD, TEMP_RECORD, METADATA_RECORD, PLAN_RECORD, PACK_RECORD } record_kind;
typedef struct {
  dml_fs_handle fs;
  dml_fs_metadata info;
  size_t parent;
  char *name, *relative;
  bool remove, staging_keep;
} directory;
typedef struct {
  char *path, *name;
  dml_fs_metadata info;
  record_kind kind;
  size_t parent;
  char digest[65];
} record;
typedef struct { char *path; const char *reason; } issue;
typedef struct {
  char *path, *action, *profile, *operation_id;
  const char *classification;
  size_t issue_start, issue_count;
} state_entry;
struct dml_admin_handle {
  dml_admin_kind kind;
  directory *directories;
  size_t directory_count, directory_capacity, root, repository;
  record *records;
  size_t record_count, record_capacity;
  issue *issues;
  size_t issue_count, issue_capacity;
  state_entry *states;
  size_t state_count, state_capacity;
  char **temporary_paths;
  size_t temporary_count, temporary_capacity;
  uint64_t piece_count, piece_bytes, manifest_count, manifest_bytes;
  uint64_t temporary_files, temporary_directories, temporary_bytes, artifact_bytes;
  size_t memory, entries;
  char *path, *selection_path, token[65];
  bool present, single, allowed, consumed;
  dml_buffer report;
};
static dml_service_code fail(dml_service_error *e, dml_service_code c, const char *s) {
  return dml_service_fail(e, c, c == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY : DML_OK,
    0, "administration", s);
}
static dml_service_code merge_close(dml_service_code primary, dml_service_error *e,
    dml_service_code secondary, const dml_service_error *close_error) {
  if (!secondary) return primary;
  if (!primary) { if (e) *e = *close_error; return secondary; }
  if (e && !e->cleanup_native_code) {
    e->cleanup_native_code = close_error->native_code;
    snprintf(e->cleanup_detail, sizeof(e->cleanup_detail), "%s", close_error->detail);
  }
  return primary;
}
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static void *memory(dml_admin_handle *h, size_t n, dml_service_error *e) {
  if (n > DML_ADMIN_MAX_METADATA_BYTES - h->memory) { fail(e, DML_SERVICE_INVALID_BOUNDS, "administration metadata bytes"); return NULL; }
  void *p = admin_malloc(n ? n : 1);
  if (!p) { fail(e, DML_SERVICE_RESOURCE_ERROR, "administration allocation"); return NULL; }
  h->memory += n; return p;
}
static char *copy(dml_admin_handle *h, const char *s, dml_service_error *e) {
  size_t n = strlen(s) + 1; char *p = memory(h, n, e);
  if (p) memcpy(p, s, n);
  return p;
}
static dml_service_code grow(dml_admin_handle *h, void **p, size_t used, size_t *capacity,
    size_t size, dml_service_error *e) {
  if (used < *capacity) return DML_SERVICE_OK;
  size_t n = *capacity ? *capacity * 2 : 16;
  if (n > DML_ADMIN_MAX_ENTRIES + 4u) n = DML_ADMIN_MAX_ENTRIES + 4u;
  if (n <= used) return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration entry count");
  void *q = memory(h, n * size, e);
  if (!q) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  if (used) memcpy(q, *p, used * size);
  free(*p); *p = q; *capacity = n; return DML_SERVICE_OK;
}
static char *joined(dml_admin_handle *h, const char *a, const char *b, dml_service_error *e) {
  if (!strcmp(a, ".")) return copy(h, b, e);
  size_t n = strlen(a) + strlen(b) + 2;
  if (n > 32769) { fail(e, DML_SERVICE_INVALID_BOUNDS, "administration path bytes"); return NULL; }
  char *p = memory(h, n, e);
  if (p) snprintf(p, n, "%s/%s", a, b);
  return p;
}
static char *full_path(dml_admin_handle *h, const char *a, const char *b, dml_service_error *e) {
  size_t an = strlen(a), n = an + strlen(b) + 2;
  if (n > 32769) { fail(e, DML_SERVICE_INVALID_BOUNDS, "administration path bytes"); return NULL; }
#ifdef _WIN32
  const char *separator = an && (a[an-1] == '/' || a[an-1] == '\\') ? "" : "\\";
#else
  const char *separator = an && a[an-1] == '/' ? "" : "/";
#endif
  char *p = memory(h, n, e); if (p) snprintf(p, n, "%s%s%s", a, separator, b); return p;
}
static void hash(const uint8_t *data, size_t n, char out[65]) {
  uint8_t digest[32]; dml_sha256(data, n, digest);
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) { out[i*2] = hex[digest[i] >> 4]; out[i*2+1] = hex[digest[i] & 15]; }
  out[64] = 0;
}
static void digest_text(const uint8_t digest[32], char out[65]) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < 32; i++) { out[i*2] = hex[digest[i] >> 4]; out[i*2+1] = hex[digest[i] & 15]; }
  out[64] = 0;
}
static bool hex_name(const char *s) {
  if (!s || strlen(s) != 64) return false;
  for (; *s; s++) if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return false;
  return true;
}
static const char *link_reason(const dml_fs_metadata *i) {
  return i->type == DML_FS_SYMLINK ? "symlink" : i->type == DML_FS_REPARSE ? "reparse" : NULL;
}
static dml_service_code add_issue(dml_admin_handle *h, const char *path, const char *reason, dml_service_error *e) {
  dml_service_code c = grow(h, (void **)&h->issues, h->issue_count, &h->issue_capacity, sizeof(*h->issues), e);
  if (c) return c;
  char *p = copy(h, path, e); if (!p) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  h->issues[h->issue_count++] = (issue){p, reason}; return DML_SERVICE_OK;
}
static dml_service_code add_record(dml_admin_handle *h, size_t parent, const char *name,
    const char *path, const dml_fs_metadata *info, record_kind kind, const char *digest, dml_service_error *e) {
  dml_service_code c = grow(h, (void **)&h->records, h->record_count, &h->record_capacity, sizeof(*h->records), e);
  if (c) return c;
  record r = {0}; r.path = copy(h, path, e); r.name = name ? copy(h, name, e) : NULL;
  if (!r.path || (name && !r.name)) { free(r.path); free(r.name); return e ? e->code : DML_SERVICE_RESOURCE_ERROR; }
  r.info = *info; r.kind = kind; r.parent = parent;
  if (digest) memcpy(r.digest, digest, 65);
  h->records[h->record_count++] = r; return DML_SERVICE_OK;
}
static dml_service_code open_directory(dml_admin_handle *h, const char *path, size_t parent,
    const char *name, const char *relative, const dml_fs_metadata *expected, size_t *out, dml_service_error *e) {
  dml_service_code c = grow(h, (void **)&h->directories, h->directory_count,
    &h->directory_capacity, sizeof(*h->directories), e);
  if (c) return c;
  directory d = {0}; dml_fs_init(&d.fs); d.parent = parent;
  c = dml_fs_open(path, false, &d.fs, e);
  if (!c) {
    size_t bytes = strlen(d.fs.path) + 1;
    if (bytes > DML_ADMIN_MAX_METADATA_BYTES - h->memory) c = fail(e, DML_SERVICE_INVALID_BOUNDS, "administration path metadata bytes");
    else h->memory += bytes;
  }
  if (!c) c = dml_fs_fstat(&d.fs, &d.info, e);
  if (!c && expected && !dml_fs_same(expected, &d.info)) c = fail(e, DML_SERVICE_CONFLICT, "changed directory identity");
  if (!c) {
    d.name = name ? copy(h, name, e) : NULL; d.relative = copy(h, relative, e);
    if ((name && !d.name) || !d.relative) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  }
  if (c) {
    dml_service_error close_error = {0}; dml_service_code closed = dml_fs_close_checked(&d.fs, &close_error);
    c = merge_close(c, e, closed, &close_error); free(d.name); free(d.relative); return c;
  }
  *out = h->directory_count; h->directories[h->directory_count++] = d; return DML_SERVICE_OK;
}
static dml_service_code names(dml_admin_handle *h, size_t index, char ***out, size_t *count, dml_service_error *e) {
  dml_service_code c = dml_fs_names(&h->directories[index].fs, DML_ADMIN_MAX_ENTRIES - h->entries, out, count, e);
  if (c) return c;
  h->entries += *count;
  /* Enumeration storage is transient, but still bounded by the native budget. */
  size_t bytes = *count * sizeof(char *);
  for (size_t i = 0; i < *count; i++) bytes += strlen((*out)[i]) + 1;
  if (bytes > DML_ADMIN_MAX_METADATA_BYTES - h->memory) {
    dml_fs_names_free(*out, *count); *out = NULL; *count = 0;
    return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration enumeration bytes");
  }
  h->memory += bytes; return DML_SERVICE_OK;
}
static dml_service_code directory_unchanged(dml_admin_handle *h, size_t index, dml_service_error *e) {
  directory *d = &h->directories[index]; dml_fs_metadata after;
  dml_service_code c = dml_fs_attached(&d->fs, e);
  if (!c) c = dml_fs_fstat(&d->fs, &after, e);
  if (!c && !dml_fs_same(&after, &d->info)) c = fail(e, DML_SERVICE_CONFLICT, "changed directory during scan");
  return c;
}
static bool suffix(const char *s) {
  if (strlen(s) != 8) return false;
  for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '_')) return false;
  return true;
}
static bool export_suffix(const char *s) {
  if (strlen(s) == 6) {
    bool ok = true;
    for (const char *p = s; *p; p++) if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9'))) ok = false;
    if (ok) return true;
  }
  for (unsigned i = 0; i < 3; i++) {
    unsigned n = 0;
    while (*s >= '0' && *s <= '9') { n++; s++; }
    if (!n || n > 10 || (i < 2 ? *s != '-' : *s != 0)) return false;
    if (i < 2) s++;
  }
  return true;
}
static bool prefix_suffix(const char *s, const char *prefix, bool native) {
  size_t n = strlen(prefix);
  return !strncmp(s, prefix, n) && (native ? export_suffix(s+n) : suffix(s+n));
}
static bool grammar(context ctx, const char *name, context *child, record_kind *kind, bool *dir) {
  *dir = false; *kind = TEMP_RECORD;
  if (ctx == ROOT) {
    if (!strcmp(name, "pieces")) *child = PIECES;
    else if (!strcmp(name, "manifests")) *child = MANIFESTS;
    else {
      static const char *prefixes[] = {".capture-", ".inventory-", ".publish-", ".receive-", ".manifest-"};
      bool found = false;
      for (unsigned i = 0; i < 5; i++) if (prefix_suffix(name, prefixes[i], false)) { *child = (context)(CAPTURE+i); found = true; break; }
      if (!found) return false;
    }
    *dir = true; return true;
  }
  if (ctx == PIECES || ctx == MANIFESTS) {
    if (hex_name(name)) { *kind = ctx == PIECES ? PIECE_RECORD : MANIFEST_RECORD; return true; }
    return prefix_suffix(name, ".incoming-", false) || prefix_suffix(name, ".incoming-", true);
  }
  static const char *children[][3] = {{"capture.dmll", "manifest", NULL}, {"frame", NULL, NULL},
    {"input.dmll", "scratch", NULL}, {"piece", NULL, NULL}, {"manifest", NULL, NULL},
    {"rows", "piece", NULL}, {"index", NULL, NULL}};
  for (unsigned i = 0; i < 3 && children[ctx-CAPTURE][i]; i++)
    if (!strcmp(name, children[ctx-CAPTURE][i])) return true;
  if (ctx == CAPTURE) {
    if (prefix_suffix(name, "dml-inventory-", false)) *child = SPLIT;
    else if (prefix_suffix(name, ".dml-export-", true)) *child = EXPORT;
    else return false;
    *dir = true; return true;
  }
  return false;
}
static dml_service_code scan_file(dml_admin_handle *h, size_t parent, const char *name,
    const char *path, const dml_fs_metadata *info, record_kind kind,
    dml_buffer *metadata_bytes, dml_service_error *e) {
  if (info->links != 1) return add_issue(h, path, "hardlink", e);
  uint64_t limit = kind == PIECE_RECORD ? PIECE_MAX : kind == MANIFEST_RECORD ? MANIFEST_MAX :
    kind == METADATA_RECORD ? (!strcmp(name, "intent.json") ? DML_OPERATION_MAX_SIZE : DML_OPERATION_MARKER_MAX_SIZE) :
    kind == PLAN_RECORD ? PACKED_PLAN_MAX : ARTIFACT_MAX;
  if (info->size > limit) return add_issue(h, path, "malformed", e);
  if (info->size > ARTIFACT_MAX - h->artifact_bytes) return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration artifact bytes");
  h->artifact_bytes += info->size;
  dml_fs_file file;
#ifdef _WIN32
  file.native = INVALID_HANDLE_VALUE;
#else
  file.native = -1;
#endif
  dml_service_code c = dml_fs_file_open(&h->directories[parent].fs, name, info, &file, e);
  if (c) {
    if (c == DML_SERVICE_CONFLICT || c == DML_SERVICE_RESOURCE_ERROR || c == DML_SERVICE_INVALID_BOUNDS) return c;
    return add_issue(h, path, kind == METADATA_RECORD ? "malformed" : "unreadable", e);
  }
  dml_sha256_context digest; dml_sha256_init(&digest);
  uint8_t block[65536], *raw = NULL;
  if (metadata_bytes) {
    raw = memory(h, (size_t)info->size + 1, e);
    if (!raw) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  }
  uint64_t total = 0;
  while (!c) {
    size_t got = 0; c = dml_fs_file_read(&file, block, sizeof(block), &got, e);
    if (c || !got) break;
    if (got > info->size - total) { c = fail(e, DML_SERVICE_CONFLICT, "changed artifact size"); break; }
    dml_sha256_update(&digest, block, got);
    if (raw) memcpy(raw + (size_t)total, block, got);
    total += got;
  }
  if (!c && total != info->size) c = fail(e, DML_SERVICE_CONFLICT, "changed artifact size");
  uint8_t actual[32]; char text[65]; dml_sha256_final(&digest, actual); digest_text(actual, text);
  bool malformed = false;
  if (!c && (kind == PIECE_RECORD || kind == MANIFEST_RECORD)) {
    malformed = strcmp(text, name) != 0;
    if (!malformed) c = dml_fs_file_rewind(&file, e);
    if (!malformed && !c) {
      if (kind == PIECE_RECORD) {
        dml_manifest_row row = {0}; c = dml_manifest_validate_piece_reader(dml_fs_file_read, &file, &row, e);
        if (!c && row.size != info->size) malformed = true;
      } else {
        dml_manifest_info manifest = {0}; c = dml_manifest_validate_reader(dml_fs_file_read, &file, NULL, &manifest, e);
        if (!c && manifest.manifest_bytes != info->size) malformed = true;
      }
      if (c && c != DML_SERVICE_RESOURCE_ERROR && c != DML_SERVICE_PERMISSION_DENIED) { malformed = true; c = DML_SERVICE_OK; }
    }
  }
  dml_fs_metadata after;
  if (!c) c = dml_fs_file_info(&file, &after, e);
  if (!c && !dml_fs_same(&after, info)) c = fail(e, DML_SERVICE_CONFLICT, "changed open artifact");
  dml_service_error close_error = {0};
  dml_service_code closed = dml_fs_file_close_checked(&file, &close_error);
  c = merge_close(c, e, closed, &close_error);
  if (!c) c = dml_fs_stat(&h->directories[parent].fs, name, &after, e);
  if (!c && !dml_fs_same(&after, info)) c = fail(e, DML_SERVICE_CONFLICT, "changed artifact entry");
  if (c) { free(raw); return c; }
  if (malformed) { free(raw); return add_issue(h, path, "malformed", e); }
  if (raw) {
    raw[info->size] = 0;
    dml_buffer canonical = {0}; dml_structured_options options = {(size_t)limit, (size_t)limit, true};
    c = dml_structured_canonicalize((dml_bytes){raw, (size_t)info->size}, &options, &canonical, e);
    dml_buffer_free(&canonical);
    if (c) {
      free(raw);
      if (c == DML_SERVICE_RESOURCE_ERROR) return c;
      return add_issue(h, path, "malformed", e);
    }
  }
  c = add_record(h, parent, name, path, info, kind, text, e);
  if (!c && metadata_bytes) *metadata_bytes = (dml_buffer){raw, (size_t)info->size}; else free(raw);
  if (c) return c;
  if (kind == PIECE_RECORD) { h->piece_count++; h->piece_bytes += info->size; }
  else if (kind == MANIFEST_RECORD) { h->manifest_count++; h->manifest_bytes += info->size; }
  else if (kind == TEMP_RECORD) { h->temporary_files++; h->temporary_bytes += info->size; }
  return DML_SERVICE_OK;
}
static dml_service_code temporary_path(dml_admin_handle *h, const char *path, dml_service_error *e) {
  dml_service_code c = grow(h, (void **)&h->temporary_paths, h->temporary_count,
    &h->temporary_capacity, sizeof(char *), e);
  if (c) return c;
  char *p = copy(h, path, e); if (!p) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  h->temporary_paths[h->temporary_count++] = p; return DML_SERVICE_OK;
}
static dml_service_code visit(dml_admin_handle *h, size_t index, context ctx,
    unsigned depth, dml_service_error *e) {
  if (depth > 5) return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration grammar depth");
  dml_service_code c = add_record(h, NO_INDEX, NULL, h->directories[index].relative,
    &h->directories[index].info, DIRECTORY_RECORD, NULL, e);
  char **list = NULL; size_t count = 0;
  if (!c) c = names(h, index, &list, &count, e);
  for (size_t i = 0; !c && i < count; i++) {
    const char *name = list[i]; dml_fs_metadata info;
    c = dml_fs_stat(&h->directories[index].fs, name, &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, name, e);
    if (!c && !path) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (c) break;
    const char *reason = link_reason(&info);
    context child_ctx = ROOT; record_kind kind; bool dir;
    bool known = grammar(ctx, name, &child_ctx, &kind, &dir);
    if (reason) c = add_issue(h, path, reason, e);
    else if (known && dir && info.type == DML_FS_DIRECTORY) {
      char *full = full_path(h, h->directories[index].fs.path, name, e); size_t child;
      if (!full) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
      else c = open_directory(h, full, index, name, path, &info, &child, e);
      free(full);
      if (!c) {
        if (child_ctx != PIECES && child_ctx != MANIFESTS) {
          h->directories[child].remove = true; h->temporary_directories++;
          if (ctx == ROOT) c = temporary_path(h, path, e);
        } else h->directories[child].staging_keep = true;
        if (!c) c = visit(h, child, child_ctx, depth+1, e);
      }
    } else if (known && !dir && info.type == DML_FS_FILE) {
      c = scan_file(h, index, name, path, &info, kind, NULL, e);
      if (!c && (ctx == PIECES || ctx == MANIFESTS) && kind == TEMP_RECORD) c = temporary_path(h, path, e);
    } else c = add_issue(h, path, known ? "malformed" : "unexpected", e);
    free(path);
  }
  dml_fs_names_free(list, count);
  if (!c) c = directory_unchanged(h, index, e);
  return c;
}
static const char *metadata_names[] = {"identity.json", "intent.json", "seal.json", "binding.json",
  "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"};
static int metadata_index(const char *name) {
  for (int i = 0; i < 8; i++) if (!strcmp(metadata_names[i], name)) return i;
  return -1;
}
static yyjson_doc *parse(dml_bytes input) {
  return yyjson_read((const char *)input.data, input.len, 0);
}
static bool equal(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) && !memcmp(yyjson_get_str(v), s, strlen(s));
}
static dml_service_code validate_state(dml_admin_handle *h, size_t index, dml_buffer docs[8],
    state_entry *entry, dml_service_error *e) {
  dml_buffer canonical = {0};
  dml_service_code c = dml_operation_canonicalize(DML_OPERATION_INTENT,
    (dml_bytes){docs[1].data, docs[1].len}, true, &canonical, e);
  dml_buffer_free(&canonical);
  if (c) return c;
  char digest[65], expected[256]; hash(docs[1].data, docs[1].len, digest);
  snprintf(expected, sizeof(expected), "{\"identity\":\"%s\",\"profile\":\"dml-operation-directory-v1\",\"version\":1}", h->directories[index].fs.identity);
  if (docs[0].len != strlen(expected) || memcmp(docs[0].data, expected, docs[0].len))
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "copied/altered saved directory identity");
  snprintf(expected, sizeof(expected), "{\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-seal-v1\",\"version\":1}", digest);
  if (docs[2].len != strlen(expected) || memcmp(docs[2].data, expected, docs[2].len))
    return fail(e, DML_SERVICE_INTEGRITY_ERROR, "altered saved state seal");
  dml_operation_evidence evidence = {{docs[3].data, docs[3].len}, {docs[4].data, docs[4].len},
    {docs[5].data, docs[5].len}, {docs[6].data, docs[6].len}, {docs[7].data, docs[7].len}};
  dml_operation_info info = {0};
  c = dml_operation_classify((dml_bytes){docs[1].data, docs[1].len}, &evidence, &info, e);
  if (c) return c;
  yyjson_doc *doc = parse((dml_bytes){docs[1].data, docs[1].len});
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "saved intent parse allocation");
  yyjson_val *root = yyjson_doc_get_root(doc), *local = yyjson_obj_get(root, "local");
  /* Preserve saved-operation local attachment semantics without opening an
   * LMDB environment or reading its data file: only native handle identity.
   * Missing local repositories remain inspectable offline, as in M19. */
  if (local && !yyjson_is_null(local)) {
    dml_fs_handle repository; dml_fs_init(&repository);
    c = dml_fs_open(yyjson_get_str(yyjson_obj_get(local, "repository")), true, &repository, e);
    if (c == DML_SERVICE_NOT_FOUND) { c = DML_SERVICE_OK; dml_service_error_clear(e); }
    else if (!c && !equal(yyjson_obj_get(local, "repository_identity"), repository.identity))
      c = fail(e, DML_SERVICE_CONFLICT, "copied/replaced captured local repository");
    dml_service_error close_error = {0}; dml_service_code closed = dml_fs_close_checked(&repository, &close_error);
    c = merge_close(c, e, closed, &close_error);
  }
  yyjson_val *owned = yyjson_obj_get(local, "owned_directory");
  if (!c && owned && !yyjson_is_null(owned) &&
      (!equal(yyjson_obj_get(owned, "path"), h->directories[index].fs.path) ||
       !equal(yyjson_obj_get(owned, "identity"), h->directories[index].fs.identity)))
    c = fail(e, DML_SERVICE_CONFLICT, "copied/altered caller-owned state directory");
  if (!c) {
    entry->action = copy(h, yyjson_get_str(yyjson_obj_get(root, "action")), e);
    entry->profile = copy(h, yyjson_get_str(yyjson_obj_get(root, "profile")), e);
    entry->operation_id = copy(h, yyjson_get_str(yyjson_obj_get(root, "operation_id")), e);
    if (!entry->action || !entry->profile || !entry->operation_id) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    else {
      static const char *classes[] = {"paused", "pre_mutation_failed", "outcome_unknown", "paused", "completed"};
      entry->classification = classes[info.classification];
    }
  }
  yyjson_doc_free(doc); return c;
}
static bool packed_fields(yyjson_val *v, const char *const *keys, size_t count) {
  if (!yyjson_is_obj(v) || yyjson_obj_size(v) != count) return false;
  for (size_t i = 0; i < count; ++i) if (!yyjson_obj_get(v, keys[i])) return false;
  return true;
}
static bool packed_digest(yyjson_val *v) {
  return yyjson_is_str(v) && yyjson_get_len(v) == 64 && hex_name(yyjson_get_str(v));
}
static bool packed_row(yyjson_val *v) {
  static const char *const keys[] = {"sha256", "size", "index_offset", "index_sha256", "records"};
  if (!packed_fields(v, keys, 5) || !packed_digest(yyjson_obj_get(v, "sha256")) ||
      !packed_digest(yyjson_obj_get(v, "index_sha256"))) return false;
  yyjson_val *size = yyjson_obj_get(v, "size"), *offset = yyjson_obj_get(v, "index_offset"), *records = yyjson_obj_get(v, "records");
  if (!yyjson_is_uint(size) || !yyjson_is_uint(offset) || !yyjson_is_uint(records)) return false;
  uint64_t n = yyjson_get_uint(size), start = yyjson_get_uint(offset), count = yyjson_get_uint(records);
  return n > 56 && n <= MANIFEST_MAX && start >= 12 && start <= n-44 && n-start <= (UINT64_C(64)<<20) &&
      count > 0 && count <= (UINT64_C(64)<<20)/36;
}
static bool packed_plan(yyjson_val *root, const char *action, const char *intent_digest) {
  static const char *const keys[] = {"profile", "version", "action", "intent_sha256", "metadata_sha256", "packs"};
  yyjson_val *version = yyjson_obj_get(root, "version"), *packs = yyjson_obj_get(root, "packs");
  if (!packed_fields(root, keys, 6) || !equal(yyjson_obj_get(root, "profile"), "dml-packed-plan-v1") ||
      !yyjson_is_uint(version) || yyjson_get_uint(version) != 1 || !equal(yyjson_obj_get(root, "action"), action) ||
      !equal(yyjson_obj_get(root, "intent_sha256"), intent_digest) ||
      !packed_digest(yyjson_obj_get(root, "metadata_sha256")) || !yyjson_is_arr(packs)) return false;
  const char *previous = NULL; size_t i, n; yyjson_val *row;
  yyjson_arr_foreach(packs, i, n, row) {
    if (!packed_row(row)) return false;
    const char *sha = yyjson_get_str(yyjson_obj_get(row, "sha256"));
    if (previous && strcmp(previous, sha) >= 0) return false;
    previous = sha;
  }
  return true;
}
/* Verify only the offline envelope: whole bytes, descriptor-bound tail, file /
 * index header and footer. Never inflate, open LMDB, or certify a closure. */
static dml_service_code scan_packed_file(dml_admin_handle *h, size_t parent, const char *name,
    const char *path, const dml_fs_metadata *info, yyjson_val *row, dml_service_error *e) {
  if (info->links != 1) return add_issue(h, path, "hardlink", e);
  uint64_t size = yyjson_get_uint(yyjson_obj_get(row, "size"));
  uint64_t start = yyjson_get_uint(yyjson_obj_get(row, "index_offset"));
  uint64_t records = yyjson_get_uint(yyjson_obj_get(row, "records"));
  if (info->size != size) return add_issue(h, path, "malformed", e);
  if (size > ARTIFACT_MAX-h->artifact_bytes) return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration artifact bytes");
  h->artifact_bytes += size;
  dml_fs_file file;
#ifdef _WIN32
  file.native = INVALID_HANDLE_VALUE;
#else
  file.native = -1;
#endif
  dml_service_code c = dml_fs_file_open(&h->directories[parent].fs, name, info, &file, e);
  if (c) {
    if (c == DML_SERVICE_CONFLICT || c == DML_SERVICE_RESOURCE_ERROR || c == DML_SERVICE_INVALID_BOUNDS) return c;
    return add_issue(h, path, "unreadable", e);
  }
  dml_sha256_context whole, tail; dml_sha256_init(&whole); dml_sha256_init(&tail);
  uint8_t block[65536], header[12] = {0}, index[12] = {0}, footer[32] = {0}; uint64_t total = 0;
  while (!c) {
    size_t got = 0; c = dml_fs_file_read(&file, block, sizeof(block), &got, e);
    if (c || !got) break;
    if (got > size-total) { c = fail(e, DML_SERVICE_CONFLICT, "changed packed artifact size"); break; }
    dml_sha256_update(&whole, block, got);
    if (total < 12) { size_t n = (size_t)(12-total); if (n > got) n = got; memcpy(header+(size_t)total, block, n); }
    if (total+got > start) {
      size_t skip = total < start ? (size_t)(start-total) : 0;
      dml_sha256_update(&tail, block+skip, got-skip);
    }
    if (total < start+12 && total+got > start) {
      uint64_t first = total > start ? total : start, last = total+got < start+12 ? total+got : start+12;
      memcpy(index+(size_t)(first-start), block+(size_t)(first-total), (size_t)(last-first));
    }
    if (got >= 32) memcpy(footer, block+got-32, 32);
    else { memmove(footer, footer+got, 32-got); memcpy(footer+32-got, block, got); }
    total += got;
  }
  if (!c && total != size) c = fail(e, DML_SERVICE_CONFLICT, "changed packed artifact size");
  uint8_t sha[32], tail_sha[32]; char digest[65], tail_digest[65];
  dml_sha256_final(&whole, sha); dml_sha256_final(&tail, tail_sha); digest_text(sha, digest); digest_text(tail_sha, tail_digest);
  uint32_t codec = dml_read_u32_le(index), stored = dml_read_u32_le(index+4), chunks = dml_read_u32_le(footer+28);
  bool malformed = strcmp(digest, name) || strcmp(tail_digest, yyjson_get_str(yyjson_obj_get(row, "index_sha256"))) ||
      memcmp(header, "DMLK", 4) || dml_read_u32_le(header+4) != 1 || dml_read_u32_le(header+8) ||
      memcmp(footer, "DMLK", 4) || dml_read_u32_le(footer+4) != 1 || dml_read_u64_le(footer+8) != start ||
      dml_read_u64_le(footer+16) != size-start || dml_read_u32_le(footer+24) != records || !chunks || chunks > records ||
      codec > 1 || !stored || (uint64_t)stored != size-start-44 || dml_read_u32_le(index+8) != records ||
      (codec == 0 ? stored != records*36 : stored >= records*36);
  dml_fs_metadata after;
  if (!c) c = dml_fs_file_info(&file, &after, e);
  if (!c && !dml_fs_same(&after, info)) c = fail(e, DML_SERVICE_CONFLICT, "changed open packed artifact");
  dml_service_error close_error = {0}; dml_service_code closed = dml_fs_file_close_checked(&file, &close_error);
  c = merge_close(c, e, closed, &close_error);
  if (!c) c = dml_fs_stat(&h->directories[parent].fs, name, &after, e);
  if (!c && !dml_fs_same(&after, info)) c = fail(e, DML_SERVICE_CONFLICT, "changed packed artifact entry");
  if (c) return c;
  return malformed ? add_issue(h, path, "malformed", e) : add_record(h, parent, name, path, info, PACK_RECORD, digest, e);
}
static dml_service_code visit_packed_payloads(dml_admin_handle *h, size_t index, yyjson_val *plan,
    bool correct_family, dml_service_error *e) {
  dml_service_code c = add_record(h, NO_INDEX, NULL, h->directories[index].relative,
      &h->directories[index].info, DIRECTORY_RECORD, NULL, e);
  char **list = NULL; size_t count = 0;
  if (!c) c = names(h, index, &list, &count, e);
  for (size_t i = 0; !c && i < count; ++i) {
    dml_fs_metadata info; c = dml_fs_stat(&h->directories[index].fs, list[i], &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, list[i], e);
    if (!c && !path) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (c) break;
    yyjson_val *selected = NULL, *rows = yyjson_obj_get(plan, "packs"), *row; size_t j, n;
    if (correct_family && hex_name(list[i])) yyjson_arr_foreach(rows, j, n, row) {
      if (equal(yyjson_obj_get(row, "sha256"), list[i])) { selected = row; break; }
    }
    const char *reason = link_reason(&info);
    if (reason) c = add_issue(h, path, reason, e);
    else if (!selected) c = add_issue(h, path, "unexpected", e); /* never read out-of-plan bytes */
    else if (info.type != DML_FS_FILE) c = add_issue(h, path, "malformed", e);
    else c = scan_packed_file(h, index, list[i], path, &info, selected, e);
    free(path);
  }
  dml_fs_names_free(list, count);
  if (!c) c = directory_unchanged(h, index, e);
  return c;
}
static dml_service_code visit_packed_data(dml_admin_handle *h, size_t index,
    dml_bytes intent, const char *action, dml_service_error *e) {
  dml_service_code c = add_record(h, NO_INDEX, NULL, h->directories[index].relative,
      &h->directories[index].info, DIRECTORY_RECORD, NULL, e);
  char **list = NULL; size_t count = 0; dml_buffer raw = {0}; size_t issue_start = h->issue_count;
  if (!c) c = names(h, index, &list, &count, e);
  for (size_t i = 0; !c && i < count; ++i) {
    dml_fs_metadata info; c = dml_fs_stat(&h->directories[index].fs, list[i], &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, list[i], e);
    if (!c && !path) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (c) break;
    const char *reason = link_reason(&info); bool plan = !strcmp(list[i], "plan.json");
    bool payloads = !strcmp(list[i], "packs") || !strcmp(list[i], "downloads");
    if (reason) c = add_issue(h, path, reason, e);
    else if (plan && info.type == DML_FS_FILE) c = scan_file(h, index, list[i], path, &info, PLAN_RECORD, &raw, e);
    else if (plan || (payloads && info.type != DML_FS_DIRECTORY)) c = add_issue(h, path, "malformed", e);
    else if (!payloads) c = add_issue(h, path, "unexpected", e);
    free(path);
  }
  yyjson_doc *doc = !c && raw.data ? parse((dml_bytes){raw.data, raw.len}) : NULL;
  if (!c && raw.data && !doc) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "packed plan parse allocation");
  char digest[65]; hash(intent.data, intent.len, digest);
  if (!c && doc && !packed_plan(yyjson_doc_get_root(doc), action, digest)) c = add_issue(h, h->directories[index].relative, "malformed_packed_plan", e);
  for (size_t i = 0; !c && h->issue_count == issue_start && i < count; ++i) {
    if (strcmp(list[i], "packs") && strcmp(list[i], "downloads")) continue;
    dml_fs_metadata info; c = dml_fs_stat(&h->directories[index].fs, list[i], &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, list[i], e);
    char *full = c ? NULL : full_path(h, h->directories[index].fs.path, list[i], e); size_t child;
    if (!c && (!path || !full)) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (!c) c = open_directory(h, full, index, list[i], path, &info, &child, e);
    if (!c) {
      h->directories[child].remove = true;
      bool correct = !strcmp(list[i], !strcmp(action, "push") ? "packs" : "downloads");
      c = visit_packed_payloads(h, child, doc ? yyjson_doc_get_root(doc) : NULL, correct && doc, e);
    }
    free(path); free(full);
  }
  yyjson_doc_free(doc); dml_buffer_free(&raw); dml_fs_names_free(list, count);
  if (!c) c = directory_unchanged(h, index, e);
  return c;
}
static dml_service_code visit_state(dml_admin_handle *h, size_t index, dml_service_error *e) {
  state_entry entry = {0}; entry.classification = "corrupt_or_foreign";
  entry.path = copy(h, h->directories[index].relative, e);
  if (!entry.path) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  entry.issue_start = h->issue_count;
  char **list = NULL; size_t count = 0; dml_buffer docs[8] = {{0}};
  dml_service_code c = names(h, index, &list, &count, e);
  for (size_t i = 0; !c && i < count; i++) {
    char *name = list[i]; dml_fs_metadata info;
    c = dml_fs_stat(&h->directories[index].fs, name, &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, name, e);
    if (!c && !path) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (c) break;
    const char *reason = link_reason(&info); int meta = metadata_index(name);
    if (reason) c = add_issue(h, path, reason, e);
    else if (meta >= 0 && info.type == DML_FS_FILE) c = scan_file(h, index, name, path, &info, METADATA_RECORD, &docs[meta], e);
    else if (!strcmp(name, "data") && info.type == DML_FS_DIRECTORY) {
      /* Defer data until the complete canonical intent selects its grammar. */
    } else c = add_issue(h, path, "unexpected", e);
    free(path);
  }
  if (!c && h->issue_count == entry.issue_start) {
    c = validate_state(h, index, docs, &entry, e);
    if (c && c != DML_SERVICE_RESOURCE_ERROR && c != DML_SERVICE_INVALID_BOUNDS) {
      c = add_issue(h, entry.path, "invalid_state_envelope", e);
    }
  }
  for (size_t i = 0; !c && h->issue_count == entry.issue_start && i < count; ++i) if (!strcmp(list[i], "data")) {
    dml_fs_metadata info; c = dml_fs_stat(&h->directories[index].fs, "data", &info, e);
    char *path = c ? NULL : joined(h, h->directories[index].relative, "data", e);
    char *full = c ? NULL : full_path(h, h->directories[index].fs.path, "data", e); size_t child;
    if (!c && (!path || !full)) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    if (!c) c = open_directory(h, full, index, "data", path, &info, &child, e);
    if (!c) {
      yyjson_doc *intent = parse((dml_bytes){docs[1].data, docs[1].len});
      if (!intent) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "saved intent parse allocation");
      else {
        bool packed = yyjson_is_null(yyjson_obj_get(yyjson_doc_get_root(intent), "stream_sha256"));
        c = packed ? visit_packed_data(h, child, (dml_bytes){docs[1].data, docs[1].len}, entry.action, e) : visit(h, child, ROOT, 0, e);
      }
      yyjson_doc_free(intent);
      for (size_t j = child; j < h->directory_count; ++j) h->directories[j].remove = true;
    }
    free(path); free(full);
  }
  dml_fs_names_free(list, count);
  for (size_t i = 0; i < 8; i++) dml_buffer_free(&docs[i]);
  if (!c) c = directory_unchanged(h, index, e);
  entry.issue_count = h->issue_count - entry.issue_start;
  if (entry.issue_count) entry.classification = "corrupt_or_foreign";
  if (!c) c = grow(h, (void **)&h->states, h->state_count, &h->state_capacity, sizeof(*h->states), e);
  if (!c) h->states[h->state_count++] = entry;
  else { free(entry.path); free(entry.action); free(entry.profile); free(entry.operation_id); }
  return c;
}
static dml_service_code scan_staging(dml_admin_handle *h, dml_service_error *e) {
  dml_fs_metadata marker;
  dml_service_code c = dml_fs_stat(&h->directories[h->repository].fs, "data.mdb", &marker, e);
  if (!c && marker.type != DML_FS_FILE) c = fail(e, DML_SERVICE_INTEGRITY_ERROR, "repository marker");
  if (c) return c;
  h->path = full_path(h, h->selection_path, SIDECAR, e);
  if (!h->path) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  dml_fs_metadata info; c = dml_fs_stat(&h->directories[h->repository].fs, SIDECAR, &info, e);
  if (c == DML_SERVICE_NOT_FOUND) { dml_service_error_clear(e); return DML_SERVICE_OK; }
  if (c) return c;
  h->present = true;
  const char *reason = link_reason(&info);
  if (reason) return add_issue(h, ".", reason, e);
  if (info.type != DML_FS_DIRECTORY) return add_issue(h, ".", "malformed", e);
  c = open_directory(h, h->path, h->repository, SIDECAR, ".", &info, &h->root, e);
  if (!c) { h->directories[h->root].staging_keep = true; c = visit(h, h->root, ROOT, 0, e); }
  return c;
}
static dml_service_code scan_states(dml_admin_handle *h, dml_service_error *e) {
  size_t root = h->root; h->present = true;
  h->path = copy(h, h->selection_path, e);
  if (!h->path) return e ? e->code : DML_SERVICE_RESOURCE_ERROR;
  dml_service_code c = add_record(h, NO_INDEX, NULL, ".", &h->directories[root].info, DIRECTORY_RECORD, NULL, e);
  char **list = NULL; size_t count = 0;
  if (!c) c = names(h, root, &list, &count, e);
  if (c) return c;
  for (size_t i = 0; i < count; i++) if (metadata_index(list[i]) >= 0) h->single = true;
  if (h->single) {
    /* Single-state deletion needs its actual parent, not an unverified string. */
    char *parent = copy(h, h->path, e);
    if (!parent) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
    else {
      char *slash = strrchr(parent, '/');
#ifdef _WIN32
      char *back = strrchr(parent, '\\'); if (!slash || (back && back > slash)) slash = back;
#endif
      if (!slash || !slash[1]) c = fail(e, DML_SERVICE_INVALID_ARGUMENT, "state root cannot be removed");
      else {
        char *base = copy(h, slash+1, e); size_t parent_index;
        if (slash == parent) slash[1] = 0;
#ifdef _WIN32
        else if (slash == parent+2 && parent[1] == ':') slash[1] = 0;
#endif
        else *slash = 0;
        if (!base) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
        else c = open_directory(h, parent, NO_INDEX, NULL, "..", NULL, &parent_index, e);
        if (!c) { h->directories[root].parent = parent_index; h->directories[root].name = base;
          h->directories[root].remove = true; c = visit_state(h, root, e); }
        else free(base);
      }
      free(parent);
    }
  } else for (size_t i = 0; !c && i < count; i++) {
    dml_fs_metadata info; c = dml_fs_stat(&h->directories[root].fs, list[i], &info, e);
    if (c) break;
    const char *reason = link_reason(&info);
    if (reason || info.type != DML_FS_DIRECTORY) {
      state_entry entry = {0}; entry.path = copy(h, list[i], e); entry.classification = "corrupt_or_foreign";
      entry.issue_start = h->issue_count; entry.issue_count = 1;
      if (!entry.path) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
      if (!c) c = add_issue(h, list[i], reason ? reason : "unexpected", e);
      if (!c) c = grow(h, (void **)&h->states, h->state_count, &h->state_capacity, sizeof(*h->states), e);
      if (!c) h->states[h->state_count++] = entry; else free(entry.path);
    } else {
      char *full = full_path(h, h->path, list[i], e); size_t child;
      if (!full) c = e ? e->code : DML_SERVICE_RESOURCE_ERROR;
      else c = open_directory(h, full, root, list[i], list[i], &info, &child, e);
      free(full);
      if (!c) c = add_record(h, NO_INDEX, NULL, list[i], &info, DIRECTORY_RECORD, NULL, e);
      if (!c) { h->directories[child].remove = true; c = visit_state(h, child, e); }
    }
  }
  dml_fs_names_free(list, count);
  if (!c) c = directory_unchanged(h, root, e);
  return c;
}
/* Bounded native JSON construction. The structured service owns canonical
 * escaping/order, including non-ASCII paths and platform-sized integer values. */
typedef struct { size_t used; bool bounds; } json_budget;
static void *json_allocate(void *ctx, size_t n) {
  json_budget *b = ctx;
  if (n > DML_ADMIN_MAX_METADATA_BYTES - b->used) { b->bounds = true; return NULL; }
  void *p = admin_malloc(n); if (p) b->used += n; return p;
}
static void *json_resize(void *ctx, void *p, size_t old, size_t n) {
  void *q = json_allocate(ctx, n);
  if (q) { if (p) memcpy(q, p, old < n ? old : n); free(p); }
  return q;
}
static void json_free(void *ctx, void *p) { (void)ctx; free(p); }
static bool str(yyjson_mut_doc *d, yyjson_mut_val *o, const char *k, const char *v) {
  return v ? yyjson_mut_obj_add_strcpy(d, o, k, v) : yyjson_mut_obj_add_null(d, o, k);
}
static yyjson_mut_val *identity_json(yyjson_mut_doc *d, const dml_fs_metadata *i, bool node) {
  yyjson_mut_val *a = yyjson_mut_arr(d);
  if (!a || !yyjson_mut_arr_add_uint(d, a, i->device) || !yyjson_mut_arr_add_uint(d, a, i->inode) ||
      !yyjson_mut_arr_add_uint(d, a, i->mode)) return NULL;
  if (node) return a;
  if (!yyjson_mut_arr_add_uint(d, a, i->links) || !yyjson_mut_arr_add_uint(d, a, i->size)) return NULL;
#ifdef _WIN32
  if (!yyjson_mut_arr_add_uint(d, a, i->mtime_ns) || !yyjson_mut_arr_add_uint(d, a, i->ctime_ns)) return NULL;
#else
  if (!yyjson_mut_arr_add_sint(d, a, (int64_t)i->mtime_ns) || !yyjson_mut_arr_add_sint(d, a, (int64_t)i->ctime_ns)) return NULL;
#endif
  return a;
}
static int record_order(const void *a, const void *b) { return strcmp(((const record *)a)->path, ((const record *)b)->path); }
static int string_order(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static int issue_order(const void *a, const void *b) {
  const issue *x = a, *y = b; int c = strcmp(x->path, y->path); return c ? c : strcmp(x->reason, y->reason);
}
static dml_service_code serialize(yyjson_mut_doc *doc, json_budget *budget, dml_buffer *out, dml_service_error *e) {
  size_t n = 0; yyjson_alc allocator = {json_allocate, json_resize, json_free, budget};
  char *raw = yyjson_mut_write_opts(doc, 0, &allocator, &n, NULL);
  if (!raw) return fail(e, budget->bounds ? DML_SERVICE_INVALID_BOUNDS : DML_SERVICE_RESOURCE_ERROR, "administration JSON allocation");
  dml_structured_options options = {DML_STRUCTURED_MAX_SIZE, DML_STRUCTURED_MAX_SIZE, false};
  dml_service_code c = dml_structured_canonicalize((dml_bytes){(uint8_t *)raw, n}, &options, out, e);
  free(raw); return c;
}
static dml_service_code token(dml_admin_handle *h, dml_service_error *e) {
  if (h->issue_count) return DML_SERVICE_OK;
  if (h->record_count > 1) qsort(h->records, h->record_count, sizeof(*h->records), record_order);
  json_budget budget = {0}; yyjson_alc allocator = {json_allocate, json_resize, json_free, &budget};
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "administration token allocation");
  yyjson_mut_val *root = yyjson_mut_obj(doc), *entries = yyjson_mut_arr(doc); bool ok = root && entries;
  yyjson_mut_doc_set_root(doc, root);
  ok = ok && str(doc, root, "profile", h->kind == DML_ADMIN_STAGING ? STAGING_PROFILE : STATE_PROFILE) &&
    str(doc, root, "path", h->path) && yyjson_mut_obj_add_val(doc, root, "entries", entries);
  if (h->kind == DML_ADMIN_STAGING) {
    yyjson_mut_val *node = identity_json(doc, &h->directories[h->repository].info, true);
    ok = ok && node && yyjson_mut_obj_add_val(doc, root, "repository", node) &&
      yyjson_mut_obj_add_bool(doc, root, "present", h->present);
  }
  static const char *kinds[] = {"directory", "pieces", "manifests", "temporary", "metadata", "packed_plan", "packs"};
  for (size_t i = 0; ok && i < h->record_count; i++) {
    record *r = &h->records[i]; yyjson_mut_val *row = yyjson_mut_obj(doc), *id = identity_json(doc, &r->info, false);
    ok = row && id && str(doc, row, "path", r->path) && str(doc, row, "kind", kinds[r->kind]) &&
      str(doc, row, "sha256", r->digest[0] ? r->digest : NULL) && yyjson_mut_obj_add_val(doc, row, "identity", id) &&
      yyjson_mut_arr_append(entries, row);
  }
  dml_buffer canonical = {0}; dml_service_code c = ok ? serialize(doc, &budget, &canonical, e) :
    fail(e, budget.bounds ? DML_SERVICE_INVALID_BOUNDS : DML_SERVICE_RESOURCE_ERROR, "administration token allocation");
  if (!c) hash(canonical.data, canonical.len, h->token);
  dml_buffer_free(&canonical); yyjson_mut_doc_free(doc); return c;
}
static yyjson_mut_val *issues_json(yyjson_mut_doc *doc, const issue *issues, size_t count) {
  yyjson_mut_val *rows = yyjson_mut_arr(doc);
  if (!rows) return NULL;
  for (size_t i = 0; i < count; i++) {
    yyjson_mut_val *row = yyjson_mut_obj(doc);
    if (!row || !str(doc, row, "path", issues[i].path) || !str(doc, row, "reason", issues[i].reason) ||
        !yyjson_mut_arr_append(rows, row)) return NULL;
  }
  return rows;
}
static bool counts_json(yyjson_mut_doc *doc, yyjson_mut_val *root, const char *key, uint64_t count, uint64_t bytes) {
  yyjson_mut_val *row = yyjson_mut_obj(doc);
  return row && yyjson_mut_obj_add_uint(doc, row, "count", count) && yyjson_mut_obj_add_uint(doc, row, "bytes", bytes) &&
    yyjson_mut_obj_add_val(doc, root, key, row);
}
static dml_service_code make_report(dml_admin_handle *h, dml_service_error *e) {
  h->allowed = !h->issue_count;
  for (size_t i = 0; i < h->state_count; i++) if (strcmp(h->states[i].classification, "completed") &&
      strcmp(h->states[i].classification, "pre_mutation_failed")) h->allowed = false;
  dml_service_code c = token(h, e); if (c) return c;
  json_budget budget = {0}; yyjson_alc allocator = {json_allocate, json_resize, json_free, &budget};
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "administration report allocation");
  yyjson_mut_val *root = yyjson_mut_obj(doc); yyjson_mut_doc_set_root(doc, root);
  bool ok = root && str(doc, root, "profile", h->kind == DML_ADMIN_STAGING ? STAGING_PROFILE : STATE_PROFILE) &&
    str(doc, root, "path", h->path) && str(doc, root, "token", h->token[0] ? h->token : NULL) &&
    yyjson_mut_obj_add_bool(doc, root, "cleanup_allowed", h->allowed);
  if (h->kind == DML_ADMIN_STAGING) {
    if (h->issue_count > 1) qsort(h->issues, h->issue_count, sizeof(*h->issues), issue_order);
    if (h->temporary_count > 1) qsort(h->temporary_paths, h->temporary_count, sizeof(char *), string_order);
    yyjson_mut_val *temporary = yyjson_mut_obj(doc), *paths = yyjson_mut_arr(doc), *issues = issues_json(doc, h->issues, h->issue_count);
    ok = ok && temporary && paths && issues && yyjson_mut_obj_add_bool(doc, root, "present", h->present) &&
      counts_json(doc, root, "pieces", h->piece_count, h->piece_bytes) && counts_json(doc, root, "manifests", h->manifest_count, h->manifest_bytes) &&
      yyjson_mut_obj_add_uint(doc, temporary, "files", h->temporary_files) && yyjson_mut_obj_add_uint(doc, temporary, "directories", h->temporary_directories) &&
      yyjson_mut_obj_add_uint(doc, temporary, "bytes", h->temporary_bytes) && yyjson_mut_obj_add_val(doc, temporary, "paths", paths) &&
      yyjson_mut_obj_add_val(doc, root, "temporary", temporary) && yyjson_mut_obj_add_val(doc, root, "issues", issues);
    for (size_t i = 0; ok && i < h->temporary_count; i++) ok = yyjson_mut_arr_add_strcpy(doc, paths, h->temporary_paths[i]);
  } else {
    yyjson_mut_val *entries = yyjson_mut_arr(doc);
    ok = ok && entries && yyjson_mut_obj_add_val(doc, root, "entries", entries) &&
      yyjson_mut_obj_add_uint(doc, root, "removed_states", 0) && yyjson_mut_obj_add_uint(doc, root, "removed_files", 0) && yyjson_mut_obj_add_uint(doc, root, "removed_bytes", 0);
    for (size_t i = 0; ok && i < h->state_count; i++) {
      state_entry *s = &h->states[i]; yyjson_mut_val *row = yyjson_mut_obj(doc);
      yyjson_mut_val *issues = issues_json(doc, h->issues ? h->issues+s->issue_start : NULL, s->issue_count);
      ok = row && issues && str(doc, row, "path", s->path) && str(doc, row, "classification", s->classification) &&
        str(doc, row, "action", s->action) && str(doc, row, "profile", s->profile) && str(doc, row, "operation_id", s->operation_id) &&
        yyjson_mut_obj_add_val(doc, row, "issues", issues) && yyjson_mut_arr_append(entries, row);
    }
  }
  c = ok ? serialize(doc, &budget, &h->report, e) : fail(e,
    budget.bounds ? DML_SERVICE_INVALID_BOUNDS : DML_SERVICE_RESOURCE_ERROR, "administration report allocation");
  yyjson_mut_doc_free(doc); return c;
}
static dml_service_code destroy(dml_admin_handle *h, dml_service_code c, dml_service_error *e) {
  if (!h) return c;
  for (size_t i = h->directory_count; i; i--) {
    directory *d = &h->directories[i-1]; dml_service_error close_error = {0};
    dml_service_code closed = dml_fs_close_checked(&d->fs, &close_error);
    c = merge_close(c, e, closed, &close_error); free(d->name); free(d->relative);
  }
  for (size_t i = 0; i < h->record_count; i++) { free(h->records[i].path); free(h->records[i].name); }
  for (size_t i = 0; i < h->issue_count; i++) free(h->issues[i].path);
  for (size_t i = 0; i < h->state_count; i++) { free(h->states[i].path); free(h->states[i].action); free(h->states[i].profile); free(h->states[i].operation_id); }
  for (size_t i = 0; i < h->temporary_count; i++) free(h->temporary_paths[i]);
  free(h->directories); free(h->records); free(h->issues); free(h->states); free(h->temporary_paths);
  free(h->path); free(h->selection_path); dml_buffer_free(&h->report); free(h); return c;
}
void dml_admin_destroy(dml_admin_handle *h) { (void)destroy(h, DML_SERVICE_OK, NULL); }
dml_service_code dml_admin_inspect(const char *path, dml_admin_kind kind,
    dml_admin_handle **out, dml_service_error *e) {
  if (overlap(out, sizeof(*out), e, sizeof(*e)) || (path &&
      (overlap(path, strlen(path)+1, out, sizeof(*out)) || overlap(path, strlen(path)+1, e, sizeof(*e))))) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_error local_error = {0}; if (!e) e = &local_error;
  if (!path || !*path || !out || *out || (kind != DML_ADMIN_STAGING && kind != DML_ADMIN_CALLER_STATE))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "administration input/output");
  size_t depth = 0; bool component = false;
  for (const char *p = path; ; p++) {
    if (!*p || *p == '/'
#ifdef _WIN32
        || *p == '\\'
#endif
        ) {
      if (component && ++depth > DML_ADMIN_MAX_DEPTH) return fail(e, DML_SERVICE_INVALID_BOUNDS, "administration path depth");
      component = false; if (!*p) break;
    } else component = true;
  }
  dml_admin_handle *h = admin_malloc(sizeof(*h));
  if (!h) return fail(e, DML_SERVICE_RESOURCE_ERROR, "administration handle allocation");
  memset(h, 0, sizeof(*h)); h->kind = kind; h->root = NO_INDEX; h->repository = NO_INDEX;
  size_t initial;
  dml_service_code c = open_directory(h, path, NO_INDEX, NULL, ".", NULL, &initial, e);
  if (!c) {
#ifdef _WIN32
    dml_buffer spelling = {0}; c = dml_fs_lexical_absolute(path, &spelling, e);
    if (!c) {
      if (spelling.len + 1 > DML_ADMIN_MAX_METADATA_BYTES - h->memory) {
        dml_buffer_free(&spelling); c = fail(e, DML_SERVICE_INVALID_BOUNDS, "administration selection path bytes");
      } else { h->selection_path = (char *)spelling.data; h->memory += spelling.len + 1; }
    }
#else
    h->selection_path = copy(h, h->directories[initial].fs.path, e);
    if (!h->selection_path) c = e->code;
#endif
  }
  if (!c) {
    if (kind == DML_ADMIN_STAGING) { h->repository = initial; c = scan_staging(h, e); }
    else { h->root = initial; c = scan_states(h, e); }
  }
  if (!c) c = make_report(h, e);
  if (c) return destroy(h, c, e);
  *out = h; dml_service_error_clear(e); return DML_SERVICE_OK;
}
dml_service_code dml_admin_packed_data_validate(const char *path, dml_bytes intent,
    dml_service_error *e) {
  if ((path && overlap(path, strlen(path)+1, e, sizeof(*e))) || overlap(intent.data, intent.len, e, sizeof(*e)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "packed data directory required");
  dml_buffer canonical = {0};
  dml_service_code c = dml_operation_canonicalize(DML_OPERATION_INTENT, intent, true, &canonical, e);
  yyjson_doc *doc = !c ? parse((dml_bytes){canonical.data, canonical.len}) : NULL;
  if (!c && !doc) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "packed intent parse allocation");
  yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
  if (!c && !yyjson_is_null(yyjson_obj_get(root, "stream_sha256")))
    c = fail(e, DML_SERVICE_UNSUPPORTED_PROFILE, "packed saved-data payload mode required");
  dml_admin_handle *h = !c ? admin_malloc(sizeof(*h)) : NULL;
  if (!c && !h) c = fail(e, DML_SERVICE_RESOURCE_ERROR, "packed data validation allocation");
  if (h) {
    memset(h, 0, sizeof(*h)); h->kind = DML_ADMIN_CALLER_STATE; h->root = h->repository = NO_INDEX;
    c = open_directory(h, path, NO_INDEX, NULL, ".", NULL, &h->root, e);
    if (!c) c = visit_packed_data(h, h->root, (dml_bytes){canonical.data, canonical.len},
        yyjson_get_str(yyjson_obj_get(root, "action")), e);
    if (!c && h->issue_count) c = dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR,
        0, "administration.packed_data", "unknown or damaged packed saved artifacts");
    c = destroy(h, c, e);
  }
  yyjson_doc_free(doc); dml_buffer_free(&canonical);
  if (!c) dml_service_error_clear(e);
  return c;
}
static bool alias(const dml_admin_handle *h, const void *p, size_t n) {
  return h && (overlap(h, sizeof(*h), p, n) || overlap(h->report.data, h->report.len, p, n) || overlap(h->path, strlen(h->path)+1, p, n));
}
dml_service_code dml_admin_report_copy(const dml_admin_handle *h, dml_buffer *out, dml_service_error *e) {
  if (alias(h, out, sizeof(*out)) || alias(h, e, sizeof(*e)) || overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !out || out->data || out->len) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "administration report output");
  uint8_t *data = admin_malloc(h->report.len);
  if (!data) return fail(e, DML_SERVICE_RESOURCE_ERROR, "administration report copy allocation");
  memcpy(data, h->report.data, h->report.len); *out = (dml_buffer){data, h->report.len}; dml_service_error_clear(e); return DML_SERVICE_OK;
}
dml_service_code dml_admin_plan_copy(const dml_admin_handle *h, dml_buffer *out, dml_service_error *e) {
  if (alias(h, out, sizeof(*out)) || alias(h, e, sizeof(*e)) || overlap(out, sizeof(*out), e, sizeof(*e))) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !out || out->data || out->len) return fail(e, DML_SERVICE_INVALID_ARGUMENT, "administration plan output");
  json_budget budget = {0}; yyjson_alc allocator = {json_allocate, json_resize, json_free, &budget};
  yyjson_mut_doc *doc = yyjson_mut_doc_new(&allocator);
  if (!doc) return fail(e, DML_SERVICE_RESOURCE_ERROR, "administration plan allocation");
  yyjson_mut_val *root = yyjson_mut_obj(doc), *files = yyjson_mut_arr(doc), *directories = yyjson_mut_arr(doc);
  yyjson_mut_doc_set_root(doc, root);
  bool ok = root && files && directories && yyjson_mut_obj_add_val(doc, root, "files", files) &&
    yyjson_mut_obj_add_val(doc, root, "directories", directories);
  for (size_t i = 0; ok && i < h->record_count; i++) if (h->records[i].kind != DIRECTORY_RECORD)
    ok = yyjson_mut_arr_add_strcpy(doc, files, h->records[i].path);
  for (size_t i = h->directory_count; ok && i; i--) if (h->directories[i-1].remove)
    ok = yyjson_mut_arr_add_strcpy(doc, directories, h->directories[i-1].relative);
  dml_service_code c = ok ? serialize(doc, &budget, out, e) : fail(e,
    budget.bounds ? DML_SERVICE_INVALID_BOUNDS : DML_SERVICE_RESOURCE_ERROR, "administration plan allocation");
  yyjson_mut_doc_free(doc); if (!c) dml_service_error_clear(e); return c;
}
static dml_service_code empty_directory(const dml_fs_handle *dir, bool root, dml_service_error *e) {
  char **list = NULL; size_t count = 0;
  dml_service_code c = dml_fs_attached(dir, e);
  if (!c) c = dml_fs_names(dir, DML_ADMIN_MAX_ENTRIES, &list, &count, e);
  for (size_t i = 0; !c && i < count; i++) if (!root || (strcmp(list[i], "pieces") && strcmp(list[i], "manifests")))
    c = fail(e, DML_SERVICE_CONFLICT, "new entry during cleanup");
  dml_fs_names_free(list, count); return c;
}
dml_service_code dml_admin_cleanup(dml_admin_handle *h, const char *expected,
    bool quiescent, bool include_unresolved, dml_admin_cleanup_result *result, dml_service_error *e) {
  if (alias(h, result, sizeof(*result)) || alias(h, e, sizeof(*e)) || overlap(result, sizeof(*result), e, sizeof(*e)) ||
      (expected && (overlap(expected, strlen(expected)+1, result, sizeof(*result)) || overlap(expected, strlen(expected)+1, e, sizeof(*e))))) return DML_SERVICE_INVALID_ARGUMENT;
  dml_service_error local_error = {0}; if (!e) e = &local_error;
  if (!h || !result || result->removed_states || result->removed_files || result->removed_directories || result->removed_bytes || result->reinspection_required ||
      !hex_name(expected) || (h->kind == DML_ADMIN_STAGING && !quiescent))
    return fail(e, DML_SERVICE_INVALID_ARGUMENT, "administration cleanup operands/quiescence");
  if (h->consumed || !h->token[0] || strcmp(h->token, expected) || (!h->allowed && (h->kind == DML_ADMIN_STAGING || !include_unresolved)))
    return fail(e, DML_SERVICE_CONFLICT, "administration token/classification guard");
  dml_admin_handle *fresh = NULL;
  const char *path = h->selection_path;
  dml_service_code c = dml_admin_inspect(path, h->kind, &fresh, e);
  if (!c && (!fresh->token[0] || strcmp(fresh->token, expected))) c = fail(e, DML_SERVICE_CONFLICT, "stale administration token");
  if (c) return destroy(fresh, c, e);
  /* The fresh plan owns exact current handles. Original retained handles must
   * close before Win32 directory deletion can become physically complete. */
  h->consumed = true; result->reinspection_required = true;
  for (size_t i = 0; i < h->directory_count; i++) {
    dml_service_error close_error = {0};
    dml_service_code closed = dml_fs_close_checked(&h->directories[i].fs, &close_error);
    c = merge_close(c, e, closed, &close_error);
  }
  for (size_t i = 0; !c && i < fresh->record_count; i++) {
    record *r = &fresh->records[i]; if (r->kind == DIRECTORY_RECORD) continue;
    c = dml_fs_remove(&fresh->directories[r->parent].fs, r->name, &r->info, false, e);
    if (!c) { result->removed_files++; result->removed_bytes += r->info.size; }
  }
  for (size_t i = fresh->directory_count; !c && i; i--) {
    directory *d = &fresh->directories[i-1];
    if (!d->remove) continue;
    c = empty_directory(&d->fs, false, e);
    if (!c) {
      dml_service_error close_error = {0};
      c = dml_fs_close_checked(&d->fs, &close_error);
      if (c && e) *e = close_error;
      if (!c) c = dml_fs_remove(&fresh->directories[d->parent].fs, d->name, &d->info, true, e);
      if (!c) {
        result->removed_directories++;
        if (fresh->kind == DML_ADMIN_CALLER_STATE && (fresh->single ? i-1 == fresh->root : d->parent == fresh->root)) result->removed_states++;
      }
    }
  }
  if (!c && fresh->kind == DML_ADMIN_STAGING) {
    if (fresh->root == NO_INDEX) {
      dml_fs_metadata info; c = dml_fs_stat(&fresh->directories[fresh->repository].fs, SIDECAR, &info, e);
      if (c == DML_SERVICE_NOT_FOUND) { c = DML_SERVICE_OK; dml_service_error_clear(e); }
      else if (!c) c = fail(e, DML_SERVICE_CONFLICT, "new staging root during cleanup");
    } else for (size_t i = 0; !c && i < fresh->directory_count; i++) if (fresh->directories[i].staging_keep) {
      c = empty_directory(&fresh->directories[i].fs, i == fresh->root, e);
      if (!c) c = dml_fs_sync(&fresh->directories[i].fs, e);
    }
  } else if (!c && !fresh->single) {
    c = empty_directory(&fresh->directories[fresh->root].fs, false, e);
    if (!c) c = dml_fs_sync(&fresh->directories[fresh->root].fs, e);
  }
  c = destroy(fresh, c, e);
  if (!c) { result->reinspection_required = false; dml_service_error_clear(e); }
  return c;
}

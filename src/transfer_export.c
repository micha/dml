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
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "dml/transfer.h"
#include "commit_graph.h"
#include "encoding.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"
#include "sha256.h"

/* Compile-time replacements belong only to separate test subject objects. */
#ifndef DML_EXPORT_COUNT_LIMIT
#define DML_EXPORT_COUNT_LIMIT UINT64_C(16777216)
#endif
#ifndef DML_EXPORT_TOTAL_LIMIT
#define DML_EXPORT_TOTAL_LIMIT (UINT64_C(1) << 40)
#endif
#define RECORD_LIMIT (16u * 1024u * 1024u)
#define COPY_BLOCK 65536u

typedef struct { dml_record_type kind; dml_object_id id; } typed_id;
typedef struct { typed_id object; uint64_t first, count, next; } dfs_frame;
typedef struct {
  dml_txn *txn;
  dml_commit_graph index;
  dml_export_result result;
  bool wanted[DML_REF_BATCH_MAX];
  size_t remaining;
  uint64_t visits, edges;
  bool authorization, selected;
} exporter;
typedef struct { exporter *x; dml_service_error *error; } authorization_context;

static bool overlaps(const void *a, size_t an, const void *b, size_t bn) {
  if (a == NULL || b == NULL || an == 0 || bn == 0) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static dml_service_code invalid(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, 0,
      "export.arguments", detail);
}
static dml_service_code bounds(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
      "export.bounds", detail);
}
static dml_service_code integrity(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0,
      "export.closure", detail);
}
static dml_service_code io_error(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR,
      errno == ENOMEM ? DML_OUT_OF_MEMORY : DML_STORAGE_ERROR, errno, "export.file", detail);
}
static dml_service_code cleanup_failure(dml_service_error *e, int code, const char *detail) {
  /* Keep dml_graph_close's secondary diagnostics, unlike initializing a fresh
   * operation error after cleanup has already failed. */
  e->code = DML_SERVICE_RESOURCE_ERROR; e->cause = DML_STORAGE_ERROR; e->native_code = code;
  snprintf(e->stage,sizeof(e->stage),"export.cleanup");
  snprintf(e->detail,sizeof(e->detail),"%s",detail);
  return e->code;
}
static void number_key(uint8_t key[9], uint8_t prefix, uint64_t index) {
  key[0] = prefix; dml_write_u64_le(key + 1, index);
}
static dml_service_code put_number(exporter *x, uint8_t prefix, uint64_t n,
    const void *data, size_t len, dml_service_error *e) {
  uint8_t key[9]; number_key(key, prefix, n);
  return dml_graph_put(&x->index, key, sizeof(key), data, len, e);
}
static dml_service_code get_number(exporter *x, uint8_t prefix, uint64_t n,
    void *data, size_t len, dml_service_error *e) {
  uint8_t key[9]; bool found = false; number_key(key, prefix, n);
  dml_service_code s = dml_graph_get(&x->index, key, sizeof(key), data, len, &found, e);
  return s != DML_SERVICE_OK || found ? s : integrity(e, "missing private export index row");
}
static void object_key(uint8_t key[19], const typed_id *object) {
  key[0] = 'd'; dml_write_u16_le(key + 1, object->kind);
  memcpy(key + 3, object->id.bytes, 16);
}
static dml_service_code state(exporter *x, const typed_id *object, uint8_t *value,
    bool write, dml_service_error *e) {
  uint8_t key[19]; bool found = false; object_key(key, object);
  if (write) return dml_graph_put(&x->index, key, sizeof(key), value, sizeof(*value), e);
  *value = 0;
  return dml_graph_get(&x->index, key, sizeof(key), value, sizeof(*value), &found, e);
}
static dml_service_code borrow(exporter *x, const typed_id *object, bool linked,
    dml_bytes *packed, dml_service_error *e) {
  dml_error cause = {0};
  dml_status s = dml_txn_borrow_object(x->txn, object->kind, &object->id, RECORD_LIMIT, packed, &cause);
  if (s == DML_INVALID_BOUNDS && strcmp(cause.detail, "object exceeds transfer record size limit") == 0)
    return bounds(e, "packed record exceeds 16 MiB");
  return s == DML_OK ? DML_SERVICE_OK : dml_service_from_core(e, &cause,
      "export.read", linked || x->authorization || x->selected);
}
static dml_service_code enter(exporter *x, typed_id object, bool linked,
    dfs_frame *frame, dml_service_error *e) {
  if (x->visits >= DML_EXPORT_COUNT_LIMIT) return bounds(e, "record visit ceiling exceeded");
  dml_bytes packed = {0};
  dml_service_code s = borrow(x, &object, linked, &packed, e);
  if (s != DML_SERVICE_OK) return s;
  if (!x->authorization) {
    uint64_t size = (uint64_t)packed.len + 24;
    if (x->result.total_bytes > DML_EXPORT_TOTAL_LIMIT ||
        size > DML_EXPORT_TOTAL_LIMIT - x->result.total_bytes)
      return bounds(e, "stream exceeds encoded byte ceiling");
    x->result.total_bytes += size;
  }
  x->visits++;
  uint8_t active = 1;
  s = state(x, &object, &active, true, e);
  if (s != DML_SERVICE_OK) return s;
  *frame = (dfs_frame){.object = object, .first = x->edges};
  if (x->authorization) {
    for (size_t i = 0; i < x->result.root_count; i++)
      if (x->wanted[i] && memcmp(object.id.bytes, x->result.roots[i].bytes, 16) == 0) {
        x->wanted[i] = false; x->remaining--;
      }
    if (x->remaining == 0) return DML_SERVICE_OK;
  }
  /* The public checked cursor, not a second packed-layout dependency parser,
   * decides every dependency and preserves all ordered commit parents. */
  dml_dependency_cursor *cursor = NULL; dml_error cause = {0};
  dml_status core = dml_dependencies_open(packed, &cursor, &cause);
  if (core != DML_OK) return dml_service_from_core(e, &cause, "export.dependencies", true);
  while (s == DML_SERVICE_OK) {
    bool has = false; typed_id child = {0};
    core = dml_dependencies_next(cursor, &has, &child.kind, &child.id, &cause);
    if (core != DML_OK) { s = dml_service_from_core(e, &cause, "export.dependencies", true); break; }
    if (!has) break;
    if (x->authorization && child.kind != DML_REC_COMMIT) continue;
    if (x->edges >= DML_EXPORT_COUNT_LIMIT) { s = bounds(e, "dependency entry ceiling exceeded"); break; }
    s = put_number(x, 'e', x->edges, &child, sizeof(child), e);
    if (s == DML_SERVICE_OK) { x->edges++; frame->count++; }
  }
  dml_dependencies_close(cursor);
  return s;
}
static dml_service_code finish(exporter *x, const dfs_frame *frame, dml_service_error *e) {
  dml_service_code s = DML_SERVICE_OK;
  if (!x->authorization && frame->object.kind == DML_REC_NODE) {
    dml_bytes packed = {0}; s = borrow(x, &frame->object, true, &packed, e);
    if (s != DML_SERVICE_OK) return s;
    if (dml_read_u32_le(packed.data + 20) == DML_NODE_ERROR) {
      typed_id target = {.kind = DML_REC_DATUM}; memcpy(target.id.bytes, packed.data + 24, 16);
      s = borrow(x, &target, true, &packed, e);
      if (s == DML_SERVICE_OK && dml_read_u32_le(packed.data + 20) != DML_DATUM_ERROR)
        s = integrity(e, "ERROR node target is not an ERROR datum");
    }
  }
  uint8_t done = 2;
  if (s == DML_SERVICE_OK) s = state(x, &frame->object, &done, true, e);
  if (s == DML_SERVICE_OK && !x->authorization) {
    s = put_number(x, 'i', x->result.record_count, &frame->object, sizeof(frame->object), e);
    if (s == DML_SERVICE_OK) x->result.record_count++;
  }
  return s;
}
static dml_service_code walk(exporter *x, const dml_object_id *root, dml_service_error *e) {
  typed_id object = {.kind = DML_REC_COMMIT, .id = *root}; uint8_t mark = 0;
  dml_service_code s = state(x, &object, &mark, false, e);
  if (s != DML_SERVICE_OK || mark == 2) return s;
  if (mark == 1) return integrity(e, "cycle in selected dependency closure");
  dfs_frame top = {0}; uint64_t depth = 1;
  s = enter(x, object, false, &top, e);
  if (s == DML_SERVICE_OK) s = put_number(x, 'p', depth, &top, sizeof(top), e);
  while (s == DML_SERVICE_OK && depth != 0 && (!x->authorization || x->remaining != 0)) {
    s = get_number(x, 'p', depth, &top, sizeof(top), e);
    if (s != DML_SERVICE_OK) break;
    if (top.next == top.count) { s = finish(x, &top, e); depth--; continue; }
    s = get_number(x, 'e', top.first + top.next++, &object, sizeof(object), e);
    if (s == DML_SERVICE_OK) s = put_number(x, 'p', depth, &top, sizeof(top), e);
    if (s == DML_SERVICE_OK) s = state(x, &object, &mark, false, e);
    if (s != DML_SERVICE_OK) break;
    if (mark == 1) { s = integrity(e, "cycle in selected dependency closure"); break; }
    if (mark == 2) continue;
    s = enter(x, object, true, &top, e);
    if (s == DML_SERVICE_OK) s = put_number(x, 'p', ++depth, &top, sizeof(top), e);
  }
  return s;
}
static dml_status authorize_ref(void *context, dml_bytes name, const dml_object_id *id, dml_error *cause) {
  (void)name;
  authorization_context *c = context;
  if (c->x->remaining == 0) return DML_OK;
  dml_service_code s = walk(c->x, id, c->error);
  if (s == DML_SERVICE_OK) return DML_OK;
  /* Preserve the complete service error in context; visitor code only stops
   * the repository's read cursor and never mutates its transaction. */
  *cause = (dml_error){.code = DML_INTEGRITY_ERROR};
  return DML_INTEGRITY_ERROR;
}
static int compare_id(const void *a, const void *b) { return memcmp(a, b, 16); }
static dml_service_code select_roots(exporter *x, const dml_export_options *o, dml_service_error *e) {
  for (size_t i = 0; i < o->root_count; i++) {
    bool duplicate = false;
    for (size_t j = 0; j < x->result.root_count; j++)
      if (memcmp(o->roots[i].bytes, x->result.roots[j].bytes, 16) == 0) duplicate = true;
    if (!duplicate) x->result.roots[x->result.root_count++] = o->roots[i];
  }
  for (size_t i = 0; i < o->selection_count; i++) {
    const dml_export_selection *selection = o->selections + i;
    dml_object_id current; dml_error cause = {0};
    dml_status s = dml_txn_read_typed_ref_id(x->txn, NULL, selection->kind == DML_REF_TAG,
        selection->name, &current, &cause);
    if (s != DML_OK) return dml_service_from_core(e, &cause, "export.selection", false);
    if (selection->expected != NULL) {
      if (memcmp(current.bytes, selection->expected->bytes, 16) != 0)
        return dml_service_fail(e, DML_SERVICE_CONFLICT, DML_INVALID_STATE, 0,
            "export.selection", "selected source ref changed");
    } else {
      bool duplicate = false;
      for (size_t j = 0; j < x->result.root_count; j++)
        if (memcmp(current.bytes, x->result.roots[j].bytes, 16) == 0) duplicate = true;
      if (!duplicate) {
        if (x->result.root_count == DML_REF_BATCH_MAX) return bounds(e, "too many selected roots");
        x->result.roots[x->result.root_count++] = current;
      }
    }
  }
  qsort(x->result.roots, x->result.root_count, sizeof(x->result.roots[0]), compare_id);
  size_t count = 0;
  for (size_t i = 0; i < x->result.root_count; i++)
    if (count == 0 || memcmp(x->result.roots[count - 1].bytes, x->result.roots[i].bytes, 16) != 0)
      x->result.roots[count++] = x->result.roots[i];
  /* Unused inline roots are also deterministic and contain no borrowed data. */
  memset(x->result.roots + count, 0, (DML_REF_BATCH_MAX - count) * sizeof(x->result.roots[0]));
  x->result.root_count = count;
  x->result.total_bytes = 24 + (uint64_t)count * 16;
  if (x->result.total_bytes > DML_EXPORT_TOTAL_LIMIT) return bounds(e, "stream header exceeds byte ceiling");
  return DML_SERVICE_OK;
}
#ifdef _WIN32
static bool wide_path(const char *path, wchar_t out[32768]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out, 32768) != 0;
}
static FILE *create_file(const char *path, bool *owned) {
  wchar_t wide[32768];
  if (!wide_path(path, wide)) { errno = EINVAL; return NULL; }
  int fd = _wopen(wide, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
  if (fd < 0) return NULL;
  *owned = true;
  FILE *file = _fdopen(fd,"wb");
  if (file == NULL) { int code = errno; _close(fd); errno = code; }
  return file;
}
static int remove_file(const char *path) {
  wchar_t wide[32768];
  if (wide_path(path, wide) && DeleteFileW(wide)) return 0;
  errno = EIO; return -1;
}
#define sync_file(file) _commit(_fileno(file))
static dml_service_code sync_parent(const char *path, dml_service_error *e) {
  (void)path; (void)e; return DML_SERVICE_OK;
}
#else
static FILE *create_file(const char *path, bool *owned) {
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  if (fd < 0) return NULL;
  *owned = true;
  FILE *file = fdopen(fd, "wb");
  if (file == NULL) { int code = errno; close(fd); errno = code; }
  return file;
}
#define remove_file remove
#define sync_file(file) fsync(fileno(file))
static dml_service_code sync_parent(const char *path, dml_service_error *e) {
  size_t len = strlen(path);
  char *directory = malloc(len + 2);
  if (directory == NULL) return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR,
      DML_OUT_OF_MEMORY, ENOMEM, "export.file", "allocating output parent path");
  memcpy(directory,path,len + 1);
  char *slash = strrchr(directory,'/');
  if (slash == NULL) { directory[0] = '.'; directory[1] = '\0'; }
  else if (slash == directory) slash[1] = '\0';
  else *slash = '\0';
  int fd = open(directory,O_RDONLY);
  free(directory);
  if (fd < 0) return io_error(e,"opening snapshot parent directory failed");
  dml_service_code s = DML_SERVICE_OK;
  if (fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP)
    s = io_error(e,"syncing snapshot parent directory failed");
  if (close(fd) != 0 && s == DML_SERVICE_OK) s = io_error(e,"closing snapshot parent directory failed");
  return s;
}
#endif
static dml_service_code write_bytes(FILE *file, dml_sha256_context *hash, const void *data,
    size_t len, dml_service_error *e) {
  const uint8_t *bytes = data;
  while (len != 0) {
    size_t count = len > COPY_BLOCK ? COPY_BLOCK : len;
    if (fwrite(bytes, 1, count, file) != count) return io_error(e, "writing snapshot stream failed");
    dml_sha256_update(hash, bytes, count); bytes += count; len -= count;
  }
  return DML_SERVICE_OK;
}
static dml_service_code emit(exporter *x, FILE *file, dml_service_error *e) {
  uint8_t header[24] = {'D','M','L','L'}; dml_sha256_context hash; dml_sha256_init(&hash);
  dml_write_u32_le(header + 4, 1); dml_write_u32_le(header + 8, (uint32_t)x->result.root_count);
  dml_write_u64_le(header + 16, x->result.record_count);
  dml_service_code s = write_bytes(file, &hash, header, sizeof(header), e);
  if (s == DML_SERVICE_OK) s = write_bytes(file, &hash, x->result.roots,
      x->result.root_count * sizeof(x->result.roots[0]), e);
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < x->result.record_count; i++) {
    typed_id object = {0}; dml_bytes packed = {0};
    s = get_number(x, 'i', i, &object, sizeof(object), e);
    if (s == DML_SERVICE_OK) s = borrow(x, &object, true, &packed, e);
    if (s != DML_SERVICE_OK) break;
    uint8_t frame[24] = {0}; dml_write_u16_le(frame, object.kind);
    dml_write_u32_le(frame + 4, (uint32_t)packed.len); memcpy(frame + 8, object.id.bytes, 16);
    s = write_bytes(file, &hash, frame, sizeof(frame), e);
    if (s == DML_SERVICE_OK) s = write_bytes(file, &hash, packed.data, packed.len, e);
  }
  if (s == DML_SERVICE_OK && (fflush(file) != 0 || sync_file(file) != 0))
    s = io_error(e, "syncing snapshot stream failed");
  if (s == DML_SERVICE_OK) dml_sha256_final(&hash, x->result.sha256);
  return s;
}
static bool alias(const void *p, size_t n, dml_txn *txn, const dml_export_options *o,
    const char *path, const char *parent) {
  return overlaps(p,n,txn,txn == NULL ? 0 : sizeof(*txn)) ||
      overlaps(p,n,txn == NULL ? NULL : txn->repo,txn == NULL ? 0 : sizeof(*txn->repo)) ||
      overlaps(p,n,o,o == NULL ? 0 : sizeof(*o)) ||
      overlaps(p,n,path,path == NULL ? 0 : strlen(path) + 1) ||
      overlaps(p,n,parent,parent == NULL ? 0 : strlen(parent) + 1);
}
dml_service_code dml_txn_export_file(dml_txn *txn, const char *path,
    const char *parent, const dml_export_options *o, dml_export_result *out, dml_service_error *error) {
  if (overlaps(error,sizeof(*error),out,out == NULL ? 0 : sizeof(*out)) ||
      alias(error,sizeof(*error),txn,o,path,parent)) return DML_SERVICE_INVALID_ARGUMENT;
  if (txn == NULL || path == NULL || path[0] == '\0' || o == NULL || out == NULL ||
      (parent != NULL && parent[0] == '\0')) return invalid(error, "read transaction, paths, options and empty output required");
  if (alias(out,sizeof(*out),txn,o,path,parent)) return invalid(error, "output overlaps input or transaction state");
  static const dml_export_result empty;
  if (memcmp(out,&empty,sizeof(empty)) != 0) return invalid(error, "export output must be zero initialized");
  if (!dml_txn_is_read(txn)) return dml_service_fail(error, DML_SERVICE_INVALID_ARGUMENT,
      DML_INVALID_STATE, 0, "export.arguments", "snapshot export requires a read transaction");
  if (o->root_count > DML_REF_BATCH_MAX || o->selection_count > DML_REF_BATCH_MAX)
    return bounds(error, "root/selection arrays exceed 256");
  if ((o->root_count != 0 && o->roots == NULL) || (o->selection_count != 0 && o->selections == NULL))
    return invalid(error, "nonempty arrays require input storage");
  if (overlaps(error,sizeof(*error),o->roots,o->root_count * sizeof(*o->roots)) ||
      overlaps(error,sizeof(*error),o->selections,o->selection_count * sizeof(*o->selections)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (overlaps(out,sizeof(*out),o->roots,o->root_count * sizeof(*o->roots)) ||
      overlaps(out,sizeof(*out),o->selections,o->selection_count * sizeof(*o->selections)))
    return invalid(error, "export output overlaps root/selection array");
  for (size_t i = 0; i < o->selection_count; i++) {
    const dml_export_selection *s = o->selections + i;
    if (overlaps(error,sizeof(*error),s->name.data,s->name.len) ||
        overlaps(error,sizeof(*error),s->expected,s->expected == NULL ? 0 : sizeof(*s->expected)))
      return DML_SERVICE_INVALID_ARGUMENT;
    if (overlaps(out,sizeof(*out),s->name.data,s->name.len) ||
        overlaps(out,sizeof(*out),s->expected,s->expected == NULL ? 0 : sizeof(*s->expected)))
      return invalid(error, "export output overlaps selected ref input");
    if (s->kind != DML_REF_HEAD && s->kind != DML_REF_TAG) return invalid(error, "export selects only local heads/tags");
    dml_error cause = {0};
    if (dml_name_validate(s->name,&cause) != DML_OK) return invalid(error, "invalid selected ref name");
  }
  exporter x = {.txn = txn, .selected = o->selection_count != 0 || o->reachable_only};
  dml_service_error local = {0};
  dml_service_code status = select_roots(&x,o,&local);
  if (status == DML_SERVICE_OK && o->reachable_only && x.result.root_count != 0) {
    x.authorization = true; x.remaining = x.result.root_count;
    for (size_t i = 0; i < x.remaining; i++) x.wanted[i] = true;
    status = dml_graph_open_at(&x.index,parent,".dml-export-",&local);
    authorization_context context = {&x,&local};
    dml_error cause = {0};
    dml_status core = DML_OK;
    if (status == DML_SERVICE_OK) core = dml_txn_ref_list(txn,authorize_ref,&context,&cause);
    if (status == DML_SERVICE_OK && core == DML_OK) core = dml_txn_tag_list(txn,authorize_ref,&context,&cause);
    if (status == DML_SERVICE_OK && local.code != DML_SERVICE_OK) status = local.code;
    if (status == DML_SERVICE_OK && core != DML_OK) status = dml_service_from_core(&local,&cause,"export.authorize",true);
    if (status == DML_SERVICE_OK && x.remaining != 0)
      status = dml_service_fail(&local,DML_SERVICE_NOT_FOUND,DML_NOT_FOUND,0,
          "export.authorize","saved roots are no longer live-reachable");
    int cleanup = dml_graph_close(&x.index,&local);
    if (status == DML_SERVICE_OK && cleanup != 0)
      status = cleanup_failure(&local,cleanup,"authorization scratch cleanup failed");
    x.authorization = false; x.visits = x.edges = 0;
  }
  if (status == DML_SERVICE_OK) status = dml_graph_open_at(&x.index,parent,".dml-export-",&local);
  for (size_t i = 0; status == DML_SERVICE_OK && i < x.result.root_count; i++)
    status = walk(&x,x.result.roots + i,&local);
  FILE *file = NULL; bool owned = false;
  if (status == DML_SERVICE_OK) {
    file = create_file(path,&owned);
    if (file == NULL) status = io_error(&local,"creating fresh snapshot output failed");
  }
  if (status == DML_SERVICE_OK) status = emit(&x,file,&local);
  if (file != NULL && fclose(file) != 0 && status == DML_SERVICE_OK)
    status = io_error(&local,"closing snapshot stream failed");
  if (status == DML_SERVICE_OK) status = sync_parent(path,&local);
  int cleanup = dml_graph_close(&x.index,&local);
  if (status == DML_SERVICE_OK && cleanup != 0)
    status = cleanup_failure(&local,cleanup,"snapshot scratch cleanup failed");
  if (status != DML_SERVICE_OK && owned && remove_file(path) != 0) {
    if (local.cleanup_native_code == 0) local.cleanup_native_code = errno;
    size_t used = strlen(local.cleanup_detail);
    snprintf(local.cleanup_detail + used,sizeof(local.cleanup_detail) - used,
        "%sowned snapshot output cleanup failed",used == 0 ? "" : "; ");
  }
  if (status == DML_SERVICE_OK) *out = x.result;
  if (error != NULL) *error = local;
  return status;
}

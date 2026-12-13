#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#endif

#include "commit_graph.h"
#include "encoding.h"
#include "service_internal.h"

/* Test builds replace only this compile-time ceiling, not installed state. */
#ifndef DML_GRAPH_MAP_SIZE
#if defined(_WIN32) || SIZE_MAX <= UINT32_MAX
#define DML_GRAPH_MAP_SIZE UINT64_C(268435456)
#else
#define DML_GRAPH_MAP_SIZE UINT64_C(8589934592)
#endif
#endif
#ifndef DML_GRAPH_PENDING_LIMIT
#define DML_GRAPH_PENDING_LIMIT DML_GRAPH_MAX_COUNT
#endif
#define FLUSH_INTERVAL 256u
#define MAX_TEMP_PATH 32768u

static dml_service_code scratch_error(dml_service_error *e, int code) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR,
      code == MDB_MAP_FULL ? DML_MAP_FULL : code == ENOMEM ? DML_OUT_OF_MEMORY : DML_STORAGE_ERROR,
      code, "commit_graph.scratch", "private commit-graph scratch operation failed");
}

#ifdef _WIN32
static bool wide_path(const char *path, wchar_t wide[MAX_TEMP_PATH]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, MAX_TEMP_PATH) != 0;
}
static bool create_private_directory(const char *path) {
  wchar_t wide[MAX_TEMP_PATH];
  if (!wide_path(path, wide)) return false;
  PSECURITY_DESCRIPTOR descriptor = NULL;
  /* Protected DACL: only the directory owner receives access. Do not inherit
   * permissive ACLs when the system temporary root is shared. */
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)",
          SDDL_REVISION_1, &descriptor, NULL)) return false;
  SECURITY_ATTRIBUTES attributes = {sizeof(attributes), descriptor, FALSE};
  BOOL result = CreateDirectoryW(wide, &attributes);
  DWORD code = GetLastError();
  LocalFree(descriptor);
  SetLastError(code);
  return result != 0;
}
#endif

static dml_service_code temporary_directory(dml_commit_graph *g, const char *parent,
    const char *prefix, dml_service_error *e) {
#ifdef _WIN32
  wchar_t wide[MAX_TEMP_PATH];
  char temporary_base[MAX_TEMP_PATH];
  const char *base = temporary_base;
  if (parent == NULL) {
    DWORD length = GetTempPathW(MAX_TEMP_PATH, wide);
    if (length == 0 || length >= MAX_TEMP_PATH ||
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, temporary_base, sizeof(temporary_base), NULL, NULL) == 0)
      return scratch_error(e, (int)GetLastError());
  }
#else
  const char *base = getenv("TMPDIR");
  if (base == NULL || base[0] == '\0') base = "/tmp";
#endif
  if (parent != NULL) base = parent;
  size_t len = strlen(base);
  if (len > MAX_TEMP_PATH - 80)
    return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
        "commit_graph.scratch", "temporary directory path is too long");
  g->directory = malloc(len + 80);
  g->path = malloc(len + 96);
  if (g->directory == NULL || g->path == NULL) return scratch_error(e, ENOMEM);
#ifdef _WIN32
  /* Exclusive owner-only directory creation, never a file reservation followed
   * by unlink/reopen. No repository or existing directory is accepted. */
  static volatile LONG sequence;
  bool created = false;
  for (unsigned attempt = 0; attempt < 256; attempt++) {
    snprintf(g->directory, len + 80, "%s\\%s%lu-%lu-%lu", base, prefix,
        (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount(),
        (unsigned long)InterlockedIncrement(&sequence));
    if (create_private_directory(g->directory)) { created = true; break; }
    if (GetLastError() != ERROR_ALREADY_EXISTS) return scratch_error(e, (int)GetLastError());
  }
  if (!created) return scratch_error(e, ERROR_ALREADY_EXISTS);
#else
  snprintf(g->directory, len + 80, "%s/%sXXXXXX", base, prefix);
  if (mkdtemp(g->directory) == NULL) return scratch_error(e, errno);
#endif
  g->owned = true;
#ifdef _WIN32
  snprintf(g->path, len + 96, "%s\\index", g->directory);
#else
  snprintf(g->path, len + 96, "%s/index", g->directory);
  if (parent == NULL) {
    /* Only our newly created default scratch root may follow TMPDIR aliases.
     * Caller-supplied parents retain their original spelling and no-follow
     * checks. Size both paths from the physical spelling, not the alias. */
    char physical[MAX_TEMP_PATH + 1];
    if (realpath(g->directory, physical) == NULL) return scratch_error(e, errno);
    size_t size = strlen(physical) + 1;
    char *directory = malloc(size), *path = malloc(size + 6);
    if (directory == NULL || path == NULL) {
      free(directory); free(path); return scratch_error(e, ENOMEM);
    }
    memcpy(directory, physical, size);
    snprintf(path, size + 6, "%s/index", directory);
    free(g->directory); free(g->path);
    g->directory = directory; g->path = path;
  }
#endif
  return DML_SERVICE_OK;
}

int dml_graph_close(dml_commit_graph *g, dml_service_error *error) {
  int code = 0;
  bool index_left = false, directory_left = false;
  if (g->txn != NULL) mdb_txn_abort(g->txn);
  if (g->env != NULL) mdb_env_close(g->env);
  if (g->owned) {
#ifdef _WIN32
    wchar_t wide[MAX_TEMP_PATH];
    if (!wide_path(g->path, wide) || !DeleteFileW(wide)) {
      DWORD failure = GetLastError();
      if (failure != ERROR_FILE_NOT_FOUND && failure != ERROR_PATH_NOT_FOUND) {
        code = (int)failure; index_left = true;
      }
    }
    if (!wide_path(g->directory, wide) || !RemoveDirectoryW(wide)) {
      DWORD failure = GetLastError();
      if (failure != ERROR_FILE_NOT_FOUND && failure != ERROR_PATH_NOT_FOUND) {
        if (code == 0) code = (int)failure;
        directory_left = true;
      }
    }
#else
    if (remove(g->path) != 0 && errno != ENOENT) { code = errno; index_left = true; }
    if (rmdir(g->directory) != 0 && errno != ENOENT) {
      if (code == 0) code = errno;
      directory_left = true;
    }
#endif
  }
  if (code != 0 && error != NULL) {
    error->cleanup_native_code = code;
    snprintf(error->cleanup_detail, sizeof(error->cleanup_detail),
        "private scratch cleanup incomplete:%s%s", index_left ? " index" : "",
        directory_left ? " directory" : "");
  }
  free(g->path);
  free(g->directory);
  *g = (dml_commit_graph){0};
  return code;
}

dml_service_code dml_graph_open_at(dml_commit_graph *g, const char *parent,
    const char *prefix, dml_service_error *e) {
  dml_service_code status = temporary_directory(g, parent, prefix, e);
  if (status != DML_SERVICE_OK) return status;
  int code = mdb_env_create(&g->env);
  if (code == MDB_SUCCESS) code = mdb_env_set_mapsize(g->env, (size_t)DML_GRAPH_MAP_SIZE);
  /* Disable read TLS even though the scratch uses a writer: destruction owns
   * only scratch and must not manipulate the caller snapshot or its TLS slot.
   * Each successful next commits before returning: no scratch writer crosses
   * caller code or a possible Python finalizer thread. */
  if (code == MDB_SUCCESS) code = mdb_env_open(g->env, g->path,
      MDB_NOSUBDIR | MDB_NOLOCK | MDB_NOSYNC | MDB_NOTLS, 0600);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(g->env, NULL, 0, &g->txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(g->txn, NULL, 0, &g->dbi);
  return code == MDB_SUCCESS ? DML_SERVICE_OK : scratch_error(e, code);
}

dml_service_code dml_graph_open(dml_commit_graph *g, dml_service_error *e) {
  return dml_graph_open_at(g, NULL, "dml-history-", e);
}

static dml_service_code ensure_writer(dml_commit_graph *g, dml_service_error *e) {
  if (g->txn != NULL) return DML_SERVICE_OK;
  int code = mdb_txn_begin(g->env, NULL, 0, &g->txn);
  return code == MDB_SUCCESS ? DML_SERVICE_OK : scratch_error(e, code);
}

dml_service_code dml_graph_flush(dml_commit_graph *g, dml_service_error *e) {
  if (g->txn == NULL) return DML_SERVICE_OK;
  int code = mdb_txn_commit(g->txn);
  g->txn = NULL;
  g->dirty = 0;
  return code == MDB_SUCCESS ? DML_SERVICE_OK : scratch_error(e, code);
}

dml_service_code dml_graph_get(dml_commit_graph *g, const uint8_t *key, size_t keylen,
    void *out, size_t len, bool *found, dml_service_error *e) {
  dml_service_code status = ensure_writer(g, e);
  if (status != DML_SERVICE_OK) return status;
  MDB_val k = {keylen, (void *)key}, v;
  int code = mdb_get(g->txn, g->dbi, &k, &v);
  *found = code == MDB_SUCCESS;
  if (code == MDB_NOTFOUND) return DML_SERVICE_OK;
  if (code != MDB_SUCCESS) return scratch_error(e, code);
  if (v.mv_size != len) return scratch_error(e, MDB_CORRUPTED);
  memcpy(out, v.mv_data, len);
  return DML_SERVICE_OK;
}

dml_service_code dml_graph_put(dml_commit_graph *g, const uint8_t *key, size_t keylen,
    const void *data, size_t len, dml_service_error *e) {
  dml_service_code status = ensure_writer(g, e);
  if (status != DML_SERVICE_OK) return status;
  MDB_val k = {keylen, (void *)key}, v = {len, (void *)data};
  int code = mdb_put(g->txn, g->dbi, &k, &v, 0);
  if (code != MDB_SUCCESS) return scratch_error(e, code);
  return ++g->dirty >= FLUSH_INTERVAL ? dml_graph_flush(g, e) : DML_SERVICE_OK;
}

static void state_key(uint8_t key[19], const dml_object_id *id) {
  key[0] = 'o'; dml_write_u16_le(key + 1, DML_REC_COMMIT);
  memcpy(key + 3, id->bytes, DML_OBJECT_ID_SIZE);
}
static void pending_key(uint8_t key[9], uint64_t n) {
  key[0] = 'p'; dml_write_u64_le(key + 1, n);
}

dml_service_code dml_graph_state(dml_commit_graph *g, const dml_object_id *id,
    uint8_t *state, dml_service_error *e) {
  uint8_t key[19]; bool found;
  state_key(key, id); *state = 0;
  return dml_graph_get(g, key, sizeof(key), state, sizeof(*state), &found, e);
}

dml_service_code dml_graph_mark(dml_commit_graph *g, const dml_object_id *id,
    uint8_t state, dml_service_error *e) {
  uint8_t key[19]; state_key(key, id);
  return dml_graph_put(g, key, sizeof(key), &state, sizeof(state), e);
}

dml_service_code dml_graph_push(dml_commit_graph *g, dml_graph_task task, dml_service_error *e) {
  if (g->pending >= DML_GRAPH_PENDING_LIMIT)
    return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0,
        "commit_graph.pending", "pending graph task ceiling exceeded");
  uint8_t key[9], wire[17]; pending_key(key, g->pending);
  memcpy(wire, task.id.bytes, 16); wire[16] = task.exit;
  dml_service_code status = dml_graph_put(g, key, sizeof(key), wire, sizeof(wire), e);
  if (status == DML_SERVICE_OK) g->pending++;
  return status;
}

dml_service_code dml_graph_pop(dml_commit_graph *g, dml_graph_task *task, dml_service_error *e) {
  uint8_t key[9], wire[17]; bool found;
  pending_key(key, g->pending - 1);
  dml_service_code status = dml_graph_get(g, key, sizeof(key), wire, sizeof(wire), &found, e);
  if (status != DML_SERVICE_OK) return status;
  if (!found) return scratch_error(e, MDB_CORRUPTED);
  MDB_val k = {sizeof(key), key};
  int code = mdb_del(g->txn, g->dbi, &k, NULL);
  if (code != MDB_SUCCESS) return scratch_error(e, code);
  memcpy(task->id.bytes, wire, 16); task->exit = wire[16];
  g->pending--;
  return ++g->dirty >= FLUSH_INTERVAL ? dml_graph_flush(g, e) : DML_SERVICE_OK;
}

/* Short-lived cursor: no LMDB page/cursor survives an index update. */
dml_service_code dml_graph_scan(dml_commit_graph *g, uint8_t prefix,
    uint8_t *key, size_t *keylen, size_t keycap, void *out, size_t len,
    bool *found, dml_service_error *e) {
  *found = false;
  dml_service_code status = ensure_writer(g, e);
  if (status != DML_SERVICE_OK) return status;
  MDB_cursor *cursor = NULL;
  int code = mdb_cursor_open(g->txn, g->dbi, &cursor);
  if (code != MDB_SUCCESS) return scratch_error(e, code);
  uint8_t first = prefix;
  MDB_val k = {*keylen == 0 ? 1 : *keylen, *keylen == 0 ? &first : key}, v;
  code = mdb_cursor_get(cursor, &k, &v, MDB_SET_RANGE);
  if (code == MDB_SUCCESS && *keylen != 0 && k.mv_size == *keylen &&
      memcmp(k.mv_data, key, *keylen) == 0)
    code = mdb_cursor_get(cursor, &k, &v, MDB_NEXT);
  if (code == MDB_SUCCESS && k.mv_size != 0 && ((uint8_t *)k.mv_data)[0] == prefix) {
    if (k.mv_size > keycap || v.mv_size != len) code = MDB_CORRUPTED;
    else {
      memcpy(key, k.mv_data, k.mv_size); *keylen = k.mv_size;
      memcpy(out, v.mv_data, len); *found = true;
    }
  }
  mdb_cursor_close(cursor);
  return code == MDB_SUCCESS || code == MDB_NOTFOUND ? DML_SERVICE_OK : scratch_error(e, code);
}

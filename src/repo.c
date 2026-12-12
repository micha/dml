#define _XOPEN_SOURCE 700
#include <dirent.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <lmdb.h>
#include <utf8proc.h>

#include "dml/repo.h"
#include "encoding.h"
#include "error_internal.h"
#include "object_internal.h"
#include "record_internal.h"
#include "repo_internal.h"

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define dml_mkdir(path) _mkdir(path)
#define dml_rmdir(path) _rmdir(path)
#else
#include <unistd.h>
#define dml_mkdir(path) mkdir(path, 0777)
#define dml_rmdir(path) rmdir(path)
#endif

struct dml_repo {
  MDB_env *env;
  MDB_dbi dbi;
  uint32_t schema;
  size_t active_txns;
  bool readonly;
  char *path; /* Resolved at open, independent of later working-directory changes. */
};

struct dml_txn {
  dml_repo *repo;
  MDB_txn *native;
  dml_txn_mode mode;
  int poisoned;
};

static dml_status storage_error(dml_error *error, int code, const char *context) {
  dml_status status = code == MDB_MAP_FULL ? DML_MAP_FULL : DML_STORAGE_ERROR;
  char detail[128];
  (void)snprintf(detail, sizeof(detail), "%s: %s", context, mdb_strerror(code));
  return dml_set_error(error, status, code, detail);
}

static int path_kind(const char *path, int *is_directory) {
  struct stat info;
  if (stat(path, &info) != 0) {
    return errno == ENOENT ? 0 : -1;
  }
  *is_directory = S_ISDIR(info.st_mode);
  return 1;
}

static int directory_empty(const char *path) {
  DIR *directory = opendir(path);
  struct dirent *entry;
  if (directory == NULL) {
    return -1;
  }
  errno = 0;
  while ((entry = readdir(directory)) != NULL) {
    if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
      closedir(directory);
      return 0;
    }
  }
  int code = errno;
  if (closedir(directory) != 0 && code == 0) code = errno;
  if (code != 0) { errno = code; return -1; }
  return 1;
}

static int environment_file_exists(const char *path) {
  size_t len = strlen(path);
  char *file = malloc(len + 10);
  struct stat info;
  int exists;
  if (file == NULL) {
    return -1;
  }
  (void)snprintf(file, len + 10, "%s%cdata.mdb", path,
#ifdef _WIN32
                 '\\'
#else
                 '/'
#endif
  );
  exists = stat(file, &info) == 0;
  free(file);
  return exists;
}

static dml_status validate_schema_value(const MDB_val *value, uint32_t *schema,
                                        dml_error *error) {
  dml_status status = dml_record_validate(value->mv_data, value->mv_size, error);
  if (status != DML_OK) {
    return status;
  }
  if (dml_read_u16_le((const uint8_t *)value->mv_data + 6) != DML_REC_META) {
    return dml_set_error(error, DML_INVALID_KIND, 0,
                         "record_type=meta;detail=record_type");
  }
  *schema = dml_read_u32_le((const uint8_t *)value->mv_data + 20);
  return DML_OK;
}

static const char schema_key[] = "meta/schema";

static dml_status initialize_or_check(dml_repo *repo, int create,
                                      dml_error *error) {
  uint8_t schema_record[DML_META_SIZE];
  MDB_txn *txn = NULL;
  MDB_val key = {sizeof(schema_key) - 1, (void *)schema_key};
  MDB_val value;
  int code = mdb_txn_begin(repo->env, NULL, create ? 0 : MDB_RDONLY, &txn);
  if (code != MDB_SUCCESS) {
    return storage_error(error, code, "beginning schema transaction");
  }
  code = mdb_dbi_open(txn, NULL, 0, &repo->dbi);
  if (code == MDB_SUCCESS) {
    code = mdb_get(txn, repo->dbi, &key, &value);
  }
  if (code == MDB_NOTFOUND && create) {
    MDB_stat stats;
    code = mdb_stat(txn, repo->dbi, &stats);
    if (code == MDB_SUCCESS && stats.ms_entries != 0) {
      mdb_txn_abort(txn);
      return dml_set_error(error, DML_INVALID_STATE, 0,
                           "repository database has no schema");
    }
    if (code == MDB_SUCCESS) {
      dml_encode_meta(schema_record);
      value.mv_data = schema_record;
      value.mv_size = sizeof(schema_record);
      code = mdb_put(txn, repo->dbi, &key, &value, MDB_NOOVERWRITE);
      if (code == MDB_SUCCESS) repo->schema = DML_SCHEMA_VERSION;
    }
  } else if (code == MDB_SUCCESS) {
    dml_status status = validate_schema_value(&value, &repo->schema, error);
    if (status != DML_OK) {
      mdb_txn_abort(txn);
      return status;
    }
  } else if (code == MDB_NOTFOUND) {
    mdb_txn_abort(txn);
    return dml_set_error(error, DML_NOT_FOUND, code, "repository schema is missing");
  }
  if (code != MDB_SUCCESS) {
    mdb_txn_abort(txn);
    return storage_error(error, code, "accessing repository schema");
  }
  if (create) {
    code = mdb_txn_commit(txn);
    if (code != MDB_SUCCESS) {
      return storage_error(error, code, "committing repository schema");
    }
  } else {
    mdb_txn_abort(txn);
  }
  return DML_OK;
}

static char *canonical_path(const char *path);

static dml_status repo_open(const char *path, const dml_repo_options *options,
                             bool readonly, dml_repo **out, dml_error *error) {
  dml_repo_options defaults = {false, DML_REPO_DEFAULT_MAP_SIZE};
  dml_repo *repo;
  int exists;
  int is_directory = 0;
  int empty = 0;
  int has_environment = 0;
  int code;
  dml_status status;

  if (out == NULL || *out != NULL || path == NULL || path[0] == '\0') {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid repository path");
  }
  *out = NULL;
  dml_error_clear(error);
  if (options == NULL) {
    options = &defaults;
  }
  if (options->map_size != 0 && options->map_size < 1048576) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0,
                         "repository map size must be at least 1 MiB");
  }
  exists = path_kind(path, &is_directory);
  if (exists < 0 || (exists > 0 && !is_directory)) {
    return dml_set_error(error, DML_STORAGE_ERROR, errno,
                         "repository path is not a directory");
  }
  if (exists == 0) {
    if (!options->create) {
      return dml_set_error(error, DML_NOT_FOUND, ENOENT, "repository path does not exist");
    }
    /* EEXIST here requires another creator between stat and mkdir; no-value race simulation. */
    if (dml_mkdir(path) != 0 &&
        errno != EEXIST) { /* LCOV_EXCL_BR_LINE */
      return dml_set_error(error, DML_STORAGE_ERROR, errno,
                           "creating repository directory failed");
    }
    empty = 1;
  } else {
    empty = directory_empty(path);
    if (empty < 0) {
      return dml_set_error(error, DML_STORAGE_ERROR, errno,
                           "reading repository directory failed");
    }
    has_environment = environment_file_exists(path);
    if (has_environment < 0) {
      return dml_set_error(error, DML_OUT_OF_MEMORY, 0,
                           "checking repository environment failed");
    }
    if (!empty && !has_environment) {
      return dml_set_error(error, DML_INVALID_STATE, 0,
                           "nonempty directory is not an LMDB environment");
    }
    if (empty && !options->create) {
      return dml_set_error(error, DML_NOT_FOUND, 0, "repository directory is empty");
    }
  }
  repo = calloc(1, sizeof(*repo));
  if (repo == NULL) {
    return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "allocating repository handle");
  }
  repo->path = canonical_path(path);
  if (repo->path == NULL) {
    free(repo);
    return dml_set_error(error, errno == ENOMEM ? DML_OUT_OF_MEMORY : DML_STORAGE_ERROR,
      errno, "resolving repository path failed");
  }
  code = mdb_env_create(&repo->env);
  if (code == MDB_SUCCESS && !readonly) {
    code = mdb_env_set_mapsize(repo->env,
                               options->map_size == 0 ? DML_REPO_DEFAULT_MAP_SIZE
                                                      : options->map_size);
  }
  if (code == MDB_SUCCESS) {
    code = mdb_env_open(repo->env, path, readonly ? MDB_RDONLY : 0, 0664);
  }
  if (code != MDB_SUCCESS) {
    if (repo->env != NULL) mdb_env_close(repo->env);
    free(repo->path);
    free(repo);
    return storage_error(error, code, "opening LMDB environment");
  }
  status = initialize_or_check(repo, options->create, error);
  if (status != DML_OK) {
    mdb_env_close(repo->env);
    free(repo->path);
    free(repo);
    return status;
  }
  repo->readonly = readonly;
  *out = repo;
  return DML_OK;
}

dml_status dml_repo_open(const char *path, const dml_repo_options *options,
                         dml_repo **out, dml_error *error) {
  return repo_open(path, options, false, out, error);
}

dml_status dml_repo_open_readonly(const char *path, dml_repo **out, dml_error *error) {
  return repo_open(path, NULL, true, out, error);
}

static bool path_separator(char c) {
#ifdef _WIN32
  return c == '/' || c == '\\';
#else
  return c == '/';
#endif
}

static bool sync_sidecar_path(const char *path) {
  static const char marker[] = ".dml-incremental-sync-v1";
  while (*path != '\0') {
    while (path_separator(*path)) path++;
    const char *start = path;
    while (*path != '\0' && !path_separator(*path)) path++;
    if ((size_t)(path - start) == sizeof(marker) - 1 &&
#ifdef _WIN32
        _strnicmp(start, marker, sizeof(marker) - 1) == 0
#else
        memcmp(start, marker, sizeof(marker) - 1) == 0
#endif
    ) return true;
  }
  return false;
}

/* Resolve aliases before touching a destination, including Windows junctions.
 * _fullpath alone is insufficient: it does not resolve junctions/symlinks. */
static char *canonical_path(const char *path) {
#ifdef _WIN32
  HANDLE handle = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
    NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (handle == INVALID_HANDLE_VALUE) { errno = EIO; return NULL; }
  DWORD length = GetFinalPathNameByHandleA(handle, NULL, 0, FILE_NAME_NORMALIZED);
  char *resolved = length == 0 ? NULL : malloc((size_t)length + 1);
  bool allocated = resolved != NULL;
  if (allocated) {
    DWORD written = GetFinalPathNameByHandleA(handle, resolved, length + 1, FILE_NAME_NORMALIZED);
    if (written == 0 || written > length) { free(resolved); resolved = NULL; }
  }
  CloseHandle(handle);
  if (resolved == NULL) errno = length == 0 || allocated ? EIO : ENOMEM;
  return resolved;
#else
  return realpath(path, NULL);
#endif
}

static char *canonical_parent(const char *path) {
  size_t length = strlen(path);
  char *parent = malloc(length + 2);
  if (parent == NULL) return NULL;
  memcpy(parent, path, length + 1);
  while (length > 1 && path_separator(parent[length - 1])) parent[--length] = '\0';
  size_t split = length;
  while (split > 0 && !path_separator(parent[split - 1])) split--;
  if (split == 0) { parent[0] = '.'; parent[1] = '\0'; }
  else {
    /* Keep the root separator, including C:\\ on Windows. */
    if (split > 1 && parent[split - 2] != ':') split--;
    parent[split] = '\0';
  }
  char *resolved = canonical_path(parent);
  free(parent);
  return resolved;
}

static char *child_path(const char *parent, const char *name) {
  size_t length = strlen(parent), suffix = strlen(name);
  if (length > SIZE_MAX - suffix - 2) return NULL;
  char *path = malloc(length + suffix + 2);
  if (path != NULL) (void)snprintf(path, length + suffix + 2, "%s/%s", parent, name);
  return path;
}

static dml_status validate_compact_copy(const char *path, dml_error *error) {
  dml_repo *copy = NULL;
  dml_txn *txn = NULL;
  dml_repo_integrity integrity;
  dml_repo_stats stats;
  dml_status status = dml_repo_open_readonly(path, &copy, error);
  if (status == DML_OK) status = dml_txn_begin(copy, DML_TXN_READ, &txn, error);
  if (status == DML_OK) status = dml_txn_stats(txn, &stats, error);
  if (status == DML_OK) status = dml_txn_check_integrity(txn, &integrity, NULL, NULL, error);
  if (status == DML_OK && (integrity.broken_refs || integrity.invalid_entries ||
      integrity.invalid_objects || integrity.broken_reachable_edges ||
      integrity.broken_unreachable_edges || integrity.broken_unreachable_objects))
    status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "compact snapshot has integrity damage");
  dml_txn_abort(&txn);
  if (copy != NULL) (void)dml_repo_close(&copy, NULL);
  return status;
}

dml_status dml_repo_compact(dml_repo *repo, const char *destination, dml_error *error) {
  if (repo == NULL || destination == NULL || destination[0] == '\0')
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "compact requires repository and destination");
  if (repo->active_txns != 0)
    return dml_set_error(error, DML_INVALID_STATE, 0, "compact requires no active transactions");
  if (sync_sidecar_path(destination))
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "compact cannot use incremental-sync staging");
  int is_directory = 0;
  int exists = path_kind(destination, &is_directory);
  if (exists < 0 || (exists > 0 && !is_directory))
    return dml_set_error(error, DML_INVALID_STATE, 0, "compact destination is not a directory");
  int code;
  const char *source = repo->path;
  char *resolved = exists ? canonical_path(destination) : canonical_parent(destination);
  if (resolved == NULL) {
    return dml_set_error(error, DML_STORAGE_ERROR, errno, "resolving compact paths failed");
  }
#ifdef _WIN32
  bool same = exists && _stricmp(source, resolved) == 0;
#else
  bool same = exists && strcmp(source, resolved) == 0;
#endif
  bool sidecar = sync_sidecar_path(source) || sync_sidecar_path(resolved);
  free(resolved);
  if (same || sidecar)
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "compact cannot use source or incremental-sync staging");
  if (exists) {
    int empty = directory_empty(destination);
    if (empty != 1) return dml_set_error(error, empty == 0 ? DML_INVALID_STATE : DML_STORAGE_ERROR,
      empty == 0 ? 0 : errno, "compact destination must be empty");
  }
  char *temporary = child_path(destination, ".dml-compact-tmp");
  char *data = temporary == NULL ? NULL : child_path(temporary, "data.mdb");
  char *lock = temporary == NULL ? NULL : child_path(temporary, "lock.mdb");
  char *published = child_path(destination, "data.mdb");
  if (temporary == NULL || data == NULL || lock == NULL || published == NULL) {
    free(temporary); free(data); free(lock); free(published);
    return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "allocating compact paths");
  }
  dml_status status = DML_OK;
  bool owned = false;
  if (!exists && dml_mkdir(destination) != 0)
    status = dml_set_error(error, DML_STORAGE_ERROR, errno, "creating compact destination failed");
  if (status == DML_OK) {
    if (dml_mkdir(temporary) != 0)
      status = dml_set_error(error, DML_STORAGE_ERROR, errno, "reserving private compact directory failed");
    else owned = true;
  }
  if (status == DML_OK) {
    code = mdb_env_copy2(repo->env, temporary, MDB_CP_COMPACT);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "copying compact snapshot");
  }
  if (status == DML_OK) status = validate_compact_copy(temporary, error);
  if (status == DML_OK) {
    /* Publish without replacing any existing file. Windows requires a native
     * path operation, NOT passing a UCRT file descriptor as an LMDB HANDLE. */
#ifdef _WIN32
    if (!MoveFileExA(data, published, MOVEFILE_WRITE_THROUGH))
      status = dml_set_error(error, DML_STORAGE_ERROR, (int)GetLastError(), "publishing compact snapshot failed");
#else
    if (link(data, published) != 0)
      status = dml_set_error(error, DML_STORAGE_ERROR, errno, "publishing compact snapshot failed");
#endif
  }
  if (owned) {
    (void)remove(data);
    (void)remove(lock);
    (void)dml_rmdir(temporary);
  }
  free(temporary); free(data); free(lock); free(published);
  if (status == DML_OK) dml_error_clear(error);
  return status;
}

dml_status dml_repo_schema(dml_repo *repo, uint32_t *out, dml_error *error) {
  if (repo == NULL || out == NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid schema arguments");
  }
  *out = repo->schema;
  return DML_OK;
}

dml_status dml_txn_begin(dml_repo *repo, dml_txn_mode mode, dml_txn **out,
                         dml_error *error) {
  dml_txn *txn;
  int code;
  if (repo == NULL || out == NULL || *out != NULL ||
      (mode != DML_TXN_READ && mode != DML_TXN_WRITE)) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid transaction arguments");
  }
  *out = NULL;
  if (repo->readonly && mode == DML_TXN_WRITE) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "repository is read-only");
  }
  txn = calloc(1, sizeof(*txn));
  if (txn == NULL) {
    return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "allocating transaction handle");
  }
  code = mdb_txn_begin(repo->env, NULL, mode == DML_TXN_READ ? MDB_RDONLY : 0,
                       &txn->native);
  if (code != MDB_SUCCESS) {
    free(txn);
    return storage_error(error, code, "beginning transaction");
  }
  txn->repo = repo;
  txn->mode = mode;
  repo->active_txns++;
  *out = txn;
  return DML_OK;
}

static const char *const object_prefixes[] = {
  "objects/datums/", "objects/nodes/", "objects/dags/", "objects/trees/", "objects/commits/"
};
static const char head_prefix[] = "refs/heads/";
static const char tag_prefix[] = "refs/tags/";
static const char index_prefix[] = "refs/index/";
/* Values 0/1 preserve the existing head/tag choice for typed tracking refs. */
typedef enum { LOCAL_HEAD, LOCAL_TAG, LOCAL_INDEX } local_ref_kind;
static const char *local_ref_prefix(local_ref_kind kind) {
  return kind == LOCAL_INDEX ? index_prefix : kind == LOCAL_TAG ? tag_prefix : head_prefix;
}
static const char tracking_prefix[] = "refs/remotes/";
static const char remote_prefix[] = "meta/remotes/";
#define REMOTE_KEY_MAX (sizeof(remote_prefix) - 1 + DML_NAME_MAX_SIZE)
#define REMOTE_VALUE_MAX (8 + DML_NAME_MAX_SIZE + DML_REMOTE_TARGET_MAX_SIZE)
static const char push_receipt_prefix[] = "meta/push-receipts/";
#define REF_KEY_MAX (sizeof(tracking_prefix) - 1 + 2 * DML_NAME_MAX_SIZE + 1 + 6)
#define PUSH_RECEIPT_KEY_MAX (sizeof(push_receipt_prefix) - 1 + DML_NAME_MAX_SIZE)

/* DMLP v5: exact intent flags plus caller-supplied UTC epoch seconds. */
static const uint8_t push_receipt_header[] = {'D', 'M', 'L', 'P', 5};
enum {
  PUSH_RECEIPT_FLAGS = sizeof(push_receipt_header),
  PUSH_RECEIPT_CREATED = PUSH_RECEIPT_FLAGS + 1,
  PUSH_RECEIPT_EXPECTED = PUSH_RECEIPT_CREATED + 8,
  PUSH_RECEIPT_ROOT = PUSH_RECEIPT_EXPECTED + DML_OBJECT_ID_SIZE,
  PUSH_RECEIPT_HASH = PUSH_RECEIPT_ROOT + DML_OBJECT_ID_SIZE,
  PUSH_RECEIPT_HEAD = PUSH_RECEIPT_HASH + DML_SHA256_SIZE,
  PUSH_RECEIPT_VALUE_MAX = PUSH_RECEIPT_HEAD + DML_NAME_MAX_SIZE,
};

dml_status dml_validate_remote_target(dml_bytes target, dml_error *error) {
  if (target.data == NULL || target.len == 0 || target.len > DML_REMOTE_TARGET_MAX_SIZE ||
      memchr(target.data, '\0', target.len) != NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "remote target must be nonempty NUL-free UTF-8 of at most 4096 bytes");
  }
  size_t offset = 0;
  while (offset < target.len) {
    utf8proc_int32_t codepoint;
    utf8proc_ssize_t width = utf8proc_iterate(target.data + offset,
      (utf8proc_ssize_t)(target.len - offset), &codepoint);
    if (width <= 0) return dml_set_error(error, DML_INVALID_UTF8, 0, "remote target is not valid UTF-8");
    offset += (size_t)width;
  }
  return DML_OK;
}

static bool decode_remote_value(const MDB_val *value, dml_bytes *backend, dml_bytes *target) {
  const uint8_t *data = value->mv_data;
  if (value->mv_size < 8 || memcmp(data, "DMLR", 4) != 0 || data[4] != 1) return false;
  size_t backend_len = data[5];
  size_t target_len = dml_read_u16_le(data + 6);
  if (value->mv_size != 8 + backend_len + target_len) return false;
  *backend = (dml_bytes){data + 8, backend_len};
  *target = (dml_bytes){data + 8 + backend_len, target_len};
  return dml_name_validate(*backend, NULL) == DML_OK && dml_validate_remote_target(*target, NULL) == DML_OK;
}

static MDB_val remote_key(dml_bytes name, uint8_t key[REMOTE_KEY_MAX]) {
  const size_t prefix_len = sizeof(remote_prefix) - 1;
  memcpy(key, remote_prefix, prefix_len);
  memcpy(key + prefix_len, name.data, name.len);
  return (MDB_val){prefix_len + name.len, key};
}

static dml_status read_remote(dml_txn *txn, MDB_val *key, dml_bytes *backend,
                              dml_bytes *target, dml_error *error) {
  MDB_val value;
  int code = mdb_get(txn->native, txn->repo->dbi, key, &value);
  if (code == MDB_NOTFOUND) return dml_set_error(error, DML_NOT_FOUND, code, "remote was not found");
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading remote");
  if (!decode_remote_value(&value, backend, target)) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed remote definition");
  }
  return DML_OK;
}

/* Presence alone blocks reuse, including malformed suffixes and target values. */
static dml_status require_empty_tracking_namespace(dml_txn *txn, dml_bytes name, dml_error *error) {
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading remote database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported remote database flags");
  uint8_t prefix[sizeof(tracking_prefix) - 1 + DML_NAME_MAX_SIZE + 1];
  size_t prefix_len = sizeof(tracking_prefix) - 1;
  memcpy(prefix, tracking_prefix, prefix_len);
  memcpy(prefix + prefix_len, name.data, name.len);
  prefix_len += name.len;
  prefix[prefix_len++] = '/';
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening remote tracking guard cursor");
  MDB_val key = {prefix_len, prefix}, value;
  code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE);
  bool exists = code == MDB_SUCCESS && key.mv_size >= prefix_len &&
                memcmp(key.mv_data, prefix, prefix_len) == 0;
  mdb_cursor_close(cursor);
  if (code != MDB_SUCCESS && code != MDB_NOTFOUND) return storage_error(error, code, "checking remote tracking namespace");
  return exists ? dml_set_error(error, DML_INVALID_STATE, 0, "remote tracking namespace is not empty") : DML_OK;
}

dml_status dml_txn_remote_create(dml_txn *txn, dml_bytes name, dml_bytes backend,
                                  dml_bytes target, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  dml_status status = dml_name_validate(name, error);
  if (status == DML_OK) status = dml_name_validate(backend, error);
  if (status == DML_OK) status = dml_validate_remote_target(target, error);
  uint8_t key_data[REMOTE_KEY_MAX];
  MDB_val key;
  if (status == DML_OK) {
    key = remote_key(name, key_data);
    dml_bytes old_backend, old_target;
    status = read_remote(txn, &key, &old_backend, &old_target, error);
    if (status == DML_OK) status = dml_set_error(error, DML_INVALID_STATE, 0, "remote already exists");
    else if (status == DML_NOT_FOUND) status = require_empty_tracking_namespace(txn, name, error);
  }
  if (status == DML_OK) {
    uint8_t value_data[REMOTE_VALUE_MAX];
    memcpy(value_data, "DMLR", 4);
    value_data[4] = 1;
    value_data[5] = (uint8_t)backend.len;
    value_data[6] = (uint8_t)target.len;
    value_data[7] = (uint8_t)(target.len >> 8);
    memcpy(value_data + 8, backend.data, backend.len);
    memcpy(value_data + 8 + backend.len, target.data, target.len);
    MDB_val value = {8 + backend.len + target.len, value_data};
    int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, MDB_NOOVERWRITE);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "creating remote");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

dml_status dml_txn_remote_get(dml_txn *txn, dml_bytes name, dml_buffer *backend,
                               dml_buffer *target, dml_error *error) {
  if (txn == NULL || backend == NULL || target == NULL || backend == target ||
      backend->data != NULL || backend->len != 0 || target->data != NULL || target->len != 0) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "remote get requires two distinct empty output buffers");
  }
  dml_status status = dml_name_validate(name, error);
  if (status != DML_OK) return status;
  uint8_t key_data[REMOTE_KEY_MAX];
  MDB_val key = remote_key(name, key_data);
  dml_bytes backend_view, target_view;
  status = read_remote(txn, &key, &backend_view, &target_view, error);
  if (status != DML_OK) return status;
  uint8_t *backend_copy = malloc(backend_view.len);
  uint8_t *target_copy = malloc(target_view.len);
  if (backend_copy == NULL || target_copy == NULL) {
    free(backend_copy);
    free(target_copy);
    return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "copying remote definition");
  }
  memcpy(backend_copy, backend_view.data, backend_view.len);
  memcpy(target_copy, target_view.data, target_view.len);
  *backend = (dml_buffer){backend_copy, backend_view.len};
  *target = (dml_buffer){target_copy, target_view.len};
  dml_error_clear(error);
  return DML_OK;
}

dml_status dml_txn_remote_list(dml_txn *txn, dml_remote_visitor visitor, void *context,
                                dml_error *error) {
  if (txn == NULL || visitor == NULL) return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid remote list arguments");
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading remote database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported remote database flags");
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening remote list cursor");
  const size_t prefix_len = sizeof(remote_prefix) - 1;
  MDB_val key = {prefix_len, (void *)remote_prefix}, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    if (key.mv_size < prefix_len || memcmp(key.mv_data, remote_prefix, prefix_len) != 0) break;
    dml_bytes name = {(const uint8_t *)key.mv_data + prefix_len, key.mv_size - prefix_len};
    dml_bytes backend, target;
    if (dml_name_validate(name, NULL) != DML_OK || !decode_remote_value(&value, &backend, &target)) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed remote key or definition");
      break;
    }
    status = visitor(context, name, backend, target, error);
    if (status != DML_OK) break;
  }
  mdb_cursor_close(cursor);
  if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND) return storage_error(error, code, "listing remotes");
  return status;
}

dml_status dml_txn_remote_delete_expected(dml_txn *txn, dml_bytes name,
                                           dml_bytes expected_backend, dml_bytes expected_target,
                                           dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  dml_status status = dml_name_validate(name, error);
  if (status == DML_OK) status = dml_name_validate(expected_backend, error);
  if (status == DML_OK) status = dml_validate_remote_target(expected_target, error);
  uint8_t key_data[REMOTE_KEY_MAX];
  MDB_val key;
  if (status == DML_OK) {
    key = remote_key(name, key_data);
    dml_bytes backend, target;
    status = read_remote(txn, &key, &backend, &target, error);
    if (status == DML_OK && (backend.len != expected_backend.len || target.len != expected_target.len ||
        memcmp(backend.data, expected_backend.data, backend.len) != 0 ||
        memcmp(target.data, expected_target.data, target.len) != 0)) {
      status = dml_set_error(error, DML_INVALID_STATE, 0, "remote differs from expected definition");
    }
  }
  if (status == DML_OK) status = require_empty_tracking_namespace(txn, name, error);
  if (status == DML_OK) {
    int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "deleting remote");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

static MDB_val push_receipt_key(dml_bytes id, uint8_t key[PUSH_RECEIPT_KEY_MAX]) {
  const size_t prefix_len = sizeof(push_receipt_prefix) - 1;
  memcpy(key, push_receipt_prefix, prefix_len);
  memcpy(key + prefix_len, id.data, id.len);
  return (MDB_val){prefix_len + id.len, key};
}

static MDB_val push_receipt_value(const dml_push_intent *intent, uint8_t value[PUSH_RECEIPT_VALUE_MAX]) {
  memcpy(value, push_receipt_header, sizeof(push_receipt_header));
  value[PUSH_RECEIPT_FLAGS] = (intent->expected != NULL ? 1 : 0) |
    (intent->tag ? 2 : 0) | (intent->force ? 4 : 0);
  dml_write_u64_le(value + PUSH_RECEIPT_CREATED, intent->created_at);
  if (intent->expected != NULL) memcpy(value + PUSH_RECEIPT_EXPECTED, intent->expected->bytes, DML_OBJECT_ID_SIZE);
  else memset(value + PUSH_RECEIPT_EXPECTED, 0, DML_OBJECT_ID_SIZE);
  memcpy(value + PUSH_RECEIPT_ROOT, intent->root->bytes, DML_OBJECT_ID_SIZE);
  memcpy(value + PUSH_RECEIPT_HASH, intent->bundle_hash, DML_SHA256_SIZE);
  memcpy(value + PUSH_RECEIPT_HEAD, intent->head.data, intent->head.len);
  return (MDB_val){PUSH_RECEIPT_HEAD + intent->head.len, value};
}

static bool valid_push_receipt(const MDB_val *value) {
  const uint8_t *bytes = value->mv_data;
  static const uint8_t absent[DML_OBJECT_ID_SIZE] = {0};
  if (value->mv_size == 80 && memcmp(bytes, "DMLP\6\0", 6) == 0)
    return dml_read_u16_le(bytes + 14) >= 1 && dml_read_u16_le(bytes + 14) <= 256;
  return value->mv_size > PUSH_RECEIPT_HEAD && value->mv_size <= PUSH_RECEIPT_VALUE_MAX &&
         memcmp(bytes, push_receipt_header, sizeof(push_receipt_header)) == 0 &&
         (bytes[PUSH_RECEIPT_FLAGS] & ~7u) == 0 &&
         ((bytes[PUSH_RECEIPT_FLAGS] & 2u) == 0 || bytes[PUSH_RECEIPT_FLAGS] == 2) &&
         ((bytes[PUSH_RECEIPT_FLAGS] & 4u) == 0 || (bytes[PUSH_RECEIPT_FLAGS] & 1u) != 0) &&
         ((bytes[PUSH_RECEIPT_FLAGS] & 1u) != 0 ||
           memcmp(bytes + PUSH_RECEIPT_EXPECTED, absent, sizeof(absent)) == 0) &&
         dml_name_validate((dml_bytes){bytes + PUSH_RECEIPT_HEAD, value->mv_size - PUSH_RECEIPT_HEAD}, NULL) == DML_OK;
}

static dml_status read_push_receipt(dml_txn *txn, MDB_val *key, MDB_val *value, dml_error *error) {
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading receipt database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported receipt database flags");
  code = mdb_get(txn->native, txn->repo->dbi, key, value);
  if (code == MDB_NOTFOUND) return dml_set_error(error, DML_NOT_FOUND, code, "push receipt was not found");
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading push receipt");
  if (!valid_push_receipt(value)) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed push receipt");
  return DML_OK;
}

dml_status dml_txn_push_receipt_get(dml_txn *txn, dml_bytes id, dml_buffer *receipt, dml_error *error) {
  if (txn == NULL || receipt == NULL || receipt->data != NULL || receipt->len != 0) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "receipt get requires an empty output buffer");
  }
  dml_status status = dml_name_validate(id, error);
  if (status != DML_OK) return status;
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX];
  MDB_val key = push_receipt_key(id, key_data), value;
  status = read_push_receipt(txn, &key, &value, error);
  if (status != DML_OK) return status;
  uint8_t *copy = malloc(value.mv_size);
  if (copy == NULL) return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "copying push receipt");
  memcpy(copy, value.mv_data, value.mv_size);
  *receipt = (dml_buffer){copy, value.mv_size};
  dml_error_clear(error);
  return DML_OK;
}

dml_status dml_txn_push_receipt_list(dml_txn *txn, dml_push_receipt_visitor visitor,
                                      void *context, dml_error *error) {
  if (txn == NULL || visitor == NULL) return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid receipt list arguments");
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading receipt database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported receipt database flags");
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening receipt list cursor");
  const size_t prefix_len = sizeof(push_receipt_prefix) - 1;
  MDB_val key = {prefix_len, (void *)push_receipt_prefix}, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    if (key.mv_size < prefix_len || memcmp(key.mv_data, push_receipt_prefix, prefix_len) != 0) break;
    dml_bytes id = {(const uint8_t *)key.mv_data + prefix_len, key.mv_size - prefix_len};
    if (dml_name_validate(id, NULL) != DML_OK || !valid_push_receipt(&value)) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed push receipt key or value");
      break;
    }
    status = visitor(context, id, (dml_bytes){value.mv_data, value.mv_size}, error);
    if (status != DML_OK) break;
  }
  mdb_cursor_close(cursor);
  if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND) return storage_error(error, code, "listing push receipts");
  if (status == DML_OK) dml_error_clear(error);
  return status;
}

dml_status dml_txn_push_receipt_delete_expected(dml_txn *txn, dml_bytes id,
                                                 dml_bytes expected, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  dml_status status = dml_name_validate(id, error);
  MDB_val guard = {expected.len, (void *)expected.data};
  if (status == DML_OK && (expected.data == NULL || !valid_push_receipt(&guard))) {
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "expected receipt must be valid DMLP v5 or v6 bytes");
  }
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX];
  MDB_val key, value;
  if (status == DML_OK) {
    key = push_receipt_key(id, key_data);
    status = read_push_receipt(txn, &key, &value, error);
  }
  if (status == DML_OK && (value.mv_size != expected.len || memcmp(value.mv_data, expected.data, expected.len) != 0)) {
    status = dml_set_error(error, DML_INVALID_STATE, 0, "push receipt differs from expected bytes");
  }
  if (status == DML_OK) {
    int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "deleting push receipt");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

dml_status dml_txn_push_receipt_prune_older_than(dml_txn *txn, uint64_t cutoff,
                                                size_t *removed, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  dml_status status = DML_OK;
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (removed == NULL) status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "prune requires removed output");
  else if (code != MDB_SUCCESS) status = storage_error(error, code, "reading receipt database flags");
  else if (flags != 0) status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported receipt database flags");
  MDB_cursor *cursor = NULL;
  if (status == DML_OK) {
    code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "opening receipt pruning cursor");
  }
  size_t count = 0;
  const size_t prefix_len = sizeof(push_receipt_prefix) - 1;
  MDB_val key = {prefix_len, (void *)push_receipt_prefix}, value;
  if (status == DML_OK) {
    for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
         code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
      if (key.mv_size < prefix_len || memcmp(key.mv_data, push_receipt_prefix, prefix_len) != 0) break;
      dml_bytes id = {(const uint8_t *)key.mv_data + prefix_len, key.mv_size - prefix_len};
      if (dml_name_validate(id, NULL) != DML_OK || !valid_push_receipt(&value)) {
        status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed push receipt key or value");
        break;
      }
      if (dml_read_u64_le((const uint8_t *)value.mv_data + PUSH_RECEIPT_CREATED) <= cutoff) {
        code = mdb_cursor_del(cursor, 0);
        if (code != MDB_SUCCESS) { status = storage_error(error, code, "pruning push receipt"); break; }
        ++count;
      }
    }
    if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND)
      status = storage_error(error, code, "scanning push receipts");
  }
  if (cursor != NULL) mdb_cursor_close(cursor);
  if (status != DML_OK) txn->poisoned = 1;
  else { *removed = count; dml_error_clear(error); }
  return status;
}

dml_status dml_txn_match_push_receipt(dml_txn *txn, dml_bytes id, const dml_push_intent *intent,
                                      bool *matches, dml_error *error) {
  *matches = false;
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX], value_data[PUSH_RECEIPT_VALUE_MAX];
  MDB_val key = push_receipt_key(id, key_data), actual;
  int code = mdb_get(txn->native, txn->repo->dbi, &key, &actual);
  if (code == MDB_NOTFOUND) return DML_OK;
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading push receipt");
  if (!valid_push_receipt(&actual)) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "malformed push receipt");
  }
  MDB_val wanted = push_receipt_value(intent, value_data);
  /* Creation time is receipt evidence, not part of publication intent. */
  if (actual.mv_size != wanted.mv_size ||
      memcmp(actual.mv_data, wanted.mv_data, PUSH_RECEIPT_CREATED) != 0 ||
      memcmp((const uint8_t *)actual.mv_data + PUSH_RECEIPT_EXPECTED,
             (const uint8_t *)wanted.mv_data + PUSH_RECEIPT_EXPECTED,
             actual.mv_size - PUSH_RECEIPT_EXPECTED) != 0) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "push operation ID is already bound to another intent");
  }
  *matches = true;
  return DML_OK;
}

dml_status dml_txn_create_push_receipt(dml_txn *txn, dml_bytes id, const dml_push_intent *intent,
                                       dml_error *error) {
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX], value_data[PUSH_RECEIPT_VALUE_MAX];
  MDB_val key = push_receipt_key(id, key_data), value = push_receipt_value(intent, value_data);
  int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, MDB_NOOVERWRITE);
  return code == MDB_SUCCESS ? DML_OK : storage_error(error, code, "creating push receipt");
}

static MDB_val batch_push_receipt_value(const dml_batch_push_intent *intent, uint8_t value[80]) {
  memcpy(value, "DMLP\6\0", 6);
  dml_write_u64_le(value + 6, intent->created_at);
  dml_write_u16_le(value + 14, intent->count);
  memcpy(value + 16, intent->descriptors_hash, DML_SHA256_SIZE);
  memcpy(value + 48, intent->stream_hash, DML_SHA256_SIZE);
  return (MDB_val){80, value};
}
dml_status dml_txn_match_batch_push_receipt(dml_txn *txn, dml_bytes id,
    const dml_batch_push_intent *intent, bool *matches, dml_error *error) {
  *matches = false;
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX], value_data[80];
  MDB_val key = push_receipt_key(id, key_data), actual;
  dml_status status = read_push_receipt(txn, &key, &actual, error);
  if (status == DML_NOT_FOUND) { dml_error_clear(error); return DML_OK; }
  if (status != DML_OK) return status;
  MDB_val wanted = batch_push_receipt_value(intent, value_data);
  if (actual.mv_size != wanted.mv_size || memcmp(actual.mv_data, wanted.mv_data, 6) != 0 ||
      memcmp((const uint8_t *)actual.mv_data + 14, value_data + 14, 66) != 0)
    return dml_set_error(error, DML_INVALID_STATE, 0, "push operation ID is already bound to another intent");
  *matches = true;
  return DML_OK;
}
dml_status dml_txn_create_batch_push_receipt(dml_txn *txn, dml_bytes id,
    const dml_batch_push_intent *intent, dml_error *error) {
  uint8_t key_data[PUSH_RECEIPT_KEY_MAX], value_data[80];
  MDB_val key = push_receipt_key(id, key_data), value = batch_push_receipt_value(intent, value_data);
  int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, MDB_NOOVERWRITE);
  return code == MDB_SUCCESS ? DML_OK : storage_error(error, code, "creating batch push receipt");
}

static size_t object_key(dml_record_type type, const dml_object_id *id, char key[48]) {
  const char *prefix = object_prefixes[type - DML_REC_DATUM];
  size_t prefix_len = strlen(prefix);
  char hex[DML_OBJECT_ID_HEX_SIZE + 1];
  (void)dml_object_id_format(id, hex, NULL);
  memcpy(key, prefix, prefix_len);
  memcpy(key + prefix_len, hex, 32);
  return prefix_len + 32;
}

static bool strip_prefix(dml_bytes *key, const char *prefix, size_t len) {
  if (key->len < len || memcmp(key->data, prefix, len) != 0) return false;
  key->data += len;
  key->len -= len;
  return true;
}

static bool parse_tracking_suffix(dml_bytes key, dml_bytes *remote, bool *tag, dml_bytes *name) {
  if (key.len == 0) return false;
  const uint8_t *split = memchr(key.data, '/', key.len);
  if (split == NULL) return false;
  *remote = (dml_bytes){key.data, (size_t)(split - key.data)};
  dml_bytes suffix = {split + 1, key.len - remote->len - 1};
  if (strip_prefix(&suffix, "heads/", 6)) *tag = false;
  else if (strip_prefix(&suffix, "tags/", 5)) *tag = true;
  else return false;
  *name = suffix;
  return dml_name_validate(*remote, NULL) == DML_OK && dml_name_validate(*name, NULL) == DML_OK;
}

static bool valid_tracking_suffix(dml_bytes key) {
  dml_bytes remote, name; bool tag;
  return parse_tracking_suffix(key, &remote, &tag, &name);
}

static bool canonical_object_suffix(dml_bytes suffix) {
  if (suffix.len != DML_OBJECT_ID_HEX_SIZE) return false;
  for (size_t i = 0; i < suffix.len; i++) {
    if (!((suffix.data[i] >= '0' && suffix.data[i] <= '9') ||
          (suffix.data[i] >= 'a' && suffix.data[i] <= 'f'))) return false;
  }
  return true;
}

static size_t *stats_family(dml_repo_stats *stats, dml_bytes key) {
  if (key.len == sizeof(schema_key) - 1 && memcmp(key.data, schema_key, key.len) == 0)
    return &stats->schema;
  dml_bytes suffix = key;
  if (strip_prefix(&suffix, head_prefix, sizeof(head_prefix) - 1))
    return dml_name_validate(suffix, NULL) == DML_OK ? &stats->heads : &stats->unknown_malformed;
  suffix = key;
  if (strip_prefix(&suffix, tag_prefix, sizeof(tag_prefix) - 1))
    return dml_name_validate(suffix, NULL) == DML_OK ? &stats->tags : &stats->unknown_malformed;
  suffix = key;
  if (strip_prefix(&suffix, index_prefix, sizeof(index_prefix) - 1))
    return dml_name_validate(suffix, NULL) == DML_OK ? &stats->index : &stats->unknown_malformed;
  suffix = key;
  if (strip_prefix(&suffix, tracking_prefix, sizeof(tracking_prefix) - 1))
    return valid_tracking_suffix(suffix) ? &stats->tracking : &stats->unknown_malformed;
  suffix = key;
  if (strip_prefix(&suffix, remote_prefix, sizeof(remote_prefix) - 1))
    return dml_name_validate(suffix, NULL) == DML_OK ? &stats->named_remotes : &stats->unknown_malformed;
  suffix = key;
  if (strip_prefix(&suffix, push_receipt_prefix, sizeof(push_receipt_prefix) - 1))
    return dml_name_validate(suffix, NULL) == DML_OK ? &stats->push_receipts : &stats->unknown_malformed;
  size_t *families[] = {&stats->datums, &stats->nodes, &stats->dags, &stats->trees, &stats->commits};
  for (size_t i = 0; i < sizeof(families) / sizeof(*families); i++) {
    suffix = key;
    if (strip_prefix(&suffix, object_prefixes[i], strlen(object_prefixes[i])))
      return canonical_object_suffix(suffix) ? families[i] : &stats->unknown_malformed;
  }
  return &stats->unknown_malformed;
}

dml_status dml_txn_stats(dml_txn *txn, dml_repo_stats *out, dml_error *error) {
  if (txn == NULL || out == NULL)
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "statistics require transaction and output");
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading statistics database flags");
  if (flags != 0)
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported statistics database flags");
  MDB_stat tree;
  MDB_envinfo env;
  code = mdb_stat(txn->native, txn->repo->dbi, &tree);
  if (code == MDB_SUCCESS) code = mdb_env_info(txn->repo->env, &env);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading repository statistics");
  dml_repo_stats stats = {
    .map_size = env.me_mapsize, .page_size = tree.ms_psize, .depth = tree.ms_depth,
    .branch_pages = tree.ms_branch_pages, .leaf_pages = tree.ms_leaf_pages,
    .overflow_pages = tree.ms_overflow_pages, .entries = tree.ms_entries,
    .snapshot_txn_id = mdb_txn_id(txn->native), .last_page_number = env.me_last_pgno,
    .last_txn_id = env.me_last_txnid, .max_readers = env.me_maxreaders, .num_readers = env.me_numreaders,
  };
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening statistics cursor");
  MDB_val key, value;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_FIRST); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    ++*stats_family(&stats, (dml_bytes){key.mv_data, key.mv_size});
  }
  mdb_cursor_close(cursor);
  if (code != MDB_NOTFOUND) return storage_error(error, code, "scanning statistics keys");
  *out = stats;
  dml_error_clear(error);
  return DML_OK;
}

static dml_record_type classify_entry_key(dml_bytes *key, bool *valid_ref_name) {
  if (key->len == sizeof(schema_key) - 1 && memcmp(key->data, schema_key, key->len) == 0) {
    return DML_REC_META;
  }
  if (strip_prefix(key, head_prefix, sizeof(head_prefix) - 1)) {
    *valid_ref_name = dml_name_validate(*key, NULL) == DML_OK;
    return DML_REC_REF;
  }
  if (strip_prefix(key, tag_prefix, sizeof(tag_prefix) - 1)) {
    *valid_ref_name = dml_name_validate(*key, NULL) == DML_OK;
    return DML_REC_REF;
  }
  if (strip_prefix(key, index_prefix, sizeof(index_prefix) - 1)) {
    *valid_ref_name = dml_name_validate(*key, NULL) == DML_OK;
    return DML_REC_REF;
  }
  if (strip_prefix(key, tracking_prefix, sizeof(tracking_prefix) - 1)) {
    *valid_ref_name = valid_tracking_suffix(*key);
    return DML_REC_REF;
  }
  for (dml_record_type type = DML_REC_DATUM; type <= DML_REC_COMMIT; type++) {
    const char *prefix = object_prefixes[type - DML_REC_DATUM];
    if (strip_prefix(key, prefix, strlen(prefix))) return type;
  }
  return 0;
}

dml_status dml_txn_scan_entries(dml_txn *txn, dml_txn_mode mode, dml_entry_visitor visitor,
                                 void *context, dml_error *error) {
  if (txn->mode != mode) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction mode does not permit this repository scan");
  }
  MDB_cursor *cursor;
  int code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening integrity scan cursor");
  MDB_val key, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_FIRST); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    dml_bytes suffix = {key.mv_data, key.mv_size};
    /* Valid receipts carry no graph references; corrupt metadata is damage. */
    if (strip_prefix(&suffix, push_receipt_prefix, sizeof(push_receipt_prefix) - 1) &&
        dml_name_validate(suffix, NULL) == DML_OK && valid_push_receipt(&value)) continue;
    suffix = (dml_bytes){key.mv_data, key.mv_size};
    dml_bytes remote_backend, remote_target;
    if (strip_prefix(&suffix, remote_prefix, sizeof(remote_prefix) - 1) &&
        dml_name_validate(suffix, NULL) == DML_OK &&
        decode_remote_value(&value, &remote_backend, &remote_target)) continue;
    suffix = (dml_bytes){key.mv_data, key.mv_size};
    bool valid_ref_name = false;
    dml_record_type type = classify_entry_key(&suffix, &valid_ref_name);
    status = visitor(context, type, suffix, (dml_bytes){value.mv_data, value.mv_size},
                     valid_ref_name, error);
    if (status != DML_OK) break;
  }
  mdb_cursor_close(cursor);
  if (status != DML_OK || code == MDB_NOTFOUND) return status;
  return storage_error(error, code, "scanning repository integrity entries");
}

dml_status dml_txn_delete_scanned_object(dml_txn *txn, dml_record_type type,
                                          const dml_object_id *id, dml_error *error) {
  char key_bytes[48];
  MDB_val key = {object_key(type, id, key_bytes), key_bytes};
  int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
  if (code != MDB_SUCCESS) return storage_error(error, code, "deleting unreachable object");
  return DML_OK;
}

dml_status dml_txn_collect_garbage(dml_txn *txn, size_t *removed, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  dml_status status;
  unsigned int flags;
  int code;
  if (removed == NULL) {
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "collection count output is null");
  } else if ((code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags)) != MDB_SUCCESS) {
    status = storage_error(error, code, "reading repository database flags");
  } else if (flags != 0) {
    /* The index and the sweep require a single value per canonical key. */
    status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported repository database flags");
  } else {
    status = dml_txn_sweep_unreachable(txn, removed, error);
  }
  if (status != DML_OK) txn->poisoned = 1;
  return status;
}

static dml_status lookup_bounded_object(dml_txn *txn, dml_record_type expected,
                                        const dml_object_id *id, size_t max_size,
                                        MDB_val *value, dml_error *error) {
  char key_bytes[48];
  MDB_val key = {object_key(expected, id, key_bytes), key_bytes};
  uint16_t type;
  dml_object_id actual;
  int code;
  dml_status status;
  code = mdb_get(txn->native, txn->repo->dbi, &key, value);
  if (code == MDB_NOTFOUND) {
    return dml_set_error(error, DML_NOT_FOUND, code, "immutable object was not found");
  }
  if (code != MDB_SUCCESS) {
    return storage_error(error, code, "reading immutable object");
  }
  if (value->mv_size > max_size) {
    return dml_set_error(error, DML_INVALID_BOUNDS, 0, "object exceeds transfer record size limit");
  }
  status = dml_validate_envelope(value->mv_data, value->mv_size, &type, error);
  if (status != DML_OK) {
    return status;
  }
  if (type == DML_REC_TOMBSTONE) {
    const uint8_t *bytes = value->mv_data;
    if (value->mv_size < 36 || dml_read_u64_le(bytes + 24) != 36 ||
        dml_read_u32_le(bytes + 32) != value->mv_size - 36) {
      return dml_set_error(error, DML_INVALID_BOUNDS, 0,
                           "record_type=tombstone;detail=message_bounds");
    }
    return dml_set_error(error, DML_INVALID_PAYLOAD, 0,
                         "record_type=tombstone;detail=excised");
  }
  if (type != expected) {
    return dml_set_error(error, DML_INVALID_KIND, 0,
                         expected == DML_REC_DATUM
                           ? "record_type=datum;detail=composite_ref_not_datum"
                           : "stored object does not have the expected type");
  }
  status = dml_object_id_compute(value->mv_data, value->mv_size, &actual, error);
  if (status != DML_OK) {
    return status;
  }
  if (memcmp(actual.bytes, id->bytes, DML_OBJECT_ID_SIZE) != 0) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0,
                         "stored object id does not match its key");
  }
  return DML_OK;
}

static dml_status lookup_object(dml_txn *txn, dml_record_type expected, const dml_object_id *id,
                                MDB_val *value, dml_error *error) {
  return lookup_bounded_object(txn, expected, id, SIZE_MAX, value, error);
}

bool dml_txn_is_read(const dml_txn *txn) {
  return txn != NULL && txn->mode == DML_TXN_READ;
}

dml_status dml_repo_transfer_ready(dml_repo *repo, dml_error *error) {
  if (repo == NULL) return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "repository is null");
  if (repo->active_txns != 0) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transfer requires no active transactions");
  }
  return DML_OK;
}

/* Implemented beside the pinned engine, not an installed/public LMDB API. */
extern int dml_mdb_txn_spill(MDB_txn *txn, MDB_dbi dbi);
dml_status dml_txn_spill_transfer(dml_txn *txn, dml_error *error) {
  int code = dml_mdb_txn_spill(txn->native, txn->repo->dbi);
  if (code == MDB_SUCCESS) return DML_OK;
  txn->poisoned = 1;
  return storage_error(error, code, "spilling unpublished transfer pages");
}

dml_status dml_txn_borrow_object(dml_txn *txn, dml_record_type type, const dml_object_id *id,
                                 size_t max_size, dml_bytes *out, dml_error *error) {
  MDB_val value;
  dml_status status = lookup_bounded_object(txn, type, id, max_size, &value, error);
  if (status == DML_OK) *out = (dml_bytes){value.mv_data, value.mv_size};
  return status;
}

static dml_status validate_object_references(dml_txn *txn, dml_record_type type,
                                             const uint8_t *data, dml_error *error) {
  dml_object_refs refs;
  dml_record_type target_type;
  dml_object_id id;
  dml_object_refs_init(&refs, data, type);
  while (dml_object_refs_next(&refs, &target_type, &id)) {
    MDB_val ignored;
    dml_status status = lookup_object(txn, target_type, &id, &ignored, error);
    if (status == DML_NOT_FOUND && type == DML_REC_DATUM) {
      return dml_set_error(error, DML_INVALID_KIND, 0,
                           "record_type=datum;detail=composite_ref_not_datum");
    }
    if (status != DML_OK) return status;
    if (type == DML_REC_NODE && dml_read_u32_le(data + 20) == DML_NODE_ERROR &&
        dml_read_u32_le((const uint8_t *)ignored.mv_data + 20) != DML_DATUM_ERROR) {
      return dml_set_error(error, DML_INVALID_KIND, 0,
                           "record_type=node;detail=error_target_not_error_datum");
    }
  }
  return DML_OK;
}

dml_status dml_txn_require_stored_object(dml_txn *txn, dml_record_type type,
                                         const dml_object_id *id, dml_bytes record,
                                         dml_error *error) {
  char key_bytes[48];
  MDB_val key = {object_key(type, id, key_bytes), key_bytes};
  MDB_val value;
  int code = mdb_get(txn->native, txn->repo->dbi, &key, &value);
  if (code == MDB_NOTFOUND) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, code, "current ref closure is missing an object");
  }
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading current ref closure");
  if (value.mv_size != record.len || memcmp(value.mv_data, record.data, record.len) != 0) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "current ref closure does not match bundle bytes");
  }
  return DML_OK;
}

dml_status dml_txn_store_validated_object(dml_txn *txn, dml_record_type type,
                                          const dml_object_id *id, dml_bytes record,
                                          dml_error *error) {
  char key_bytes[48];
  MDB_val key = {object_key(type, id, key_bytes), key_bytes};
  MDB_val value = {record.len, (void *)record.data};
  int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, MDB_NOOVERWRITE);
  if (code == MDB_KEYEXIST) {
    MDB_val existing;
    dml_status status = lookup_object(txn, type, id, &existing, error);
    if (status == DML_OK &&
        (existing.mv_size != record.len || memcmp(existing.mv_data, record.data, record.len) != 0)) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0,
                             "object id collision or stored corruption");
    }
    if (status != DML_OK) txn->poisoned = 1;
    return status;
  }
  if (code != MDB_SUCCESS) {
    txn->poisoned = 1;
    return storage_error(error, code, "storing immutable object");
  }
  return DML_OK;
}

static dml_status put_object(dml_txn *txn, dml_record_type type,
                             const uint8_t *data, size_t len,
                             dml_object_id *out, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  if (out == NULL) {
    txn->poisoned = 1;
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "object id output is null");
  }
  dml_status status = dml_object_id_compute(data, len, out, error);
  if (status == DML_OK && dml_read_u16_le(data + 6) != type) {
    status = dml_set_error(error, DML_INVALID_KIND, 0, "object does not have the expected type");
  }
  if (status == DML_OK) status = validate_object_references(txn, type, data, error);
  if (status != DML_OK) {
    txn->poisoned = 1;
    return status;
  }
  return dml_txn_store_validated_object(txn, type, out, (dml_bytes){data, len}, error);
}

static dml_status get_object(dml_txn *txn, dml_record_type type, const dml_object_id *id,
                              dml_buffer *out, dml_error *error) {
  MDB_val value;
  dml_status status;
  if (txn == NULL || id == NULL || out == NULL || out->data != NULL || out->len != 0) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid object get arguments");
  }
  out->data = NULL;
  out->len = 0;
  status = lookup_object(txn, type, id, &value, error);
  if (status == DML_OK) {
    status = validate_object_references(txn, type, value.mv_data, error);
  }
  if (status != DML_OK) return status;
  out->data = malloc(value.mv_size);
  if (out->data == NULL) {
    return dml_set_error(error, DML_OUT_OF_MEMORY, 0, "copying stored object");
  }
  memcpy(out->data, value.mv_data, value.mv_size);
  out->len = value.mv_size;
  return DML_OK;
}

dml_status dml_txn_put_datum(dml_txn *txn, const uint8_t *data, size_t len,
                             dml_object_id *out, dml_error *error) {
  return put_object(txn, DML_REC_DATUM, data, len, out, error);
}

dml_status dml_txn_get_datum(dml_txn *txn, const dml_object_id *id,
                             dml_buffer *out, dml_error *error) {
  return get_object(txn, DML_REC_DATUM, id, out, error);
}

dml_status dml_txn_put_object(dml_txn *txn, dml_record_type type,
                               const uint8_t *data, size_t len, dml_object_id *out,
                               dml_error *error) {
  if (type < DML_REC_NODE || type > DML_REC_COMMIT) {
    if (txn != NULL && txn->mode == DML_TXN_WRITE) txn->poisoned = 1;
    return dml_set_error(error, DML_INVALID_KIND, 0, "unsupported object storage type");
  }
  return put_object(txn, type, data, len, out, error);
}

dml_status dml_txn_get_object(dml_txn *txn, dml_record_type type,
                               const dml_object_id *id, dml_buffer *out, dml_error *error) {
  if (type < DML_REC_NODE || type > DML_REC_COMMIT) {
    return dml_set_error(error, DML_INVALID_KIND, 0, "unsupported object storage type");
  }
  return get_object(txn, type, id, out, error);
}

dml_status dml_txn_lookup_node(dml_txn *txn, const dml_object_id *dag,
                               dml_bytes name, dml_object_id *out, dml_error *error) {
  if (txn == NULL || dag == NULL || out == NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid node lookup arguments");
  }
  dml_status status = dml_name_validate(name, error);
  if (status != DML_OK) return status;
  dml_buffer buffer = {0};
  status = dml_txn_get_object(txn, DML_REC_DAG, dag, &buffer, error);
  if (status != DML_OK) return status;
  dml_object_view view;
  (void)dml_object_decode(buffer.data, buffer.len, &view, NULL);
  status = DML_NOT_FOUND;
  const uint8_t *cursor = dml_named_entries_begin(&view);
  for (size_t i = 0; i < view.count; i++) {
    dml_dag_binding binding;
    dml_named_entry_next(&cursor, &binding.name, &binding.node);
    if (binding.name.len == name.len && memcmp(binding.name.data, name.data, name.len) == 0) {
      *out = binding.node;
      status = DML_OK;
      break;
    }
  }
  dml_buffer_free(&buffer);
  if (status != DML_OK) return dml_set_error(error, status, 0, "node name was not found in this DAG");
  return DML_OK;
}

static dml_status ref_key(const dml_bytes *remote, local_ref_kind tag, dml_bytes name, char bytes[REF_KEY_MAX],
                          MDB_val *key, dml_error *error) {
  dml_status status = dml_name_validate(name, error);
  if (status != DML_OK) return status;
  size_t offset;
  if (remote == NULL) {
    const char *prefix = local_ref_prefix(tag);
    offset = strlen(prefix);
    memcpy(bytes, prefix, offset);
  } else {
    status = dml_name_validate(*remote, error);
    if (status != DML_OK) return status;
    offset = sizeof(tracking_prefix) - 1;
    memcpy(bytes, tracking_prefix, offset);
    memcpy(bytes + offset, remote->data, remote->len);
    offset += remote->len;
    bytes[offset++] = '/';
    const char *kind = tag ? "tags/" : "heads/";
    const size_t kind_len = tag ? 5 : 6;
    memcpy(bytes + offset, kind, kind_len);
    offset += kind_len;
  }
  memcpy(bytes + offset, name.data, name.len);
  *key = (MDB_val){offset + name.len, bytes};
  return DML_OK;
}

dml_status dml_txn_validate_ref_target(dml_txn *txn, const dml_object_id *id, dml_error *error) {
  MDB_val value;
  dml_status status = lookup_object(txn, DML_REC_COMMIT, id, &value, error);
  if (status == DML_OK) {
    status = validate_object_references(txn, DML_REC_COMMIT, value.mv_data, error);
  }
  return status;
}

static dml_status read_ref_id(dml_txn *txn, MDB_val *key, dml_object_id *out, dml_error *error) {
  MDB_val value;
  int code = mdb_get(txn->native, txn->repo->dbi, key, &value);
  if (code == MDB_NOTFOUND) return dml_set_error(error, DML_NOT_FOUND, code, "ref was not found");
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading ref");
  if (value.mv_size != sizeof(out->bytes)) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid ref target size");
  }
  memcpy(out->bytes, value.mv_data, sizeof(out->bytes));
  return DML_OK;
}

/* Schema 2 never aliases legacy untyped tracking rows. Inspect the exact
 * selected remote namespace before access, including opposite-kind rows, so
 * external corruption cannot be mistaken for an absent guarded target. */
static dml_status validate_tracking_namespace(dml_txn *txn, dml_bytes remote, dml_error *error) {
  char prefix[REF_KEY_MAX];
  size_t len = sizeof(tracking_prefix) - 1;
  memcpy(prefix, tracking_prefix, len);
  memcpy(prefix + len, remote.data, remote.len); len += remote.len;
  prefix[len++] = '/';
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading tracking database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported tracking database flags");
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening tracking namespace cursor");
  MDB_val key = {len, prefix}, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    if (key.mv_size < len || memcmp(key.mv_data, prefix, len) != 0) break;
    const size_t base = sizeof(tracking_prefix) - 1;
    if (!valid_tracking_suffix((dml_bytes){(const uint8_t *)key.mv_data + base, key.mv_size - base}) ||
        value.mv_size != DML_OBJECT_ID_SIZE) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid typed tracking ref row");
      break;
    }
  }
  if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND)
    status = storage_error(error, code, "scanning tracking namespace");
  mdb_cursor_close(cursor);
  return status;
}

dml_status dml_txn_read_typed_ref_id(dml_txn *txn, const dml_bytes *remote, bool tag,
                                     dml_bytes name, dml_object_id *out, dml_error *error) {
  char bytes[REF_KEY_MAX];
  MDB_val key;
  dml_status status = ref_key(remote, tag, name, bytes, &key, error);
  if (status == DML_OK && remote != NULL) status = validate_tracking_namespace(txn, *remote, error);
  return status == DML_OK ? read_ref_id(txn, &key, out, error) : status;
}

dml_status dml_txn_read_ref_id(dml_txn *txn, const dml_bytes *remote, dml_bytes name,
                               dml_object_id *out, dml_error *error) {
  return dml_txn_read_typed_ref_id(txn, remote, false, name, out, error);
}

static dml_status get_ref(dml_txn *txn, const dml_bytes *remote, local_ref_kind tag, dml_bytes name,
                          dml_object_id *out, dml_error *error) {
  dml_object_id target;
  if (txn == NULL || out == NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid ref get arguments");
  }
  char bytes[REF_KEY_MAX];
  MDB_val key;
  dml_status status = ref_key(remote, tag, name, bytes, &key, error);
  if (status == DML_OK && remote != NULL) status = validate_tracking_namespace(txn, *remote, error);
  if (status == DML_OK) status = read_ref_id(txn, &key, &target, error);
  if (status == DML_OK) status = dml_txn_validate_ref_target(txn, &target, error);
  if (status == DML_OK) *out = target;
  return status;
}

dml_status dml_txn_ref_get(dml_txn *txn, dml_bytes name, dml_object_id *out,
                            dml_error *error) {
  return get_ref(txn, NULL, false, name, out, error);
}

dml_status dml_txn_tracking_ref_get(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                    dml_object_id *out, dml_error *error) {
  return get_ref(txn, &remote, false, name, out, error);
}

dml_status dml_txn_tracking_tag_get(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                    dml_object_id *out, dml_error *error) {
  return get_ref(txn, &remote, true, name, out, error);
}

/* Guarded services deliberately do not use the legacy target-first writers. */
static dml_status guarded_ref_key(dml_ref_kind kind, const dml_bytes *remote,
    dml_bytes name, char bytes[REF_KEY_MAX], MDB_val *key, dml_error *error) {
  if ((kind != DML_REF_HEAD && kind != DML_REF_TAG && kind != DML_REF_INDEX) ||
      (remote != NULL && kind == DML_REF_INDEX))
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid guarded ref kind");
  local_ref_kind local = kind == DML_REF_INDEX ? LOCAL_INDEX :
                         kind == DML_REF_TAG ? LOCAL_TAG : LOCAL_HEAD;
  return ref_key(remote, local, name, bytes, key, error);
}

static dml_status guarded_database_flags(dml_txn *txn, dml_error *error) {
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading guarded ref database flags");
  if (flags != 0) return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported guarded ref database flags");
  return DML_OK;
}

static dml_status read_optional_ref(dml_txn *txn, MDB_val *key, bool *present,
    dml_object_id *id, dml_error *error) {
  dml_status status = read_ref_id(txn, key, id, error);
  *present = status == DML_OK;
  return status == DML_NOT_FOUND ? DML_OK : status;
}

static bool ref_matches(bool present, const dml_object_id *id,
    const dml_ref_expected *expected) {
  return present == expected->present &&
         (!present || memcmp(id->bytes, expected->id.bytes, DML_OBJECT_ID_SIZE) == 0);
}

dml_status dml_txn_ref_read_raw(dml_txn *txn, dml_ref_kind kind,
    const dml_bytes *remote, dml_bytes name, bool *present, dml_object_id *id,
    dml_error *error) {
  if (present != NULL) *present = false;
  if (id != NULL) memset(id, 0, sizeof(*id));
  if (txn == NULL || present == NULL || id == NULL)
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "raw ref read requires transaction and outputs");
  char bytes[REF_KEY_MAX]; MDB_val key;
  dml_status status = guarded_ref_key(kind, remote, name, bytes, &key, error);
  if (status == DML_OK) status = guarded_database_flags(txn, error);
  if (status == DML_OK && remote != NULL) status = validate_tracking_namespace(txn, *remote, error);
  bool found = false; dml_object_id actual = {{0}};
  if (status == DML_OK) status = read_optional_ref(txn, &key, &found, &actual, error);
  if (status == DML_OK) {
    *present = found;
    *id = actual;
    dml_error_clear(error);
  }
  return status;
}

dml_status dml_txn_ref_check_expected(dml_txn *txn, dml_ref_kind kind,
    const dml_bytes *remote, dml_bytes name, const dml_ref_expected *expected,
    dml_error *error) {
  if (expected == NULL)
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "expected ref guard is null");
  bool present; dml_object_id actual;
  dml_status status = dml_txn_ref_read_raw(txn, kind, remote, name, &present, &actual, error);
  if (status == DML_OK && !ref_matches(present, &actual, expected))
    status = dml_set_error(error, DML_INVALID_STATE, 0, "ref differs from original expected ID or absence");
  return status;
}

dml_status dml_txn_ref_update_expected(dml_txn *txn, dml_ref_kind kind,
    dml_bytes name, const dml_object_id *target, const dml_ref_expected *expected,
    dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  dml_status status = DML_OK;
  if ((kind != DML_REF_HEAD && kind != DML_REF_INDEX) || expected == NULL)
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "guarded update requires head/index and expected guard");
  char bytes[REF_KEY_MAX]; MDB_val key;
  if (status == DML_OK) status = guarded_ref_key(kind, NULL, name, bytes, &key, error);
  if (status == DML_OK) status = guarded_database_flags(txn, error);
  bool present = false; dml_object_id actual = {{0}};
  if (status == DML_OK) status = read_optional_ref(txn, &key, &present, &actual, error);
  if (status == DML_OK && !ref_matches(present, &actual, expected))
    status = dml_set_error(error, DML_INVALID_STATE, 0, "ref differs from original expected ID or absence");
  if (status == DML_OK && target != NULL) status = dml_txn_validate_ref_target(txn, target, error);
  if (status == DML_OK && target == NULL && present) {
    int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "deleting guarded ref");
  } else if (status == DML_OK && target != NULL &&
      (!present || memcmp(actual.bytes, target->bytes, DML_OBJECT_ID_SIZE) != 0)) {
    MDB_val value = {DML_OBJECT_ID_SIZE, (void *)target->bytes};
    int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, present ? 0 : MDB_NOOVERWRITE);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "updating guarded ref");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

static dml_status validate_remote_expected(const dml_remote_expected *expected, dml_error *error) {
  if (expected == NULL) return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "expected definition is null");
  if (!expected->present) return DML_OK;
  dml_status status = dml_name_validate(expected->backend, error);
  return status == DML_OK ? dml_validate_remote_target(expected->target, error) : status;
}

/* The namespace was already shape-checked. Keep this second pass streaming;
 * no visitor bytes, LMDB pages or enumeration-sized allocation escapes it. */
static dml_status require_tracking_coverage(dml_txn *txn, dml_bytes remote,
    const dml_tracking_update *rows, size_t count, dml_error *error) {
  char prefix[REF_KEY_MAX];
  size_t len = sizeof(tracking_prefix) - 1;
  memcpy(prefix, tracking_prefix, len);
  memcpy(prefix + len, remote.data, remote.len); len += remote.len;
  prefix[len++] = '/';
  MDB_cursor *cursor = NULL;
  int code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening tracking coverage cursor");
  MDB_val key = {len, prefix}, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    if (key.mv_size < len || memcmp(key.mv_data, prefix, len) != 0) break;
    dml_bytes found_remote, found_name; bool tag;
    const size_t base = sizeof(tracking_prefix) - 1;
    if (!parse_tracking_suffix((dml_bytes){(const uint8_t *)key.mv_data + base, key.mv_size - base},
          &found_remote, &tag, &found_name) || value.mv_size != DML_OBJECT_ID_SIZE) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid tracking coverage row");
      break;
    }
    bool found = false;
    for (size_t i = 0; i < count; i++)
      if (rows[i].kind == (tag ? DML_REF_TAG : DML_REF_HEAD) &&
          rows[i].name.len == found_name.len &&
          memcmp(rows[i].name.data, found_name.data, found_name.len) == 0) {
        found = true;
        break;
      }
    if (!found) {
      status = dml_set_error(error, DML_INVALID_STATE, 0, "unlisted tracking ref blocks definition change");
      break;
    }
  }
  if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND)
    status = storage_error(error, code, "checking complete tracking coverage");
  mdb_cursor_close(cursor);
  return status;
}

dml_status dml_txn_remote_apply_expected(dml_txn *txn, dml_bytes name,
    const dml_remote_expected *expected, dml_remote_action action,
    const dml_remote_expected *replacement, const dml_tracking_update *rows,
    size_t count, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  dml_status status = dml_name_validate(name, error);
  if (status == DML_OK && count > DML_TRACKING_UPDATE_MAX)
    status = dml_set_error(error, DML_INVALID_BOUNDS, 0, "tracking update count exceeds 256");
  if (status == DML_OK && count != 0 && rows == NULL)
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "tracking update rows are null");
  if (status == DML_OK && (action != DML_REMOTE_KEEP && action != DML_REMOTE_REPLACE && action != DML_REMOTE_DELETE))
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid definition action");
  if (status == DML_OK) status = validate_remote_expected(expected, error);
  if (status == DML_OK && (action == DML_REMOTE_REPLACE ?
      replacement == NULL || !replacement->present : replacement != NULL))
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid replacement definition");
  if (status == DML_OK && action == DML_REMOTE_REPLACE) status = validate_remote_expected(replacement, error);
  for (size_t i = 0; status == DML_OK && i < count; i++) {
    const dml_tracking_update *row = &rows[i];
    if ((row->kind != DML_REF_HEAD && row->kind != DML_REF_TAG) ||
        (row->action != DML_TRACKING_KEEP && row->action != DML_TRACKING_PUT && row->action != DML_TRACKING_DELETE) ||
        (action != DML_REMOTE_KEEP && row->action != DML_TRACKING_DELETE)) {
      status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid typed tracking update");
      break;
    }
    status = dml_name_validate(row->name, error);
    for (size_t j = 0; status == DML_OK && j < i; j++)
      if (row->kind == rows[j].kind && row->name.len == rows[j].name.len &&
          memcmp(row->name.data, rows[j].name.data, row->name.len) == 0)
        status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "duplicate typed tracking update");
  }
  if (status == DML_OK) status = guarded_database_flags(txn, error);
  uint8_t definition_key_data[REMOTE_KEY_MAX]; MDB_val definition_key;
  dml_bytes backend = {0}, target = {0}; bool definition_present = false;
  if (status == DML_OK) {
    definition_key = remote_key(name, definition_key_data);
    status = read_remote(txn, &definition_key, &backend, &target, error);
    definition_present = status == DML_OK;
    if (status == DML_NOT_FOUND) status = DML_OK;
  }
  if (status == DML_OK) status = validate_tracking_namespace(txn, name, error);
  bool present[DML_TRACKING_UPDATE_MAX] = {0};
  dml_object_id actual[DML_TRACKING_UPDATE_MAX] = {{{0}}};
  for (size_t i = 0; status == DML_OK && i < count; i++) {
    char key_data[REF_KEY_MAX]; MDB_val key;
    status = guarded_ref_key(rows[i].kind, &name, rows[i].name, key_data, &key, error);
    if (status == DML_OK) status = read_optional_ref(txn, &key, &present[i], &actual[i], error);
  }
  if (status == DML_OK && (definition_present != expected->present || (definition_present &&
      (backend.len != expected->backend.len || target.len != expected->target.len ||
       memcmp(backend.data, expected->backend.data, backend.len) != 0 ||
       memcmp(target.data, expected->target.data, target.len) != 0))))
    status = dml_set_error(error, DML_INVALID_STATE, 0, "remote differs from original expected definition");
  for (size_t i = 0; status == DML_OK && i < count; i++)
    if (!ref_matches(present[i], &actual[i], &rows[i].expected))
      status = dml_set_error(error, DML_INVALID_STATE, 0, "tracking ref differs from original expected ID or absence");
  if (status == DML_OK && action != DML_REMOTE_KEEP)
    status = require_tracking_coverage(txn, name, rows, count, error);
  for (size_t i = 0; status == DML_OK && i < count; i++)
    if (rows[i].action == DML_TRACKING_PUT)
      status = dml_txn_validate_ref_target(txn, &rows[i].target, error);
  /* No database write occurs before every original guard and target passes. */
  for (size_t i = 0; status == DML_OK && i < count; i++) {
    const dml_tracking_update *row = &rows[i];
    char key_data[REF_KEY_MAX]; MDB_val key;
    status = guarded_ref_key(row->kind, &name, row->name, key_data, &key, error);
    if (status != DML_OK) break;
    int code = MDB_SUCCESS;
    if (row->action == DML_TRACKING_DELETE && present[i])
      code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    else if (row->action == DML_TRACKING_PUT && (!present[i] ||
        memcmp(actual[i].bytes, row->target.bytes, DML_OBJECT_ID_SIZE) != 0)) {
      MDB_val value = {DML_OBJECT_ID_SIZE, (void *)row->target.bytes};
      code = mdb_put(txn->native, txn->repo->dbi, &key, &value, present[i] ? 0 : MDB_NOOVERWRITE);
    }
    if (code != MDB_SUCCESS) status = storage_error(error, code, "applying guarded tracking update");
  }
  if (status == DML_OK && action == DML_REMOTE_DELETE && definition_present) {
    int code = mdb_del(txn->native, txn->repo->dbi, &definition_key, NULL);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "deleting guarded definition");
  } else if (status == DML_OK && action == DML_REMOTE_REPLACE) {
    uint8_t data[REMOTE_VALUE_MAX];
    memcpy(data, "DMLR", 4); data[4] = 1; data[5] = (uint8_t)replacement->backend.len;
    data[6] = (uint8_t)replacement->target.len; data[7] = (uint8_t)(replacement->target.len >> 8);
    memcpy(data + 8, replacement->backend.data, replacement->backend.len);
    memcpy(data + 8 + replacement->backend.len, replacement->target.data, replacement->target.len);
    MDB_val value = {8 + replacement->backend.len + replacement->target.len, data};
    int code = mdb_put(txn->native, txn->repo->dbi, &definition_key, &value, definition_present ? 0 : MDB_NOOVERWRITE);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "replacing guarded definition");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

static dml_status list_refs(dml_txn *txn, bool tracking, local_ref_kind tag, const dml_bytes *remote_filter,
                              dml_ref_visitor head_visitor, dml_tracking_ref_visitor tracking_visitor,
                              void *context, dml_error *error) {
  if (txn == NULL || (tracking ? tracking_visitor == NULL : head_visitor == NULL)) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "invalid ref list arguments");
  }
  char prefix[REF_KEY_MAX];
  const char *family = tracking ? tracking_prefix : local_ref_prefix(tag);
  size_t prefix_len = strlen(family);
  memcpy(prefix, family, prefix_len);
  if (remote_filter != NULL) {
    dml_status status = dml_name_validate(*remote_filter, error);
    if (status != DML_OK) return status;
    memcpy(prefix + prefix_len, remote_filter->data, remote_filter->len);
    prefix_len += remote_filter->len;
    prefix[prefix_len++] = '/';
  }
  unsigned flags;
  int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return storage_error(error, code, "reading ref database flags");
  if (flags != 0) {
    return dml_set_error(error, DML_INTEGRITY_ERROR, 0, "unsupported ref database flags");
  }
  MDB_cursor *cursor = NULL;
  code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return storage_error(error, code, "opening ref list cursor");
  MDB_val key = {prefix_len, prefix}, value;
  dml_status status = DML_OK;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE);
       code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    const uint8_t *data = key.mv_data;
    if (key.mv_size < prefix_len || memcmp(data, prefix, prefix_len) != 0) break;
    dml_bytes remote = {0};
    dml_bytes name = {data + prefix_len, key.mv_size - prefix_len};
    bool row_tag = false;
    if (tracking) {
      const size_t base = sizeof(tracking_prefix) - 1;
      if (!parse_tracking_suffix((dml_bytes){data + base, key.mv_size - base}, &remote, &row_tag, &name)) {
        status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid typed tracking ref key");
        break;
      }
    }
    if (dml_name_validate(name, NULL) != DML_OK || value.mv_size != DML_OBJECT_ID_SIZE) {
      status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid ref name or target size");
      break;
    }
    if (tracking && row_tag != tag) continue;
    dml_object_id target;
    memcpy(target.bytes, value.mv_data, sizeof(target.bytes));
    status = tracking ? tracking_visitor(context, remote, name, &target, error)
                      : head_visitor(context, name, &target, error);
    if (status != DML_OK) break;
  }
  if (status == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND) {
    status = storage_error(error, code, "listing refs");
  }
  mdb_cursor_close(cursor);
  return status;
}

dml_status dml_txn_ref_list(dml_txn *txn, dml_ref_visitor visitor, void *context,
                             dml_error *error) {
  return list_refs(txn, false, false, NULL, visitor, NULL, context, error);
}

dml_status dml_txn_tracking_ref_list(dml_txn *txn, const dml_bytes *remote_filter,
                                      dml_tracking_ref_visitor visitor, void *context,
                                      dml_error *error) {
  return list_refs(txn, true, false, remote_filter, NULL, visitor, context, error);
}

dml_status dml_txn_tracking_tag_list(dml_txn *txn, const dml_bytes *remote_filter,
                                      dml_tracking_ref_visitor visitor, void *context,
                                      dml_error *error) {
  return list_refs(txn, true, true, remote_filter, NULL, visitor, context, error);
}

static dml_status advance_tracking_expected(dml_txn *txn, dml_bytes remote, bool tag, dml_bytes name,
    const dml_object_id *target, const dml_object_id *expected, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  char bytes[REF_KEY_MAX]; MDB_val key; dml_object_id actual;
  dml_status status = ref_key(&remote, tag, name, bytes, &key, error);
  if (status == DML_OK && target == NULL)
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "tracking target is null");
  if (status == DML_OK) status = dml_txn_validate_ref_target(txn, target, error);
  if (status == DML_OK) status = validate_tracking_namespace(txn, remote, error);
  bool absent = false;
  if (status == DML_OK) {
    status = read_ref_id(txn, &key, &actual, error);
    absent = status == DML_NOT_FOUND;
    if (absent) status = DML_OK;
  }
  if (status == DML_OK && (absent ? expected != NULL :
      expected == NULL || memcmp(actual.bytes, expected->bytes, DML_OBJECT_ID_SIZE) != 0))
    status = dml_set_error(error, DML_INVALID_STATE, 0, "tracking target differs from the expected ID or absence");
  if (status == DML_OK && (absent || memcmp(actual.bytes, target->bytes, DML_OBJECT_ID_SIZE) != 0)) {
    MDB_val value = {DML_OBJECT_ID_SIZE, (void *)target->bytes};
    int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, absent ? MDB_NOOVERWRITE : 0);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "advancing tracking ref");
  }
  if (status != DML_OK) txn->poisoned = 1;
  else dml_error_clear(error);
  return status;
}

dml_status dml_txn_tracking_ref_advance_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
    const dml_object_id *target, const dml_object_id *expected, dml_error *error) {
  return advance_tracking_expected(txn, remote, false, name, target, expected, error);
}

dml_status dml_txn_tracking_tag_advance_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
    const dml_object_id *target, const dml_object_id *expected, dml_error *error) {
  return advance_tracking_expected(txn, remote, true, name, target, expected, error);
}

static dml_status write_ref(dml_txn *txn, const dml_bytes *remote, local_ref_kind tag, dml_bytes name,
                              const dml_object_id *target, bool create, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  char bytes[REF_KEY_MAX];
  MDB_val key;
  MDB_val existing;
  dml_status status = ref_key(remote, tag, name, bytes, &key, error);
  if (status == DML_OK && target == NULL) {
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "ref target is null");
  }
  if (status == DML_OK) status = dml_txn_validate_ref_target(txn, target, error);
  if (status == DML_OK && remote != NULL) status = validate_tracking_namespace(txn, *remote, error);
  if (status == DML_OK && !create) {
    int code = mdb_get(txn->native, txn->repo->dbi, &key, &existing);
    if (code == MDB_NOTFOUND) status = dml_set_error(error, DML_NOT_FOUND, code, "ref was not found");
    else if (code != MDB_SUCCESS) status = storage_error(error, code, "reading ref before update");
    else if (existing.mv_size != 16) status = dml_set_error(error, DML_INTEGRITY_ERROR, 0, "invalid ref target size");
  }
  if (status == DML_OK) {
    MDB_val value = {16, (void *)target->bytes};
    int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, create ? MDB_NOOVERWRITE : 0);
    if (code == MDB_KEYEXIST) status = dml_set_error(error, DML_INVALID_STATE, code, "ref already exists");
    else if (code != MDB_SUCCESS) status = storage_error(error, code, "storing ref");
  }
  if (status != DML_OK) txn->poisoned = 1;
  return status;
}

dml_status dml_txn_write_ref(dml_txn *txn, const dml_bytes *remote, dml_bytes name,
                              const dml_object_id *target, bool create, dml_error *error) {
  return write_ref(txn, remote, false, name, target, create, error);
}

dml_status dml_txn_tag_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error) {
  return write_ref(txn, NULL, true, name, target, true, error);
}

dml_status dml_txn_tag_get(dml_txn *txn, dml_bytes name, dml_object_id *out, dml_error *error) {
  return get_ref(txn, NULL, true, name, out, error);
}

dml_status dml_txn_tag_list(dml_txn *txn, dml_ref_visitor visitor, void *context, dml_error *error) {
  return list_refs(txn, false, true, NULL, visitor, NULL, context, error);
}

dml_status dml_txn_ref_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error) {
  return dml_txn_write_ref(txn, NULL, name, target, true, error);
}

dml_status dml_txn_ref_update(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                               dml_error *error) {
  return dml_txn_write_ref(txn, NULL, name, target, false, error);
}

static dml_status delete_ref_expected(dml_txn *txn, const dml_bytes *remote, local_ref_kind tag, dml_bytes name,
                                        const dml_object_id *expected, dml_error *error) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned) {
    return dml_set_error(error, DML_INVALID_STATE, 0, "transaction is not writable");
  }
  char bytes[REF_KEY_MAX];
  MDB_val key;
  dml_object_id actual;
  dml_status status = ref_key(remote, tag, name, bytes, &key, error);
  if (status == DML_OK && expected == NULL) {
    status = dml_set_error(error, DML_INVALID_ARGUMENT, 0, "expected ref target is null");
  }
  if (status == DML_OK && remote != NULL) status = validate_tracking_namespace(txn, *remote, error);
  if (status == DML_OK) status = read_ref_id(txn, &key, &actual, error);
  if (status == DML_OK && memcmp(actual.bytes, expected->bytes, sizeof(actual.bytes)) != 0) {
    status = dml_set_error(error, DML_INVALID_STATE, 0, "ref target differs from the expected ID");
  }
  if (status == DML_OK) {
    int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    if (code != MDB_SUCCESS) status = storage_error(error, code, "deleting ref");
  }
  if (status != DML_OK) txn->poisoned = 1;
  return status;
}

dml_status dml_txn_index_create(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                                 dml_error *error) {
  return write_ref(txn, NULL, LOCAL_INDEX, name, target, true, error);
}

dml_status dml_txn_index_update(dml_txn *txn, dml_bytes name, const dml_object_id *target,
                                 dml_error *error) {
  return write_ref(txn, NULL, LOCAL_INDEX, name, target, false, error);
}

dml_status dml_txn_index_get(dml_txn *txn, dml_bytes name, dml_object_id *out, dml_error *error) {
  return get_ref(txn, NULL, LOCAL_INDEX, name, out, error);
}

dml_status dml_txn_index_list(dml_txn *txn, dml_ref_visitor visitor, void *context, dml_error *error) {
  return list_refs(txn, false, LOCAL_INDEX, NULL, visitor, NULL, context, error);
}

dml_status dml_txn_index_delete_expected(dml_txn *txn, dml_bytes name,
                                          const dml_object_id *expected, dml_error *error) {
  return delete_ref_expected(txn, NULL, LOCAL_INDEX, name, expected, error);
}

dml_status dml_txn_ref_delete_expected(dml_txn *txn, dml_bytes name, const dml_object_id *expected,
                                       dml_error *error) {
  return delete_ref_expected(txn, NULL, false, name, expected, error);
}

dml_status dml_txn_tracking_ref_delete_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                                const dml_object_id *expected, dml_error *error) {
  return delete_ref_expected(txn, &remote, false, name, expected, error);
}

dml_status dml_txn_tracking_tag_delete_expected(dml_txn *txn, dml_bytes remote, dml_bytes name,
                                                const dml_object_id *expected, dml_error *error) {
  return delete_ref_expected(txn, &remote, true, name, expected, error);
}

dml_status dml_txn_tag_delete_expected(dml_txn *txn, dml_bytes name,
                                        const dml_object_id *expected, dml_error *error) {
  return delete_ref_expected(txn, NULL, true, name, expected, error);
}

dml_status dml_txn_commit(dml_txn **txn_ptr, dml_error *error) {
  dml_txn *txn;
  dml_repo *repo;
  int code;
  if (txn_ptr == NULL || *txn_ptr == NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "transaction is null");
  }
  txn = *txn_ptr;
  *txn_ptr = NULL;
  repo = txn->repo;
  if (txn->mode != DML_TXN_WRITE || txn->poisoned) {
    mdb_txn_abort(txn->native);
    repo->active_txns--;
    free(txn);
    return dml_set_error(error, DML_INVALID_STATE, 0,
                         "transaction cannot be committed");
  }
  code = mdb_txn_commit(txn->native);
  repo->active_txns--;
  free(txn);
  if (code != MDB_SUCCESS) {
    return storage_error(error, code, "committing transaction");
  }
  return DML_OK;
}

void dml_txn_abort(dml_txn **txn_ptr) {
  dml_txn *txn;
  if (txn_ptr == NULL || *txn_ptr == NULL) return;
  txn = *txn_ptr;
  *txn_ptr = NULL;
  mdb_txn_abort(txn->native);
  txn->repo->active_txns--;
  free(txn);
}

dml_status dml_repo_close(dml_repo **repo_ptr, dml_error *error) {
  dml_repo *repo;
  if (repo_ptr == NULL || *repo_ptr == NULL) {
    return dml_set_error(error, DML_INVALID_ARGUMENT, 0, "repository is null");
  }
  repo = *repo_ptr;
  if (repo->active_txns != 0) {
    return dml_set_error(error, DML_INVALID_STATE, 0,
                         "repository has active transactions");
  }
  *repo_ptr = NULL;
  mdb_env_close(repo->env);
  free(repo->path);
  free(repo);
  return DML_OK;
}

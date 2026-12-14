#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _XOPEN_SOURCE 700
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <lmdb.h>
#include "dml/dml.h"
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define make_directory(path) _mkdir(path)
#define change_directory(path) _chdir(path)
#else
#include <unistd.h>
#define make_directory(path) mkdir(path, 0777)
#define change_directory(path) chdir(path)
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "repo_maintenance:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static size_t allocation_count, allocation_limit, cursor_count, cursor_limit;
static int flags_error, stats_error, info_error, cursor_error, fake_flags, copy_fault;
static const char *writer_program, *writer_source;
static void launch_writer(const char *program, const char *path, int value);

void *dml_maintenance_malloc(size_t size) {
  if (++allocation_count == allocation_limit) { errno = ENOMEM; return NULL; }
  return malloc(size);
}
void *dml_maintenance_realloc(void *data, size_t size) {
  if (++allocation_count == allocation_limit) { errno = ENOMEM; return NULL; }
  return realloc(data, size);
}
void *dml_maintenance_calloc(size_t count, size_t size) {
  if (++allocation_count == allocation_limit) { errno = ENOMEM; return NULL; }
  return calloc(count, size);
}
int dml_maintenance_flags(MDB_txn *txn, MDB_dbi dbi, unsigned *flags) {
  if (flags_error) return MDB_BAD_TXN;
  int result = mdb_dbi_flags(txn, dbi, flags);
  if (fake_flags && result == MDB_SUCCESS) *flags = MDB_DUPSORT;
  return result;
}
int dml_maintenance_stat(MDB_txn *txn, MDB_dbi dbi, MDB_stat *out) {
  return stats_error ? MDB_BAD_TXN : mdb_stat(txn, dbi, out);
}
int dml_maintenance_info(MDB_env *env, MDB_envinfo *out) {
  return info_error ? MDB_BAD_TXN : mdb_env_info(env, out);
}
int dml_maintenance_cursor_open(MDB_txn *txn, MDB_dbi dbi, MDB_cursor **out) {
  return cursor_error ? MDB_BAD_TXN : mdb_cursor_open(txn, dbi, out);
}
int dml_maintenance_cursor_get(MDB_cursor *cursor, MDB_val *key, MDB_val *value, MDB_cursor_op op) {
  if (++cursor_count == cursor_limit) return MDB_BAD_TXN;
  return mdb_cursor_get(cursor, key, value, op);
}

static void join(char *out, size_t capacity, const char *path, const char *name) {
  CHECK(snprintf(out, capacity, "%s/%s", path, name) > 0);
}
static void raw_put(const char *path, const char *key_text, const void *data, size_t size) {
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS);
  CHECK(mdb_env_open(env, path, 0, 0664) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &txn) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(txn, NULL, 0, &dbi) == MDB_SUCCESS);
  MDB_val key = {strlen(key_text), (void *)key_text}, value = {size, (void *)data};
  CHECK(mdb_put(txn, dbi, &key, &value, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_commit(txn) == MDB_SUCCESS); mdb_env_close(env);
}
int dml_maintenance_copy(MDB_env *env, const char *path, unsigned flags) {
  if (copy_fault == 1) return EIO;
  int code = mdb_env_copy2(env, path, flags);
  if (code != MDB_SUCCESS) return code;
  if (copy_fault == 2) return EIO; // Engine left a complete private file, but reported failure.
  if (copy_fault == 3) raw_put(path, "meta/schema", "bad", 3);
  if (copy_fault == 5) launch_writer(writer_program, writer_source, 45);
  if (copy_fault == 4) {
    char blocker[4096];
    join(blocker, sizeof(blocker), path, "../data.mdb");
    FILE *file = fopen(blocker, "wbx"); CHECK(file != NULL);
    CHECK(fwrite("unrelated", 1, 9, file) == 9); CHECK(fclose(file) == 0);
  }
  return code;
}
static dml_bytes text(const char *value) { return (dml_bytes){(const uint8_t *)value, strlen(value)}; }
static dml_object_id number(dml_txn *txn, int64_t value) {
  dml_buffer packed = {0}; dml_object_id id;
  dml_datum_input input = {.kind = DML_DATUM_I64, .value.i64 = value};
  OK(dml_datum_encode(&input, &packed, NULL));
  OK(dml_txn_put_datum(txn, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static void seed(const char *path) {
  dml_repo *repo = NULL; dml_txn *txn = NULL;
  OK(dml_repo_open(path, &(dml_repo_options){.create = true}, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL)); (void)number(txn, 42);
  OK(dml_txn_remote_create(txn, text("origin"), text("local"), text("/not-resolved"), NULL));
  OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_close(&repo, NULL));
}
static void check_no_data(const char *path) {
  char file[4096]; struct stat info; join(file, sizeof(file), path, "data.mdb");
  CHECK(stat(file, &info) != 0 && errno == ENOENT);
}
static void stats_failures(dml_repo *repo) {
  dml_txn *txn = NULL; dml_repo_stats report, sentinel;
  memset(&sentinel, 0xa5, sizeof(sentinel)); report = sentinel;
  CHECK(dml_txn_stats(NULL, &report, NULL) == DML_INVALID_ARGUMENT);
  CHECK(memcmp(&report, &sentinel, sizeof(report)) == 0);
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL));
  CHECK(dml_txn_stats(txn, NULL, NULL) == DML_INVALID_ARGUMENT);
  for (int fault = 0; fault < 7; fault++) {
    flags_error = fault == 0; fake_flags = fault == 1; stats_error = fault == 2;
    info_error = fault == 3; cursor_error = fault == 4;
    cursor_count = 0; cursor_limit = fault == 5 ? 1 : fault == 6 ? 3 : 0;
    dml_status expected = fake_flags ? DML_INTEGRITY_ERROR : DML_STORAGE_ERROR;
    CHECK(dml_txn_stats(txn, &report, NULL) == expected);
    CHECK(memcmp(&report, &sentinel, sizeof(report)) == 0);
  }
  flags_error = fake_flags = stats_error = info_error = cursor_error = 0; cursor_limit = 0;
  (void)number(txn, 43); // Every read failure above left this writer usable.
  OK(dml_txn_stats(txn, &report, NULL)); CHECK(report.datums == 2 && report.entries == 4);
  CHECK(report.schema == 1 && report.named_remotes == 1 && report.unknown_malformed == 0);
  CHECK(report.page_size > 0 && report.map_size >= report.page_size);
  OK(dml_txn_commit(&txn, NULL));
}
static uint64_t data_fingerprint(const char *path) {
  char file_path[4096]; join(file_path, sizeof(file_path), path, "data.mdb");
  FILE *file = fopen(file_path, "rb"); CHECK(file != NULL);
  uint64_t hash = UINT64_C(14695981039346656037); int byte;
  while ((byte = fgetc(file)) != EOF) { hash ^= (unsigned char)byte; hash *= UINT64_C(1099511628211); }
  CHECK(!ferror(file)); CHECK(fclose(file) == 0); return hash;
}
static void compact_failures(dml_repo *repo, const char *root) {
  char destination[4096]; dml_txn *txn = NULL;
  CHECK(dml_repo_compact(NULL, root, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_repo_compact(repo, "", NULL) == DML_INVALID_ARGUMENT);
  for (int mode = DML_TXN_READ; mode <= DML_TXN_WRITE; mode++) {
    OK(dml_txn_begin(repo, (dml_txn_mode)mode, &txn, NULL));
    join(destination, sizeof(destination), root, "busy");
    CHECK(dml_repo_compact(repo, destination, NULL) == DML_INVALID_STATE); check_no_data(destination);
    dml_txn_abort(&txn);
  }
  for (copy_fault = 1; copy_fault <= 4; copy_fault++) {
    char name[40]; snprintf(name, sizeof(name), "fault-%d", copy_fault);
    join(destination, sizeof(destination), root, name);
    CHECK(dml_repo_compact(repo, destination, NULL) != DML_OK);
    if (copy_fault != 4) check_no_data(destination);
    else {
      char path[4096], bytes[10] = {0}; join(path, sizeof(path), destination, "data.mdb");
      FILE *file = fopen(path, "rb"); CHECK(file != NULL); CHECK(fread(bytes, 1, 9, file) == 9);
      CHECK(fclose(file) == 0 && strcmp(bytes, "unrelated") == 0);
    }
  }
  copy_fault = 0;
  bool reached_success = false;
  for (size_t fault = 1; fault < 80; fault++) {
    char name[40]; snprintf(name, sizeof(name), "alloc-%zu", fault);
    join(destination, sizeof(destination), root, name);
    allocation_count = 0; allocation_limit = fault;
    dml_status status = dml_repo_compact(repo, destination, NULL);
    allocation_limit = 0;
    if (status == DML_OK) { reached_success = true; break; }
    check_no_data(destination);
  }
  CHECK(reached_success);
  fake_flags = 1; join(destination, sizeof(destination), root, "flags");
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INTEGRITY_ERROR); check_no_data(destination);
  fake_flags = 0;
}
static void malformed_counts(const char *root) {
  char path[4096], destination[4096]; join(path, sizeof(path), root, "damaged"); seed(path);
  const char *keys[] = {"unknown", "objects/datums/BAD", "refs/heads/bad/name",
    "objects/commits/00000000000000000000000000000000", "refs/remotes/origin/heads/main", "meta/push-receipts/op"};
  for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) raw_put(path, keys[i], "bad", 3);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_repo_stats stats;
  OK(dml_repo_open_readonly(path, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_stats(txn, &stats, NULL));
  CHECK(stats.entries == 9 && stats.schema == 1 && stats.datums == 1 && stats.commits == 1);
  CHECK(stats.tracking == 1 && stats.index == 0 && stats.named_remotes == 1 && stats.push_receipts == 1 && stats.unknown_malformed == 3);
  CHECK(stats.entries == stats.schema + stats.datums + stats.nodes + stats.dags + stats.trees + stats.commits +
        stats.heads + stats.tags + stats.index + stats.tracking + stats.named_remotes + stats.push_receipts + stats.unknown_malformed);
  dml_txn_abort(&txn); join(destination, sizeof(destination), root, "damaged-clone");
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INTEGRITY_ERROR); check_no_data(destination);
  OK(dml_repo_close(&repo, NULL));
}
static void launch_writer(const char *program, const char *path, int value) {
  char command[9000]; CHECK(snprintf(command, sizeof(command), "\"%s\" --writer \"%s\" %d", program, path, value) > 0);
#ifdef _WIN32
  STARTUPINFOA startup = {0}; PROCESS_INFORMATION process = {0}; startup.cb = sizeof(startup);
  CHECK(CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &process));
  CHECK(WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0);
  DWORD exit_code = 1; CHECK(GetExitCodeProcess(process.hProcess, &exit_code));
  CloseHandle(process.hThread); CloseHandle(process.hProcess); CHECK(exit_code == 0);
#else
  CHECK(system(command) == 0);
#endif
}
static void snapshot_isolation(dml_repo *repo, const char *program, const char *path) {
  dml_txn *txn = NULL; dml_repo_stats before, after;
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &before, NULL));
  launch_writer(program, path, 44);
  OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.entries == before.entries && after.datums == before.datums);
  CHECK(after.snapshot_txn_id == before.snapshot_txn_id && after.last_txn_id > before.last_txn_id);
  CHECK(after.last_txn_id > after.snapshot_txn_id);
  dml_txn_abort(&txn); OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.datums == before.datums + 1 && after.snapshot_txn_id > before.snapshot_txn_id);
  dml_txn_abort(&txn);
}
static void aliases(dml_repo *repo, const char *root, const char *source) {
  char path[4096], alias[4096], sidecar[4096];
  join(path, sizeof(path), source, "../source");
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT);
  join(sidecar, sizeof(sidecar), root, ".dml-incremental-sync-v1"); CHECK(make_directory(sidecar) == 0);
#ifndef _WIN32
  join(alias, sizeof(alias), root, "source-alias"); CHECK(symlink(source, alias) == 0);
  CHECK(dml_repo_compact(repo, alias, NULL) == DML_INVALID_ARGUMENT);
  join(alias, sizeof(alias), root, "sidecar-alias"); CHECK(symlink(sidecar, alias) == 0);
  join(path, sizeof(path), alias, "new");
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT); check_no_data(path);
#else
  (void)alias; // POSIX symlink setup is not portable to unprivileged Windows.
#endif
  join(path, sizeof(path), sidecar, "repo"); seed(path);
  dml_repo *staging = NULL; OK(dml_repo_open_readonly(path, &staging, NULL));
  join(alias, sizeof(alias), root, "staging-clone");
  CHECK(dml_repo_compact(staging, alias, NULL) == DML_INVALID_ARGUMENT); check_no_data(alias);
  OK(dml_repo_close(&staging, NULL));
}
static void cache_exclusion(dml_repo *repo, const char *root, const char *source) {
  char cache[4096], path[4096], alias[4096], marker[4096], destination[4096];
  join(cache, sizeof(cache), source, ".dml-pack-cache"); CHECK(make_directory(cache) == 0);
  CHECK(dml_repo_compact(repo, cache, NULL) == DML_INVALID_ARGUMENT); check_no_data(cache);
  join(path, sizeof(path), cache, "nested"); CHECK(make_directory(path) == 0);
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT); check_no_data(path);
  join(path, sizeof(path), cache, "new");
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT); check_no_data(path);
#ifndef _WIN32
  join(alias, sizeof(alias), root, "pack-cache-alias"); CHECK(symlink(cache, alias) == 0);
  CHECK(dml_repo_compact(repo, alias, NULL) == DML_INVALID_ARGUMENT); check_no_data(alias);
  join(path, sizeof(path), alias, "new");
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT); check_no_data(path);
#else
  (void)alias;
#endif
  join(marker, sizeof(marker), cache, "unrelated.idx");
  FILE *file = fopen(marker, "wbx"); CHECK(file != NULL);
  CHECK(fwrite("preserved", 1, 9, file) == 9 && fclose(file) == 0);
  join(destination, sizeof(destination), root, "cache-free-clone");
  OK(dml_repo_compact(repo, destination, NULL));
  join(path, sizeof(path), destination, ".dml-pack-cache");
  struct stat info; CHECK(stat(path, &info) != 0 && errno == ENOENT);
  file = fopen(marker, "rb"); CHECK(file != NULL); char bytes[10] = {0};
  CHECK(fread(bytes, 1, 9, file) == 9 && fclose(file) == 0 && strcmp(bytes, "preserved") == 0);
  join(path, sizeof(path), cache, "repository"); seed(path);
  dml_repo *cached_repo = NULL; OK(dml_repo_open_readonly(path, &cached_repo, NULL));
  join(destination, sizeof(destination), root, "cache-source-clone");
  CHECK(dml_repo_compact(cached_repo, destination, NULL) == DML_INVALID_ARGUMENT);
  check_no_data(destination); OK(dml_repo_close(&cached_repo, NULL));
}
static void captured_copy(const char *source, const char *root, const char *program) {
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_repo_stats before, after, clone;
  OK(dml_repo_open_readonly(source, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &before, NULL)); dml_txn_abort(&txn);
  char destination[4096]; join(destination, sizeof(destination), root, "captured");
  writer_program = program; writer_source = source; copy_fault = 5;
  OK(dml_repo_compact(repo, destination, NULL)); copy_fault = 0;
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after, NULL)); dml_txn_abort(&txn);
  CHECK(after.datums == before.datums + 1); OK(dml_repo_close(&repo, NULL));
  OK(dml_repo_open_readonly(destination, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &clone, NULL));
  CHECK(clone.entries == before.entries && clone.datums == before.datums && clone.datums != after.datums);
  dml_repo_integrity integrity; OK(dml_txn_check_integrity(txn, &integrity, NULL, NULL, NULL));
  CHECK(integrity.intact_unreachable_objects == before.datums && integrity.invalid_entries == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL));
}
static void actual_unsupported_flags(const char *root) {
  static const unsigned char schema[] = {'D','M','L','1',1,0,1,0,24,0,0,0,0,0,0,0,0,0,0,0,1,0,0,0};
  char path[4096], destination[4096]; join(path, sizeof(path), root, "dupsort"); CHECK(make_directory(path) == 0);
  MDB_env *env = NULL; MDB_txn *native = NULL; MDB_dbi dbi;
  CHECK(mdb_env_create(&env) == MDB_SUCCESS); CHECK(mdb_env_open(env, path, 0, 0664) == MDB_SUCCESS);
  CHECK(mdb_txn_begin(env, NULL, 0, &native) == MDB_SUCCESS);
  CHECK(mdb_dbi_open(native, NULL, MDB_DUPSORT, &dbi) == MDB_SUCCESS);
  MDB_val key = {11, "meta/schema"}, value = {sizeof(schema), (void *)schema};
  CHECK(mdb_put(native, dbi, &key, &value, 0) == MDB_SUCCESS);
  CHECK(mdb_txn_commit(native) == MDB_SUCCESS); mdb_env_close(env);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_repo_stats stats, sentinel;
  memset(&sentinel, 0x42, sizeof(sentinel)); stats = sentinel;
  OK(dml_repo_open_readonly(path, &repo, NULL)); OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL));
  CHECK(dml_txn_stats(txn, &stats, NULL) == DML_INTEGRITY_ERROR);
  CHECK(memcmp(&stats, &sentinel, sizeof(stats)) == 0); dml_txn_abort(&txn);
  join(destination, sizeof(destination), root, "dupsort-clone");
  CHECK(dml_repo_compact(repo, destination, NULL) == DML_INTEGRITY_ERROR); check_no_data(destination);
  OK(dml_repo_close(&repo, NULL));
}
int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--writer") == 0) {
    dml_repo *writer = NULL; dml_txn *txn = NULL;
    OK(dml_repo_open(argv[2], NULL, &writer, NULL)); OK(dml_txn_begin(writer, DML_TXN_WRITE, &txn, NULL));
    (void)number(txn, atoi(argv[3])); OK(dml_txn_commit(&txn, NULL)); OK(dml_repo_close(&writer, NULL)); return 0;
  }
  CHECK(argc == 2); char path[4096], destination[4096]; join(path, sizeof(path), argv[1], "source"); seed(path);
  dml_repo *repo = NULL; dml_txn *txn = NULL; dml_repo_stats before, after;
  OK(dml_repo_open(path, NULL, &repo, NULL)); stats_failures(repo);
  uint64_t fingerprint = data_fingerprint(path); compact_failures(repo, argv[1]);
  CHECK(data_fingerprint(path) == fingerprint); aliases(repo, argv[1], path);
  cache_exclusion(repo, argv[1], path);
  CHECK(data_fingerprint(path) == fingerprint);
  snapshot_isolation(repo, argv[0], path);
  CHECK(dml_repo_compact(repo, path, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &before, NULL)); dml_txn_abort(&txn);
  join(destination, sizeof(destination), argv[1], "success"); OK(dml_repo_compact(repo, destination, NULL));
  OK(dml_repo_close(&repo, NULL)); OK(dml_repo_open_readonly(destination, &repo, NULL));
  CHECK(dml_txn_begin(repo, DML_TXN_WRITE, &txn, NULL) == DML_INVALID_STATE && txn == NULL);
  OK(dml_txn_begin(repo, DML_TXN_READ, &txn, NULL)); OK(dml_txn_stats(txn, &after, NULL));
  CHECK(after.entries == before.entries && after.datums == 3 && after.named_remotes == 1);
  dml_repo_integrity integrity; OK(dml_txn_check_integrity(txn, &integrity, NULL, NULL, NULL));
  CHECK(integrity.intact_unreachable_objects == 3 && integrity.invalid_entries == 0);
  dml_txn_abort(&txn); OK(dml_repo_close(&repo, NULL)); malformed_counts(argv[1]);
  actual_unsupported_flags(argv[1]); captured_copy(path, argv[1], argv[0]);
  puts("native repository maintenance: passed"); return 0;
}

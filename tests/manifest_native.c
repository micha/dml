#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#ifdef _WIN32
#include <io.h>
#define native_sync _commit
#else
#include <unistd.h>
#define native_sync fsync
#endif
#include "dml/dml.h"
#include "dml/manifest.h"
#include "../src/encoding.h"
#include "../src/sha256.h"
#define REQUIRE(c)                                                                                 \
  do {                                                                                             \
    if (!(c)) {                                                                                    \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);                                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)
#define OK(c) REQUIRE((c) == DML_OK)
#define SERVICE(c)                                                                                 \
  do {                                                                                             \
    dml_service_code code = (c);                                                                   \
    if (code != DML_SERVICE_OK)                                                                    \
      fprintf(stderr, "%s: %s %s\n", #c, dml_service_code_name(code), e.detail);                   \
    REQUIRE(code == DML_SERVICE_OK);                                                               \
  } while (0)
static size_t calls, fail_call, allocations, fail_allocation, live_allocations, environments;
static bool small_map, close_fault;
#ifndef _WIN32
static unsigned remove_mode;
static char leftover_path[32768];
#endif
static bool fault(void) { return ++calls == fail_call; }
void *dml_manifest_malloc(size_t n) {
  if (++allocations == fail_allocation)
    return NULL;
  void *p = malloc(n);
  if (p)
    live_allocations++;
  return p;
}
void *dml_manifest_calloc(size_t n, size_t m) {
  if (++allocations == fail_allocation)
    return NULL;
  void *p = calloc(n, m);
  if (p)
    live_allocations++;
  return p;
}
void dml_manifest_free(void *p) {
  if (p) {
    REQUIRE(live_allocations);
    live_allocations--;
  }
  free(p);
}
int dml_manifest_env_create(MDB_env **e) {
  if (fault())
    return ENOMEM;
  int c = mdb_env_create(e);
  if (!c)
    environments++;
  return c;
}
int dml_manifest_mapsize(MDB_env *e, size_t n) {
  return fault() ? EIO : mdb_env_set_mapsize(e, small_map ? 8192 : n);
}
int dml_manifest_env_open(MDB_env *e, const char *p, unsigned f, mdb_mode_t m) {
  return fault() ? EIO : mdb_env_open(e, p, f, m);
}
void dml_manifest_env_close(MDB_env *e) {
  REQUIRE(environments);
  environments--;
  mdb_env_close(e);
}
int dml_manifest_begin(MDB_env *e, MDB_txn *p, unsigned f, MDB_txn **t) {
  return fault() ? EIO : mdb_txn_begin(e, p, f, t);
}
int dml_manifest_dbi(MDB_txn *t, const char *n, unsigned f, MDB_dbi *d) {
  return fault() ? EIO : mdb_dbi_open(t, n, f, d);
}
int dml_manifest_get(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) {
  return fault() ? EIO : mdb_get(t, d, k, v);
}
int dml_manifest_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) {
  return fault() ? MDB_MAP_FULL : mdb_put(t, d, k, v, f);
}
int dml_manifest_commit(MDB_txn *t) {
  if (fault()) {
    mdb_txn_abort(t);
    return EIO;
  }
  return mdb_txn_commit(t);
}
size_t dml_manifest_fread(void *p, size_t size, size_t n, FILE *f) {
  REQUIRE(size == 1 && n <= 65536);
  size_t got = fread(p, size, n, f);
  if (got && fault()) {
    errno = EIO;
    return got - 1;
  }
  return got;
}
size_t dml_manifest_fwrite(const void *p, size_t size, size_t n, FILE *f) {
  REQUIRE(size == 1 && n <= 65536);
  if (fault()) {
    errno = ENOSPC;
    return 0;
  }
  return fwrite(p, size, n, f);
}
int dml_manifest_sync(int fd) {
  if (fault()) {
    errno = EIO;
    return -1;
  }
  return native_sync(fd);
}
int dml_manifest_fclose(FILE *file) {
  int result = fclose(file);
  if (close_fault || fault()) {
    close_fault = false;
    errno = EIO;
    return EOF;
  }
  return result;
}
int dml_manifest_remove(const char *path) {
#ifndef _WIN32
  size_t n = strlen(path);
  if ((remove_mode == 1 && strstr(path, "/.incoming-")) ||
      (remove_mode == 2 && n >= 6 && !strcmp(path + n - 6, "/index"))) {
    remove_mode = 0;
    snprintf(leftover_path, sizeof(leftover_path), "%s", path);
    errno = EACCES;
    return -1;
  }
#endif
  return remove(path);
}
static dml_bytes name(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static dml_object_id put(dml_txn *t, dml_object_input input) {
  dml_buffer b = {0};
  dml_object_id id;
  OK(dml_object_encode(&input, &b, NULL));
  OK(dml_txn_put_object(t, input.type, b.data, b.len, &id, NULL));
  dml_buffer_free(&b);
  return id;
}
static dml_object_id commit(dml_txn *t, dml_object_id tree, const dml_object_id *parents,
                            size_t n) {
  return put(t, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {parents, n}}});
}
static dml_object_id large_commit(dml_txn *t) {
  uint8_t payload[77000];
  memset(payload, 'x', sizeof(payload));
  dml_datum_input input = {.kind = DML_DATUM_BYTES, .value.bytes = {payload, sizeof(payload)}};
  dml_buffer packed = {0};
  dml_object_id datum;
  OK(dml_datum_encode(&input, &packed, NULL));
  OK(dml_txn_put_datum(t, packed.data, packed.len, &datum, NULL));
  dml_buffer_free(&packed);
  dml_object_id node =
      put(t, (dml_object_input){.type = DML_REC_NODE, .value.node = {DML_NODE_LITERAL, datum}});
  dml_object_id dag = put(t, (dml_object_input){.type = DML_REC_DAG, .value.dag = {.root = node}});
  dml_tree_entry entry = {name("large"), dag};
  dml_object_id tree = put(t, (dml_object_input){.type = DML_REC_TREE, .value.tree = {&entry, 1}});
  return commit(t, tree, NULL, 0);
}
static void absent(const char *path) {
  FILE *f = fopen(path, "rb");
  REQUIRE(!f && errno == ENOENT);
}
static void hex(const uint8_t *p, size_t n, char *out) {
  const char *digits = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2 * i] = digits[p[i] >> 4];
    out[2 * i + 1] = digits[p[i] & 15];
  }
  out[2 * n] = 0;
}
static void file_path(char out[32768], const char *parent, const char *name_) {
  REQUIRE(snprintf(out, 32768, "%s/%s", parent, name_) > 0);
}
static void staged(char out[32768], const char *directory, const char *kind,
                   const uint8_t digest[32]) {
  char value[65];
  hex(digest, 32, value);
  REQUIRE(snprintf(out, 32768, "%s/%s/%s", directory, kind, value) > 0);
}
static void write_text(const char *path, const char *text) {
  FILE *f = fopen(path, "wb");
  REQUIRE(f);
  REQUIRE(fwrite(text, 1, strlen(text), f) == strlen(text));
  REQUIRE(fclose(f) == 0);
}
static dml_service_code reader(void *context, uint8_t *buffer, size_t capacity, size_t *count,
                               dml_service_error *e) {
  (void)e;
  REQUIRE(capacity <= 65536);
  *count = fread(buffer, 1, capacity, context);
  return DML_SERVICE_OK;
}
static void unchanged(const dml_manifest_info *out) {
  static const dml_manifest_info zero;
  REQUIRE(memcmp(out, &zero, sizeof(*out)) == 0);
}
static dml_service_code action(const char *operation, dml_txn *t, const dml_export_options *options,
                               const char *manifest_path, const char *source_directory,
                               const char *target_directory, const char *output, const char *parent,
                               size_t fail_operation, size_t fail_alloc, size_t *operation_count,
                               size_t *allocation_count) {
  dml_service_error e = {0};
  dml_manifest *m = NULL;
  SERVICE(dml_manifest_open(manifest_path, NULL, &m, &e));
  dml_capture_result *captured = calloc(1, sizeof(*captured));
  REQUIRE(captured);
  dml_manifest_info info = {0};
  dml_repo_stats before = {0}, after = {0};
  OK(dml_txn_stats(t, &before, NULL));
  calls = allocations = 0;
  fail_call = fail_operation;
  fail_allocation = fail_alloc;
  dml_service_code code;
  if (!strcmp(operation, "assemble"))
    code = dml_manifest_assemble(m, source_directory, output, parent, &e);
  else if (!strcmp(operation, "inventory"))
    code = dml_manifest_inventory(t, m, target_directory, parent, &e);
  else if (!strcmp(operation, "union")) {
    const char *paths[] = {manifest_path};
    code = dml_manifest_union(paths, 1, source_directory, output, parent, &info, &e);
  } else
    code = dml_manifest_capture(t, target_directory, parent, options, true, captured, &e);
  *operation_count = calls;
  *allocation_count = allocations;
  fail_call = fail_allocation = 0;
  OK(dml_txn_stats(t, &after, NULL));
  REQUIRE(!memcmp(&before, &after, sizeof(before)));
  if (code != DML_SERVICE_OK) {
    unchanged(&info);
    static const dml_capture_result empty;
    REQUIRE(!memcmp(captured, &empty, sizeof(empty)));
    absent(output);
  } else {
    if (!strcmp(operation, "assemble") || !strcmp(operation, "union"))
      REQUIRE(remove(output) == 0);
  }
  dml_manifest_close(m);
  free(captured);
  REQUIRE(!environments && !live_allocations);
  return code;
}
int main(int argc, char **argv) {
  REQUIRE(argc == 3);
  const char *parent = argv[1], *variant = argv[2];
  dml_service_error e = {0};
  char repo_path[32768], stream[32768], manifest[32768], directory[32768], assembled[32768],
      union_path[32768];
  file_path(repo_path, parent, "repo");
  file_path(stream, parent, "source.dmll");
  file_path(manifest, parent, "manifest");
  file_path(directory, parent, "data");
  file_path(assembled, parent, "assembled.dmll");
  file_path(union_path, parent, "union");
  dml_repo_options ro = {.create = true, .map_size = 64u * 1024u * 1024u};
  dml_repo *repo = NULL;
  dml_txn *t = NULL;
  OK(dml_repo_open(repo_path, &ro, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &t, NULL));
  dml_object_id tree = put(t, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id base = commit(t, tree, NULL, 0), left = commit(t, tree, &base, 1);
  dml_object_id parents[] = {base, left};
  dml_object_id merge = commit(t, tree, parents, 2), other = commit(t, tree, &left, 1);
  dml_object_id large = large_commit(t);
  OK(dml_txn_ref_create(t, name("main"), &merge, NULL));
  OK(dml_txn_commit(&t, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &t, NULL));
  dml_repo_stats original_stats = {0};
  OK(dml_txn_stats(t, &original_stats, NULL));
  dml_object_id roots[] = {merge, other};
  dml_export_options options = {.roots = roots, .root_count = 2};
  dml_export_result exported = {0};
  SERVICE(dml_txn_export_file(t, stream, parent, &options, &exported, &e));
  small_map = !strcmp(variant, "small-map");
  calls = allocations = 0;
  dml_manifest_info info = {0};
  dml_service_code code = dml_manifest_split(stream, directory, manifest, parent, &info, &e);
  if (strcmp(variant, "full") && strcmp(variant, "memory")) {
    REQUIRE(code != DML_SERVICE_OK);
    unchanged(&info);
    absent(manifest);
    REQUIRE(!environments && !live_allocations);
    dml_txn_abort(&t);
    OK(dml_repo_close(&repo, NULL));
    puts("native manifest reduced bound: passed");
    return 0;
  }
  if (code != DML_SERVICE_OK)
    fprintf(stderr, "split: %s %s\n", dml_service_code_name(code), e.detail);
  REQUIRE(code == DML_SERVICE_OK);
  size_t baseline_calls = calls, baseline_allocations = allocations;
  REQUIRE(info.root_count == 2 && info.record_count == 5 &&
          !memcmp(info.stream_sha256, exported.sha256, 32));
  dml_manifest *m = NULL;
  SERVICE(dml_manifest_open(manifest, info.manifest_sha256, &m, &e));
  dml_manifest_info copied = {0};
  SERVICE(dml_manifest_get_info(m, &copied, &e));
  REQUIRE(!memcmp(&copied, &info, sizeof(info)));
  dml_manifest *missing = NULL;
  REQUIRE(dml_manifest_open(assembled, NULL, &missing, &e) == DML_SERVICE_NOT_FOUND);
  REQUIRE(missing == NULL && e.cause == DML_NOT_FOUND);
  /* Bad output contracts reject before file/iterator/repository side effects. */
  REQUIRE(dml_manifest_get_info(m, &copied, &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_manifest_get_info(m, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_manifest_get_info(m, (dml_manifest_info *)m, &e) == DML_SERVICE_INVALID_ARGUMENT);
  copied = (dml_manifest_info){0};
  REQUIRE(dml_manifest_get_info(m, &copied, (dml_service_error *)m) ==
          DML_SERVICE_INVALID_ARGUMENT);
  unchanged(&copied);
  dml_service_error saved_error = e;
  REQUIRE(dml_manifest_get_info(m, (dml_manifest_info *)&e, &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(!memcmp(&e, &saved_error, sizeof(e)));
  bool guard_has = false;
  dml_manifest_row guard_row = {.size = 1};
  REQUIRE(dml_manifest_next(m, &guard_has, &guard_row, &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(guard_row.size == 1 && !guard_has);
  guard_row = (dml_manifest_row){0};
  guard_has = true;
  REQUIRE(dml_manifest_next(m, &guard_has, &guard_row, &e) == DML_SERVICE_INVALID_ARGUMENT);
  guard_has = false;
  REQUIRE(dml_manifest_next(m, (bool *)&guard_row, &guard_row, &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_manifest_next(m, &guard_has, (dml_manifest_row *)m, &e) ==
          DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_manifest_split(stream, directory, assembled, parent, &info, &e) ==
          DML_SERVICE_INVALID_ARGUMENT);
  absent(assembled);
  REQUIRE(dml_manifest_split(stream, directory, assembled, parent, (dml_manifest_info *)stream,
                             &e) == DML_SERVICE_INVALID_ARGUMENT);
  absent(assembled);
  dml_manifest *dirty = m;
  REQUIRE(dml_manifest_open(manifest, NULL, &dirty, &e) == DML_SERVICE_INVALID_ARGUMENT &&
          dirty == m);
  REQUIRE(dml_manifest_open(manifest, info.manifest_sha256, (dml_manifest **)info.manifest_sha256,
                            &e) == DML_SERVICE_INVALID_ARGUMENT);
  REQUIRE(dml_manifest_inventory(t, m, directory, parent, (dml_service_error *)t) ==
          DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_manifest_get_info(m, &copied, &e));
  size_t rows = 0;
  while (1) {
    bool has = false;
    dml_manifest_row row = {0};
    SERVICE(dml_manifest_next(m, &has, &row, &e));
    if (!has)
      break;
    rows++;
    char p[32768];
    staged(p, directory, "pieces", row.sha256);
    SERVICE(dml_manifest_check_piece(p, &row, &e));
  }
  REQUIRE(rows == 5);
  SERVICE(dml_manifest_assemble(m, directory, assembled, parent, &e));
  REQUIRE(remove(assembled) == 0);
  SERVICE(dml_manifest_inventory(t, m, directory, parent, &e));
  dml_manifest_close(m);
  m = NULL;
  FILE *f = fopen(manifest, "rb");
  REQUIRE(f);
  copied = (dml_manifest_info){0};
  calls = allocations = 0;
  fail_allocation = 1;
  SERVICE(dml_manifest_validate_reader(reader, f, info.manifest_sha256, &copied, &e));
  fail_allocation = 0;
  REQUIRE(calls == 0 && allocations == 0);
  REQUIRE(!memcmp(&copied, &info, sizeof(info)));
  REQUIRE(fclose(f) == 0);
  dml_capture_result *capture = calloc(1, sizeof(*capture));
  REQUIRE(capture);
  SERVICE(dml_manifest_capture(t, directory, parent, &options, true, capture, &e));
  REQUIRE(capture->per_root_count == 2 &&
          !memcmp(capture->union_manifest.manifest_sha256, info.manifest_sha256, 32));
  char pointers[2][32768];
  const char *paths[2] = {pointers[0], pointers[1]};
  for (size_t i = 0; i < 2; i++) {
    dml_export_result one = {0};
    dml_export_options o = {.roots = &capture->per_root[i].roots[0], .root_count = 1};
    SERVICE(dml_txn_export_file(t, assembled, parent, &o, &one, &e));
    REQUIRE(!memcmp(one.sha256, capture->per_root[i].stream_sha256, 32));
    REQUIRE(remove(assembled) == 0);
    staged(pointers[i], directory, "manifests", capture->per_root[i].manifest_sha256);
  }
  dml_manifest_info union_info = {0};
  SERVICE(dml_manifest_union(paths, 2, directory, union_path, parent, &union_info, &e));
  REQUIRE(!memcmp(union_info.manifest_sha256, info.manifest_sha256, 32));
  REQUIRE(remove(union_path) == 0);
  union_info = (dml_manifest_info){0};
  SERVICE(dml_manifest_union(NULL, 0, directory, union_path, parent, &union_info, &e));
  REQUIRE(union_info.record_count == 0 && union_info.root_count == 0 &&
          union_info.total_bytes == 24);
  REQUIRE(remove(union_path) == 0);
  /* Inventory owns the bounded writer even for records spanning copy blocks. */
  char large_data[32768], large_inventory[32768], large_manifest[32768];
  file_path(large_data, parent, "large-data");
  file_path(large_inventory, parent, "large-inventory");
  dml_capture_result *large_capture = calloc(1, sizeof(*large_capture));
  REQUIRE(large_capture);
  dml_export_options large_options = {.roots = &large, .root_count = 1};
  SERVICE(dml_manifest_capture(t, large_data, parent, &large_options, false, large_capture, &e));
  REQUIRE(large_capture->union_manifest.record_count == 5 &&
          large_capture->union_manifest.total_bytes > 65536);
  staged(large_manifest, large_data, "manifests", large_capture->union_manifest.manifest_sha256);
  SERVICE(dml_manifest_open(large_manifest, NULL, &m, &e));
  SERVICE(dml_manifest_inventory(t, m, large_inventory, parent, &e));
  SERVICE(dml_manifest_assemble(m, large_inventory, assembled, parent, &e));
  REQUIRE(remove(assembled) == 0);
  dml_manifest_close(m);
  m = NULL;
  free(large_capture);
  /* Digest-valid metadata cannot conceal a wrong typed ID, root or record. */
  SERVICE(dml_manifest_open(manifest, NULL, &m, &e));
  bool has = false;
  dml_manifest_row row = {0};
  SERVICE(dml_manifest_next(m, &has, &row, &e));
  dml_manifest_close(m);
  m = NULL;
  char piece[32768];
  staged(piece, directory, "pieces", row.sha256);
  dml_manifest_row wrong = row;
  wrong.id.bytes[0] ^= 1;
  REQUIRE(dml_manifest_check_piece(piece, &wrong, &e) != DML_SERVICE_OK);
  wrong = row;
  wrong.kind = DML_REC_COMMIT;
  REQUIRE(dml_manifest_check_piece(piece, &wrong, &e) != DML_SERVICE_OK);
  /* Actual local inventory can rematerialize absent pieces in one snapshot. */
  REQUIRE(remove(piece) == 0);
  REQUIRE(dml_manifest_check_piece(piece, &row, &e) == DML_SERVICE_INTEGRITY_ERROR);
  REQUIRE(e.cause == DML_INTEGRITY_ERROR);
  SERVICE(dml_manifest_open(manifest, NULL, &m, &e));
  SERVICE(dml_manifest_inventory(t, m, directory, parent, &e));
  dml_manifest_close(m);
  m = NULL;
  SERVICE(dml_manifest_check_piece(piece, &row, &e));
  /* A corrupt immutable existing entry is never silently repaired. */
  f = fopen(piece, "r+b");
  REQUIRE(f);
  REQUIRE(fputc(0, f) != EOF);
  REQUIRE(fclose(f) == 0);
  SERVICE(dml_manifest_open(manifest, NULL, &m, &e));
  REQUIRE(dml_manifest_assemble(m, directory, assembled, parent, &e) != DML_SERVICE_OK);
  absent(assembled);
  dml_manifest_close(m);
  m = NULL;
  REQUIRE(remove(piece) == 0);
  SERVICE(dml_manifest_open(manifest, NULL, &m, &e));
  SERVICE(dml_manifest_inventory(t, m, directory, parent, &e));
  dml_manifest_close(m);
  const char *invalid[] = {
      "DMLM 1 0 0 24 0000000000000000000000000000000000000000000000000000000000000000\nextra\n",
      "DMLM 1 00 0 24 0000000000000000000000000000000000000000000000000000000000000000\n",
      "DMLM 2 0 0 24 0000000000000000000000000000000000000000000000000000000000000000\n",
      "DMLM 1 0 0 25 0000000000000000000000000000000000000000000000000000000000000000\n",
      "DMLM 1 0 1 24 0000000000000000000000000000000000000000000000000000000000000000\n"};
  for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
    write_text(union_path, invalid[i]);
    m = NULL;
    REQUIRE(dml_manifest_open(union_path, NULL, &m, &e) != DML_SERVICE_OK && m == NULL);
    REQUIRE(remove(union_path) == 0);
  }
  /* Internal owned-close errors are retained without replacing parse failure. */
  write_text(union_path, invalid[2]);
  m = NULL;
  close_fault = true;
  REQUIRE(dml_manifest_open(union_path, NULL, &m, &e) == DML_SERVICE_INTEGRITY_ERROR && m == NULL);
  REQUIRE(e.cleanup_native_code == EIO && e.cause == DML_INTEGRITY_ERROR);
  REQUIRE(remove(union_path) == 0);
#ifndef _WIN32
  char cleanup_directory[32768];
  file_path(cleanup_directory, parent, "cleanup-stage");
  info = (dml_manifest_info){0};
  remove_mode = 1;
  REQUIRE(dml_manifest_split(stream, cleanup_directory, assembled, parent, &info, &e) ==
          DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(e.cleanup_native_code == EACCES);
  unchanged(&info);
  absent(assembled);
  REQUIRE(remove(leftover_path) == 0);
  info = (dml_manifest_info){0};
  remove_mode = 2;
  REQUIRE(dml_manifest_split(stream, directory, assembled, parent, &info, &e) ==
          DML_SERVICE_RESOURCE_ERROR);
  REQUIRE(e.cleanup_native_code == EACCES);
  unchanged(&info);
  absent(assembled);
  REQUIRE(remove(leftover_path) == 0);
  char *slash = strrchr(leftover_path, '/');
  REQUIRE(slash);
  *slash = 0;
  REQUIRE(rmdir(leftover_path) == 0);
#endif
  REQUIRE(!environments && !live_allocations);
  if (!strcmp(variant, "full")) {
    /* Fresh staging per attempt preserves the same complete injection path. */
    REQUIRE(remove(manifest) == 0);
    for (size_t i = 1; i <= baseline_calls; i++) {
      char target[32768];
      REQUIRE(snprintf(target, sizeof(target), "%s/fault-%zu", parent, i) > 0);
      calls = allocations = 0;
      fail_call = i;
      info = (dml_manifest_info){0};
      code = dml_manifest_split(stream, target, manifest, parent, &info, &e);
      fail_call = 0;
      REQUIRE(code != DML_SERVICE_OK);
      unchanged(&info);
      absent(manifest);
      REQUIRE(!environments && !live_allocations);
    }
    for (size_t i = 1; i <= baseline_allocations; i++) {
      char target[32768];
      REQUIRE(snprintf(target, sizeof(target), "%s/allocation-%zu", parent, i) > 0);
      calls = allocations = 0;
      fail_allocation = i;
      info = (dml_manifest_info){0};
      code = dml_manifest_split(stream, target, manifest, parent, &info, &e);
      fail_allocation = 0;
      REQUIRE(code != DML_SERVICE_OK);
      unchanged(&info);
      absent(manifest);
      REQUIRE(!environments && !live_allocations);
    }
    printf("native manifest split faults: %zu operation and %zu allocation points passed\n",
           baseline_calls, baseline_allocations);
    info = (dml_manifest_info){0};
    SERVICE(dml_manifest_split(stream, directory, manifest, parent, &info, &e));
    const char *operations[] = {"assemble", "inventory", "union", "capture"};
    for (size_t operation = 0; operation < 4; operation++) {
      char target[32768];
      size_t ncall = 0, nalloc = 0, ignored_calls = 0, ignored_alloc = 0;
      REQUIRE(snprintf(target, sizeof(target), "%s/%s-base", parent, operations[operation]) > 0);
      REQUIRE(action(operations[operation], t, &options, manifest, directory, target, assembled,
                     parent, 0, 0, &ncall, &nalloc) == DML_SERVICE_OK);
      for (size_t i = 1; i <= ncall; i++) {
        REQUIRE(snprintf(target, sizeof(target), "%s/%s-fault-%zu", parent, operations[operation],
                         i) > 0);
        dml_service_code status =
            action(operations[operation], t, &options, manifest, directory, target, assembled,
                   parent, i, 0, &ignored_calls, &ignored_alloc);
        if (status == DML_SERVICE_OK)
          fprintf(stderr, "%s operation %zu unexpectedly succeeded\n", operations[operation], i);
        REQUIRE(status != DML_SERVICE_OK);
      }
      for (size_t i = 1; i <= nalloc; i++) {
        REQUIRE(snprintf(target, sizeof(target), "%s/%s-allocation-%zu", parent,
                         operations[operation], i) > 0);
        REQUIRE(action(operations[operation], t, &options, manifest, directory, target, assembled,
                       parent, 0, i, &ignored_calls, &ignored_alloc) != DML_SERVICE_OK);
      }
      printf("native manifest %s faults: %zu operation and %zu allocation points passed\n",
             operations[operation], ncall, nalloc);
    }
  }
  dml_repo_stats final_stats = {0};
  OK(dml_txn_stats(t, &final_stats, NULL));
  REQUIRE(!memcmp(&original_stats, &final_stats, sizeof(final_stats)));
  dml_object_id main_tip;
  OK(dml_txn_ref_get(t, name("main"), &main_tip, NULL));
  REQUIRE(!memcmp(main_tip.bytes, merge.bytes, 16));
  free(capture);
  dml_txn_abort(&t);
  OK(dml_repo_close(&repo, NULL));
  puts("native manifest codec/capture/inventory: passed");
  return 0;
}

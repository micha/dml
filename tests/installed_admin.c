/* Installed public-only offline administration: deliberately no Python/LMDB. */
#include <dml/admin.h>
#include <dml/dml.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define make_directory(p) _mkdir(p)
#define remove_directory(p) _rmdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#define make_directory(p) mkdir((p), 0700)
#define remove_directory(p) rmdir(p)
#endif
#define HASH "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define ID "0123456789abcdef0123456789abcdef"
#define INTENT "{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":{\"backend\":\"plugin\",\"label\":\"x\"},\"operation_id\":\"installed-admin\",\"updates\":[{\"kind\":\"head\",\"name\":\"main\",\"op\":\"put\",\"expected\":null,\"target\":\"" ID "\"}],\"roots\":[\"" ID "\"],\"pointers\":[{\"ref_kind\":\"head\",\"root\":\"" ID "\",\"stream_sha256\":\"" HASH "\",\"manifest_sha256\":\"" HASH "\"}],\"stream_sha256\":\"" HASH "\",\"manifest_sha256\":\"" HASH "\",\"local\":null}"
static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static char *joined(const char *path, const char *name) {
  size_t size = strlen(path) + strlen(name) + 2;
  char *out = malloc(size); assert(out);
  snprintf(out, size, "%s/%s", path, name); return out;
}
static void write_file(const char *path, const char *value) {
  FILE *f = fopen(path, "wb"); assert(f);
  assert(fwrite(value, 1, strlen(value), f) == strlen(value)); assert(!fclose(f));
}
static dml_admin_handle *inspect(const char *path, dml_admin_kind kind, char token[65], const char *expected) {
  dml_admin_handle *handle = NULL; dml_buffer report = {0}; dml_service_error error = {0};
  assert(dml_admin_inspect(path, kind, &handle, &error) == DML_SERVICE_OK && handle);
  assert(dml_admin_report_copy(handle, &report, &error) == DML_SERVICE_OK);
  char *text = malloc(report.len + 1); assert(text);
  memcpy(text, report.data, report.len); text[report.len] = 0;
  assert(strstr(text, expected));
  char *start = strstr(text, "\"token\":\""); assert(start);
  start += strlen("\"token\":\""); assert(strlen(start) >= 65 && start[64] == '"');
  memcpy(token, start, 64); token[64] = 0;
  free(text); dml_buffer_free(&report); return handle;
}
static void staging(const char *root) {
  char *repo = joined(root, "repository"); assert(!make_directory(repo));
  char *marker = joined(repo, "data.mdb"); write_file(marker, "ordinary marker, not an LMDB environment");
  char *sidecar = joined(repo, ".dml-incremental-sync-v1"); assert(!make_directory(sidecar));
  char *pieces = joined(sidecar, "pieces"); assert(!make_directory(pieces));
  char *incoming = joined(pieces, ".incoming-abcdefgh"); write_file(incoming, "partial");
  char token[65]; dml_admin_handle *handle = inspect(repo, DML_ADMIN_STAGING, token,
      "\"profile\":\"dml-external-staging-admin-v1\"");
  dml_service_error error = {0}; dml_admin_cleanup_result removed = {0};
  dml_buffer plan = {0};
  assert(dml_admin_plan_copy(handle, &plan, &error) == DML_SERVICE_OK);
  const char expected_plan[] = "{\"directories\":[],\"files\":[\"pieces/.incoming-abcdefgh\"]}";
  assert(plan.len == strlen(expected_plan) && !memcmp(plan.data, expected_plan, plan.len));
  dml_buffer_free(&plan);
  assert(dml_admin_cleanup(handle, token, false, false, &removed, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(!removed.removed_files && !removed.reinspection_required);
  assert(dml_admin_cleanup(handle, token, true, false, &removed, &error) == DML_SERVICE_OK);
  assert(removed.removed_files == 1 && removed.removed_bytes == 7 && !removed.removed_directories);
  dml_admin_destroy(handle);
  assert(!remove_directory(pieces)); assert(!remove_directory(sidecar));
  FILE *f = fopen(marker, "rb"); assert(f && fgetc(f) == 'o'); assert(!fclose(f));
  assert(!remove(marker)); assert(!remove_directory(repo));
  free(incoming); free(pieces); free(sidecar); free(marker); free(repo);
}
static void caller(const char *root, unsigned classification) {
  static const char *names[] = {"paused", "pre_mutation_failed", "outcome_unknown", "completed"};
  char *path = joined(root, names[classification]); assert(!make_directory(path));
  dml_operation_handle *operation = NULL; dml_service_error error = {0};
  assert(dml_operation_create(path, bytes(INTENT), &operation, &error) == DML_SERVICE_OK);
  if (classification == 1) assert(dml_operation_pre_mutation_failed(operation, &error) == DML_SERVICE_OK);
  if (classification >= 2) {
    assert(dml_operation_bind(operation, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_OK);
    assert(dml_operation_attempt(operation, &error) == DML_SERVICE_OK);
    assert(dml_operation_unknown(operation, &error) == DML_SERVICE_OK);
  }
  if (classification == 3) {
    assert(dml_operation_acknowledge(operation, &error) == DML_SERVICE_OK);
    assert(dml_operation_complete(operation, &error) == DML_SERVICE_OK);
  }
  dml_operation_destroy(operation);
  char token[65], expected[96]; snprintf(expected, sizeof(expected), "\"classification\":\"%s\"", names[classification]);
  dml_admin_handle *handle = inspect(path, DML_ADMIN_CALLER_STATE, token, expected);
  dml_admin_cleanup_result removed = {0}; bool unresolved = classification == 0 || classification == 2;
  if (unresolved) assert(dml_admin_cleanup(handle, token, false, false, &removed, &error) == DML_SERVICE_CONFLICT);
  assert(dml_admin_cleanup(handle, token, false, unresolved, &removed, &error) == DML_SERVICE_OK);
  assert(removed.removed_states == 1 && removed.removed_files >= 3 && removed.removed_bytes);
  dml_admin_destroy(handle); free(path);
}
#include "packed_admin_cases.h"
int main(int argc, char **argv) {
  assert(argc == 2 && !make_directory(argv[1]));
  packed_admin_contract(argv[1]);
  staging(argv[1]);
  for (unsigned i = 0; i < 4; ++i) caller(argv[1], i);
  assert(!remove_directory(argv[1]));
  puts("Installed native staging and caller-state inspection/guarded cleanup passed.");
  return 0;
}

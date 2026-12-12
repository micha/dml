#include <stdlib.h>
#include <stdint.h>

static size_t allocation_count, fail_at;
void *dml_operation_test_malloc(size_t n) {
  if (++allocation_count == fail_at) return NULL;
  return malloc(n);
}
void *dml_operation_test_realloc(void *p, size_t n) {
  if (++allocation_count == fail_at) return NULL;
  return realloc(p, n);
}
#define main operation_contract
#include "installed_operation.c"
#undef main

static void allocation_sweep(dml_operation_document kind, const char *input) {
  allocation_count = 0;
  dml_service_error error = {0}; dml_buffer out = {0};
  assert(dml_operation_canonicalize(kind, bytes(input), false, &out, &error) == DML_SERVICE_OK);
  size_t count = allocation_count;
  assert(count > 0);
  dml_buffer_free(&out);
  for (size_t i = 1; i <= count; i++) {
    allocation_count = 0; fail_at = i;
    assert(dml_operation_canonicalize(kind, bytes(input), false, &out, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!out.data && !out.len && error.cause == DML_OUT_OF_MEMORY);
  }
  fail_at = 0;
}

int main(int argc, char **argv) {
  if (argc > 1) return operation_contract(argc, argv);
  operation_contract(argc, argv);
  allocation_sweep(DML_OPERATION_INTENT, INTENT);
  allocation_sweep(DML_OPERATION_RECEIPT, "{\"intent\":" INTENT ",\"created_at\":1}");
  allocation_sweep(DML_OPERATION_SEAL, "{\"profile\":\"dml-operation-seal-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\"}");
  allocation_sweep(DML_OPERATION_BINDING, "{\"profile\":\"dml-operation-binding-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\",\"receiver_identity\":\"" HASH "\",\"destination_identity\":null}");
  allocation_sweep(DML_OPERATION_STATE, "{\"profile\":\"dml-operation-state-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\",\"stage\":\"paused\"}");
#ifdef _WIN32
#define PATH "C:/repository"
#else
#define PATH "/repository"
#endif
  static const char local[] = "{\"repository\":\"" PATH "\",\"repository_identity\":\"posix:" HASH "\",\"remote_name\":\"origin\",\"definition\":{\"backend\":\"plugin\",\"target\":{\"label\":\"x\"}},\"tracking_expected\":[{\"kind\":\"head\",\"name\":\"main\",\"expected\":null}],\"owned_directory\":{\"path\":\"" PATH "\",\"identity\":\"posix:" HASH "\"}}}";
  size_t prefix = strlen(INTENT) - strlen("null}");
  char *named = malloc(prefix + sizeof(local));
  assert(named);
  memcpy(named, INTENT, prefix); memcpy(named + prefix, local, sizeof(local));
  allocation_sweep(DML_OPERATION_INTENT, named);
  free(named);
  dml_service_error error = {0}; dml_buffer out = {0};
  uint8_t digest[32], sentinel[32];
  memset(sentinel, 0xa5, sizeof(sentinel));
  allocation_count = 0;
  assert(dml_operation_digest(bytes(INTENT), digest, &error) == DML_SERVICE_OK);
  size_t digest_count = allocation_count;
  for (size_t i = 1; i <= digest_count; i++) {
    allocation_count = 0; fail_at = i;
    memcpy(digest, sentinel, sizeof(digest));
    assert(dml_operation_digest(bytes(INTENT), digest, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!memcmp(digest, sentinel, sizeof(digest)));
  }
  fail_at = 0;
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), false, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_operation_digest(bytes(INTENT), NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), false, &out, NULL) == DML_SERVICE_OK);
  dml_buffer_free(&out);
  dml_service_error error_copy = error;
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, (dml_bytes){(uint8_t *)&error, sizeof(error)}, false,
      &out, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(!memcmp(&error, &error_copy, sizeof(error)) && !out.data && !out.len);
  union { dml_buffer out; dml_service_error error; } shared = {0};
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), false, &shared.out, &shared.error) == DML_SERVICE_INVALID_ARGUMENT);
  uint8_t *oversized = malloc(DML_OPERATION_MAX_SIZE + 1);
  assert(oversized);
  memset(oversized, ' ', DML_OPERATION_MAX_SIZE + 1);
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT,
      (dml_bytes){oversized, DML_OPERATION_MAX_SIZE + 1}, false, &out, &error) == DML_SERVICE_INVALID_BOUNDS);
  free(oversized);
  dml_buffer occupied = {(uint8_t *)(uintptr_t)1, 4};
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), false, &occupied, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(occupied.data == (uint8_t *)(uintptr_t)1 && occupied.len == 4);
  union { dml_buffer out; uint8_t input[sizeof(dml_buffer)]; } alias = {0};
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT,
      (dml_bytes){alias.input, sizeof(alias.input)}, false, &alias.out, &error) == DML_SERVICE_INVALID_ARGUMENT);
  uint8_t hash[32] = {0};
  assert(dml_operation_digest((dml_bytes){hash, sizeof(hash)}, hash, &error) == DML_SERVICE_INVALID_ARGUMENT);
  return 0;
}

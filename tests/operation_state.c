#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>

static size_t allocation_count, fail_at;
static const char *fault_stage;
static size_t fault_at, fault_count;
void *dml_operation_state_test_malloc(size_t n) {
  if (++allocation_count == fail_at) return NULL;
  return malloc(n);
}
int dml_operation_state_test_fault(const char *stage) {
  if (fault_stage && !strcmp(stage, fault_stage) && ++fault_count == fault_at) return 1;
  return 0;
}
#define main operation_contract
#include "installed_operation.c"
#undef main

typedef dml_service_code (*action)(dml_operation_handle *, dml_service_error *);
static void reset(void) { allocation_count = fail_at = fault_at = fault_count = 0; fault_stage = NULL; }
static dml_operation_handle *fresh(char path[128], unsigned phase) {
  reset(); state_directory(path); dml_operation_handle *h = NULL; dml_service_error error = {0};
  assert(dml_operation_create(path, bytes(INTENT), &h, &error) == DML_SERVICE_OK);
  if (phase >= 1) assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_OK);
  if (phase >= 2) assert(dml_operation_attempt(h, &error) == DML_SERVICE_OK);
  if (phase >= 3) assert(dml_operation_unknown(h, &error) == DML_SERVICE_OK);
  if (phase >= 4) assert(dml_operation_acknowledge(h, &error) == DML_SERVICE_OK);
  reset(); return h;
}
static void dispose(const char *path, dml_operation_handle *h) {
  reset(); dml_operation_destroy(h); delete_state(path);
}
static void loadable(const char *path) {
  reset(); dml_service_error error = {0}; dml_operation_handle *h = NULL;
  assert(dml_operation_load(path, &h, &error) == DML_SERVICE_OK);
  (void)state_info(h); dml_operation_destroy(h);
}
static void action_allocations(action act, unsigned phase) {
  char path[128]; dml_service_error error = {0};
  dml_operation_handle *h = fresh(path, phase);
  assert(act(h, &error) == DML_SERVICE_OK);
  size_t count = allocation_count; assert(count); dispose(path, h);
  for (size_t i = 1; i <= count; i++) {
    h = fresh(path, phase); fail_at = i;
    assert(act(h, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(error.cause == DML_OUT_OF_MEMORY);
    loadable(path); dispose(path, h);
  }
}
static void creation_allocations(void) {
  char path[128]; state_directory(path); dml_operation_handle *h = NULL; dml_service_error error = {0};
  reset(); assert(dml_operation_create(path, bytes(INTENT), &h, &error) == DML_SERVICE_OK);
  size_t count = allocation_count; assert(count); dispose(path, h); h = NULL;
  for (size_t i = 1; i <= count; i++) {
    state_directory(path); reset(); fail_at = i;
    dml_service_code creation = dml_operation_create(path, bytes(INTENT), &h, &error);
    if (creation != DML_SERVICE_RESOURCE_ERROR) fprintf(stderr, "create allocation %zu/%zu: %d %s\n", i, count, creation, error.detail);
    assert(creation == DML_SERVICE_RESOURCE_ERROR);
    assert(!h && error.cause == DML_OUT_OF_MEMORY);
    reset(); dml_service_code code = dml_operation_load(path, &h, &error);
    /* Pre-first-install is untouched; later prefixes are incomplete or valid. */
    assert(code == DML_SERVICE_OK || code == DML_SERVICE_INTEGRITY_ERROR);
    if (h) dml_operation_destroy(h);
    h = NULL; delete_state(path);
  }
}
static void load_allocations(void) {
  char path[128]; dml_operation_handle *h = fresh(path, 4), *loaded = NULL;
  dml_service_error error = {0};
  assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_OK);
  size_t count = allocation_count; dml_operation_destroy(loaded); loaded = NULL;
  for (size_t i = 1; i <= count; i++) {
    reset(); fail_at = i;
    assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!loaded);
  }
  reset(); loadable(path); dispose(path, h);
}
static void binding_allocations(void) {
  char path[128]; dml_operation_handle *h = fresh(path, 0); dml_service_error error = {0};
  assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_OK);
  size_t count = allocation_count; dispose(path, h);
  for (size_t i = 1; i <= count; i++) {
    h = fresh(path, 0); fail_at = i;
    assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_RESOURCE_ERROR);
    loadable(path); dispose(path, h);
  }
}
static void faults(action act, unsigned phase) {
  const char *stages[] = {"write", "file-fsync", "rename", "post-rename", "directory-fsync"};
  for (size_t s = 0; s < sizeof(stages)/sizeof(*stages); s++) {
    char path[128]; dml_operation_handle *h = fresh(path, phase); dml_service_error error = {0};
    fault_stage = stages[s]; fault_at = SIZE_MAX;
    assert(act(h, &error) == DML_SERVICE_OK);
    size_t count = fault_count; assert(count); dispose(path, h);
    for (size_t i = 1; i <= count; i++) {
      h = fresh(path, phase); fault_stage = stages[s]; fault_at = i;
      assert(act(h, &error) == DML_SERVICE_RESOURCE_ERROR);
      loadable(path); dispose(path, h);
    }
  }
}
static void creation_faults(void) {
  const char *stages[] = {"write", "file-fsync", "rename", "post-rename", "directory-fsync"};
  for (size_t s = 0; s < sizeof(stages)/sizeof(*stages); s++) for (size_t i = 1; i <= 4; i++) {
    char path[128]; state_directory(path); dml_operation_handle *h = NULL; dml_service_error error = {0};
    reset(); fault_stage = stages[s]; fault_at = i;
    assert(dml_operation_create(path, bytes(INTENT), &h, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!h); reset();
    dml_service_code code = dml_operation_load(path, &h, &error);
    assert(code == DML_SERVICE_OK || code == DML_SERVICE_INTEGRITY_ERROR);
    dml_operation_destroy(h); delete_state(path);
  }
}
static void copy_state(const char *from, const char *to) {
  const char *names[] = {"identity.json", "intent.json", "seal.json", "binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"};
  for (size_t i = 0; i < sizeof(names)/sizeof(*names); i++) {
    char p[256]; snprintf(p, sizeof(p), "%s/%s", from, names[i]);
    FILE *f = fopen(p, "rb"); if (!f) { assert(errno == ENOENT); continue; }
    uint8_t b[DML_OPERATION_MAX_SIZE]; size_t n = fread(b, 1, sizeof(b), f); assert(!ferror(f)); fclose(f);
    write_artifact(to, names[i], (dml_bytes){b, n});
  }
}
static void identity_and_tamper(void) {
  char path[128], copied[128], moved[256]; dml_service_error error = {0};
  dml_operation_handle *h = fresh(path, 4), *loaded = NULL;
  state_directory(copied); copy_state(path, copied);
  assert(dml_operation_load(copied, &loaded, &error) == DML_SERVICE_CONFLICT && !loaded);
#ifndef _WIN32
  snprintf(moved, sizeof(moved), "%s-moved", path);
  assert(!rename(path, moved)); assert(!mkdir_mode(path)); copy_state(moved, path);
  dml_operation_info info = {0};
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_CONFLICT && !info.attempted);
  assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_CONFLICT && !loaded);
  delete_state(path); assert(!rename(moved, path));
  loadable(path);
  char link[256]; snprintf(link, sizeof(link), "%s-link", path);
  assert(!symlink(path, link));
  dml_buffer identity = {0};
  assert(dml_operation_path_identity(link, false, &identity, &error) == DML_SERVICE_INTEGRITY_ERROR && !identity.data);
  assert(!remove(link));
#else
  (void)moved;
#endif
  dispose(path, h); delete_state(copied);
  const char *artifacts[] = {"identity.json", "intent.json", "seal.json", "binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"};
  for (size_t i = 0; i < sizeof(artifacts)/sizeof(*artifacts); i++) {
    h = fresh(path, 4);
    if (i == 6) assert(dml_operation_complete(h, &error) == DML_SERVICE_OK);
    write_artifact(path, artifacts[i], bytes("{}"));
    reset();
    assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_INTEGRITY_ERROR && !loaded);
    if (!i) {
      assert(strstr(error.detail, "altered directory identity"));
      size_t count = allocation_count;
      for (size_t failure = 1; failure <= count; failure++) {
        reset(); fail_at = failure;
        assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_RESOURCE_ERROR && !loaded);
      }
    }
    dispose(path, h);
    h = fresh(path, 4);
    if (i == 6) assert(dml_operation_complete(h, &error) == DML_SERVICE_OK);
    write_artifact(path, artifacts[i], bytes(""));
    assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_INTEGRITY_ERROR && !loaded);
    dispose(path, h);
  }
  h = fresh(path, 0);
  char p[256]; snprintf(p, sizeof(p), "%s/identity.json", path); assert(!remove(p));
  assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_INTEGRITY_ERROR && !loaded);
  assert(strstr(error.detail, "incomplete"));
  assert(dml_operation_create(path, bytes(INTENT), &loaded, &error) == DML_SERVICE_CONFLICT && !loaded);
  dispose(path, h);
}
static void invalid_outputs(void) {
  char path[128]; dml_operation_handle *h = fresh(path, 3), *dirty = h; dml_service_error error = {0};
  assert(dml_operation_create(path, bytes(INTENT), &dirty, &error) == DML_SERVICE_INVALID_ARGUMENT && dirty == h);
  assert(dml_operation_load(path, &dirty, &error) == DML_SERVICE_INVALID_ARGUMENT && dirty == h);
  assert(dml_operation_inspect(NULL, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_operation_attempt(NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  dml_operation_info info = {.completed = true};
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_INVALID_ARGUMENT && info.completed);
  union { dml_operation_info info; dml_service_error error; } alias = {0};
  assert(dml_operation_inspect(h, &alias.info, &alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  dml_buffer output = {(uint8_t *)(uintptr_t)1, 9};
  assert(dml_operation_intent_copy(h, &output, &error) == DML_SERVICE_INVALID_ARGUMENT && output.len == 9);
  assert(dml_operation_path_identity(path, false, &output, &error) == DML_SERVICE_INVALID_ARGUMENT && output.len == 9);
  assert(dml_operation_pause(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).classification == DML_OPERATION_OUTCOME_UNKNOWN);
  assert(dml_operation_pre_mutation_failed(h, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_bind(h, bytes("bad"), (dml_bytes){0}, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_operation_bind(h, bytes(HASH), bytes("posix:" HASH), &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_bind(h, bytes("ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"), (dml_bytes){0}, &error) == DML_SERVICE_CONFLICT);
  dispose(path, h);
}
static void result_allocations(void) {
  char path[128]; dml_operation_handle *h = fresh(path, 2); dml_service_error error = {0};
  dml_buffer out = {0};
  assert(dml_operation_intent_copy(h, &out, &error) == DML_SERVICE_OK);
  size_t count = allocation_count; dml_buffer_free(&out);
  for (size_t i = 1; i <= count; i++) {
    reset(); fail_at = i;
    assert(dml_operation_intent_copy(h, &out, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!out.data && !out.len);
  }
  reset(); assert(dml_operation_path_identity(path, false, &out, &error) == DML_SERVICE_OK);
  count = allocation_count; dml_buffer_free(&out);
  for (size_t i = 1; i <= count; i++) {
    reset(); fail_at = i;
    assert(dml_operation_path_identity(path, false, &out, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!out.data && !out.len);
  }
  reset(); dml_operation_info info = {0};
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_OK); count = allocation_count;
  for (size_t i = 1; i <= count; i++) {
    reset(); fail_at = i; memset(&info, 0, sizeof(info));
    assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_RESOURCE_ERROR);
    assert(!info.bound && !info.attempted && !info.acknowledged && !info.completed);
  }
  dispose(path, h);
}
static void evidence_contract(void) {
  char path[128]; dml_operation_handle *h = fresh(path, 0); dml_service_error error = {0};
  dml_buffer intent = {0};
  assert(dml_operation_intent_copy(h, &intent, &error) == DML_SERVICE_OK);
  uint8_t hash[32]; char digest[65];
  assert(dml_operation_digest((dml_bytes){intent.data, intent.len}, hash, &error) == DML_SERVICE_OK);
  for (size_t i = 0; i < 32; i++) snprintf(digest + i*2, 3, "%02x", hash[i]);
  char binding[512], attempt[256], acknowledged[256], completed[256], summary[256];
  snprintf(binding, sizeof(binding), "{\"destination_identity\":null,\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-binding-v1\",\"receiver_identity\":\"" HASH "\",\"version\":1}", digest);
  const char *stages[] = {"attempt", "acknowledged", "completed", "outcome_unknown"};
  char *values[] = {attempt, acknowledged, completed, summary};
  for (size_t i = 0; i < 4; i++) snprintf(values[i], 256,
      "{\"intent_sha256\":\"%s\",\"profile\":\"dml-operation-state-v1\",\"stage\":\"%s\",\"version\":1}", digest, stages[i]);
  dml_operation_evidence ev = {0}; dml_operation_info info = {0};
  dml_bytes canonical = {intent.data, intent.len};
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_OK && info.classification == DML_OPERATION_PAUSED);
  ev.attempt = bytes(attempt); memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_OK && info.classification == DML_OPERATION_OUTCOME_UNKNOWN);
  ev.acknowledged = bytes(acknowledged); memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_INTEGRITY_ERROR && strstr(error.detail, "contradictory"));
  ev.binding = bytes(binding); memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_OK && info.classification == DML_OPERATION_ACKNOWLEDGED);
  ev.lifecycle = bytes(summary); memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_OK && info.classification == DML_OPERATION_OUTCOME_UNKNOWN);
  ev.completed = bytes(completed); memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_INTEGRITY_ERROR);
  ev.lifecycle = (dml_bytes){0}; memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_OK && info.completed);
  ev.attempt = (dml_bytes){0}; memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_INTEGRITY_ERROR);
  ev = (dml_operation_evidence){0}; memset(&info, 0, sizeof(info));
  assert(dml_operation_classify(canonical, NULL, &info, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_operation_classify(canonical, &ev, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  union { dml_operation_info info; dml_service_error error; } alias = {0};
  assert(dml_operation_classify(canonical, &ev, &alias.info, &alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  dml_service_error unchanged = error;
  assert(dml_operation_classify((dml_bytes){(uint8_t *)&error, sizeof(error)}, &ev, &info, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(!memcmp(&error, &unchanged, sizeof(error)));
  ev.lifecycle = bytes("");
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_INVALID_ARGUMENT);
  uint8_t *large = malloc(DML_OPERATION_MARKER_MAX_SIZE + 1); assert(large); memset(large, ' ', DML_OPERATION_MARKER_MAX_SIZE + 1);
  ev.lifecycle = (dml_bytes){large, DML_OPERATION_MARKER_MAX_SIZE + 1};
  assert(dml_operation_classify(canonical, &ev, &info, &error) == DML_SERVICE_INVALID_BOUNDS);
  write_artifact(path, "lifecycle.json", ev.lifecycle);
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_INVALID_BOUNDS && !info.attempted);
  free(large); dml_buffer_free(&intent); dispose(path, h);
}
int main(int argc, char **argv) {
  if (argc > 1) return operation_contract(argc, argv);
  operation_contract(argc, argv);
  creation_allocations(); load_allocations(); binding_allocations(); result_allocations(); evidence_contract();
  action_allocations(dml_operation_attempt, 1);
  action_allocations(dml_operation_acknowledge, 3);
  action_allocations(dml_operation_complete, 4);
  action_allocations(dml_operation_pause, 0);
  action_allocations(dml_operation_pre_mutation_failed, 0);
  action_allocations(dml_operation_unknown, 2);
  creation_faults(); faults(dml_operation_attempt, 1);
  faults(dml_operation_acknowledge, 3); faults(dml_operation_complete, 4);
  faults(dml_operation_pause, 0); faults(dml_operation_pre_mutation_failed, 0); faults(dml_operation_unknown, 2);
#ifndef _WIN32
  {
    char path[128]; dml_operation_handle *h = fresh(path, 4); dml_service_error error = {0};
    fault_stage = "summary-directory-fsync"; fault_at = 1;
    assert(dml_operation_complete(h, &error) == DML_SERVICE_RESOURCE_ERROR);
    loadable(path); dispose(path, h);
  }
#endif
  identity_and_tamper(); invalid_outputs();
  dml_operation_destroy(NULL); return 0;
}

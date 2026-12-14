#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <inttypes.h>
#include <utime.h>
#include "admin_faults.h"
#define main operation_contract_unused
#include "installed_operation.c"
#undef main
#include <dml/admin.h>

static size_t allocation_count, fail_allocation;
static const char *fault_stage;
static size_t fault_count, fail_fault;
static bool secondary_close;
#ifndef _WIN32
static const char *rename_from, *rename_to;
static size_t mutation_count;
#endif
void *dml_admin_test_malloc(size_t n) {
  if (++allocation_count == fail_allocation) return NULL;
  return malloc(n);
}
int dml_admin_test_fault(const char *stage) {
#ifndef _WIN32
  if (rename_from && !strcmp(stage, "mutation-recheck") && ++mutation_count == 2) {
    assert(!rename(rename_from, rename_to)); assert(!mkdir_mode(rename_from));
    write_artifact(rename_from, "outside", bytes("unrelated replacement"));
  }
#endif
  if (secondary_close && !strcmp(stage, "directory-close") && fault_count >= fail_fault) return 1;
  return fault_stage && !strcmp(stage, fault_stage) && ++fault_count == fail_fault;
}
static void reset(void) {
  allocation_count = fail_allocation = fault_count = fail_fault = 0; fault_stage = NULL; secondary_close = false;
#ifndef _WIN32
  rename_from = rename_to = NULL; mutation_count = 0;
#endif
}
static dml_admin_handle *inspection(const char *path, dml_admin_kind kind, char token[65], const char *contains) {
  dml_admin_handle *h = NULL; dml_service_error e = {0}; dml_buffer report = {0};
  dml_service_code c = dml_admin_inspect(path, kind, &h, &e);
  if (c) fprintf(stderr, "inspect %s: %d %s\n", path, c, e.detail);
  assert(c == DML_SERVICE_OK && h);
  assert(dml_admin_report_copy(h, &report, &e) == DML_SERVICE_OK);
  char *text = malloc(report.len+1); assert(text); memcpy(text, report.data, report.len); text[report.len] = 0;
  if (contains) { if (!strstr(text, contains)) fprintf(stderr, "report %s\n", text); assert(strstr(text, contains)); }
  char *start = strstr(text, "\"token\":\"");
  if (token) { if (start) { memcpy(token, start+9, 64); token[64] = 0; } else token[0] = 0; }
  free(text); dml_buffer_free(&report); return h;
}
static dml_operation_handle *new_state(char path[128], unsigned phase) {
  reset(); state_directory(path); dml_operation_handle *op = NULL; dml_service_error e = {0};
  assert(dml_operation_create(path, bytes(INTENT), &op, &e) == DML_SERVICE_OK);
  if (phase == 1) assert(dml_operation_pre_mutation_failed(op, &e) == DML_SERVICE_OK);
  if (phase >= 2) {
    assert(dml_operation_bind(op, bytes(HASH), (dml_bytes){0}, &e) == DML_SERVICE_OK);
    assert(dml_operation_attempt(op, &e) == DML_SERVICE_OK);
    if (phase == 2) assert(dml_operation_unknown(op, &e) == DML_SERVICE_OK);
    else {
      assert(dml_operation_acknowledge(op, &e) == DML_SERVICE_OK);
      if (phase == 4) assert(dml_operation_complete(op, &e) == DML_SERVICE_OK);
    }
  }
  return op;
}
static void state_classes(void) {
  static const char *classes[] = {"\"classification\":\"paused\"", "\"classification\":\"pre_mutation_failed\"",
    "\"classification\":\"outcome_unknown\"", "\"classification\":\"paused\"", "\"classification\":\"completed\""};
  for (unsigned phase = 0; phase < 5; phase++) {
    char path[128], token[65]; dml_operation_handle *op = new_state(path, phase); dml_operation_destroy(op);
    dml_admin_handle *h = inspection(path, DML_ADMIN_CALLER_STATE, token, classes[phase]); assert(token[0]);
    dml_service_error e = {0}; dml_admin_cleanup_result r = {0};
    bool safe = phase == 1 || phase == 4;
    if (!safe) assert(dml_admin_cleanup(h, token, false, false, &r, &e) == DML_SERVICE_CONFLICT && !r.removed_files);
    assert(dml_admin_cleanup(h, token, false, true, &r, &e) == DML_SERVICE_OK);
    assert(r.removed_states == 1 && r.removed_files >= 4 && !r.reinspection_required);
    struct stat i; assert(stat(path, &i) && errno == ENOENT);
    dml_admin_cleanup_result again = {0};
    assert(dml_admin_cleanup(h, token, false, true, &again, &e) == DML_SERVICE_CONFLICT);
    dml_admin_destroy(h);
  }
}
static void state_foreign_and_stale(void) {
  char path[128], token[65], old[65], p[256]; dml_operation_handle *op = new_state(path, 1); dml_operation_destroy(op);
  dml_admin_handle *h = inspection(path, DML_ADMIN_CALLER_STATE, token, NULL); memcpy(old, token, 65);
  write_artifact(path, "foreign", bytes("never delete"));
  dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, true, true, &r, &e) == DML_SERVICE_CONFLICT && !r.removed_files);
  dml_admin_destroy(h); h = inspection(path, DML_ADMIN_CALLER_STATE, token, "unexpected"); assert(!token[0]); dml_admin_destroy(h);
  snprintf(p, sizeof(p), "%s/foreign", path); assert(!remove(p));
  snprintf(p, sizeof(p), "%s/intent.json", path); struct stat touched; assert(!stat(p, &touched));
  struct utimbuf times = {touched.st_atime, touched.st_mtime + 1}; assert(!utime(p, &times));
  h = inspection(path, DML_ADMIN_CALLER_STATE, token, NULL); assert(strcmp(token, old));
  assert(dml_admin_cleanup(h, old, true, true, &r, &e) == DML_SERVICE_CONFLICT);
  dml_admin_destroy(h);
  write_artifact(path, "seal.json", bytes("{}"));
  h = inspection(path, DML_ADMIN_CALLER_STATE, token, "invalid_state_envelope"); assert(!token[0]); dml_admin_destroy(h); delete_state(path);
}
static void staging_fixture(char repository[128], char staging[256], bool nested) {
  state_directory(repository); write_artifact(repository, "data.mdb", bytes("not an LMDB environment"));
  snprintf(staging, 256, "%s/.dml-incremental-sync-v1", repository); assert(!mkdir_mode(staging));
  char temp[512]; snprintf(temp, sizeof(temp), "%s/.capture-abcdefgh", staging); assert(!mkdir_mode(temp));
  write_artifact(temp, "capture.dmll", bytes("temporary bytes"));
  write_artifact(temp, "manifest", bytes("temporary manifest"));
  if (nested) {
    char child[768]; snprintf(child, sizeof(child), "%s/dml-inventory-abcdefgh", temp); assert(!mkdir_mode(child));
    write_artifact(child, "rows", bytes("rows")); write_artifact(child, "piece", bytes("piece"));
  }
}
static void staging_positive(void) {
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, true);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, "\"directories\":2"); assert(token[0]);
  dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, false, false, &r, &e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK);
  assert(r.removed_files == 4 && r.removed_directories == 2 && !r.removed_states && r.removed_bytes == 42);
  dml_admin_destroy(h);
  h = inspection(repo, DML_ADMIN_STAGING, token, "\"files\":0"); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
  state_directory(repo); write_artifact(repo, "data.mdb", bytes("marker"));
  h = inspection(repo, DML_ADMIN_STAGING, token, "\"present\":false"); memset(&r, 0, sizeof(r));
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK && !r.removed_files);
  dml_admin_destroy(h); delete_state(repo);
}
static void staging_unknown_and_links(void) {
  char repo[128], stage[256], token[65], p[512]; staging_fixture(repo, stage, false);
  snprintf(p, sizeof(p), "%s/foreign", stage); assert(!mkdir_mode(p)); write_artifact(p, "opaque", bytes("foreign"));
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, "unexpected"); assert(!token[0]); dml_admin_destroy(h);
  char child[768]; snprintf(child, sizeof(child), "%s/opaque", p); assert(!remove(child)); assert(!remove_directory(p));
#ifndef _WIN32
  snprintf(p, sizeof(p), "%s/link", stage); assert(!symlink("../data.mdb", p));
  h = inspection(repo, DML_ADMIN_STAGING, token, "symlink"); assert(!token[0]); dml_admin_destroy(h); assert(!remove(p));
  char from[512]; snprintf(from, sizeof(from), "%s/data.mdb", repo);
  snprintf(p, sizeof(p), "%s/.capture-abcdefgh/manifest", stage); assert(!remove(p)); assert(!link(from, p));
  h = inspection(repo, DML_ADMIN_STAGING, token, "hardlink"); assert(!token[0]); dml_admin_destroy(h); assert(!remove(p));
  write_artifact(stage, ".capture-abcdefgh/manifest", bytes("temporary manifest"));
  char alias[256]; snprintf(alias, sizeof(alias), "%s-alias", repo); assert(!symlink(repo, alias));
  dml_service_error e = {0}; h = NULL;
  assert(dml_admin_inspect(alias, DML_ADMIN_STAGING, &h, &e) == DML_SERVICE_INTEGRITY_ERROR && !h); assert(!remove(alias));
  snprintf(p, sizeof(p), "%s/pieces", stage); assert(!mkdir_mode(p));
  char bad[768]; snprintf(bad, sizeof(bad), "%s/" HASH, p); FILE *f = fopen(bad, "wb"); assert(f); assert(!fclose(f));
  h = inspection(repo, DML_ADMIN_STAGING, token, "malformed"); assert(!token[0]); dml_admin_destroy(h); assert(!remove(bad)); assert(!remove_directory(p));
#endif
  h = inspection(repo, DML_ADMIN_STAGING, token, NULL); dml_admin_cleanup_result r = {0}; dml_service_error error = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &error) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
}
static void copied_state(void) {
  char path[128], copied[128], token[65]; dml_operation_handle *op = new_state(path, 1); dml_operation_destroy(op); state_directory(copied);
  for (size_t i = 0; i < 8; i++) {
    static const char *names[] = {"identity.json", "intent.json", "seal.json", "binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json"};
    char p[256]; snprintf(p, sizeof(p), "%s/%s", path, names[i]); FILE *f = fopen(p, "rb");
    if (!f) { assert(errno == ENOENT); continue; }
    uint8_t data[DML_OPERATION_MAX_SIZE]; size_t n = fread(data, 1, sizeof(data), f); assert(!ferror(f)); fclose(f);
    write_artifact(copied, names[i], (dml_bytes){data, n});
  }
  dml_admin_handle *h = inspection(copied, DML_ADMIN_CALLER_STATE, token, "invalid_state_envelope"); assert(!token[0]);
  dml_admin_destroy(h); delete_state(path); delete_state(copied);
}
static void partial_failure(void) {
  char repo[128], stage[256], token[65], next[65]; staging_fixture(repo, stage, false);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL);
  reset(); fault_stage = "unlink"; fail_fault = 2; dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_RESOURCE_ERROR);
  assert(r.removed_files == 1 && r.removed_bytes == 15 && r.reinspection_required);
  reset(); dml_buffer plan = {0};
  assert(dml_admin_plan_copy(h, &plan, &e) == DML_SERVICE_OK);
  static const char expected[] = "{\"directories\":[\".capture-abcdefgh\"],\"files\":[\".capture-abcdefgh/capture.dmll\",\".capture-abcdefgh/manifest\"]}";
  assert(plan.len == strlen(expected) && !memcmp(plan.data, expected, plan.len)); dml_buffer_free(&plan);
  dml_admin_cleanup_result again = {0};
  assert(dml_admin_cleanup(h, token, true, false, &again, &e) == DML_SERVICE_CONFLICT); dml_admin_destroy(h);
  h = inspection(repo, DML_ADMIN_STAGING, next, NULL); assert(strcmp(token, next));
  assert(dml_admin_cleanup(h, token, true, false, &again, &e) == DML_SERVICE_CONFLICT);
  assert(dml_admin_cleanup(h, next, true, false, &again, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
}
static void low_level_faults(void) {
  const char *stages[] = {"handle", "file-close", "directory-close", "rmdir", "admin-directory-fsync"};
  for (size_t i = 0; i < sizeof(stages)/sizeof(*stages); i++) {
    char repo[128], stage[256], token[65]; staging_fixture(repo, stage, false);
    dml_admin_handle *h = NULL; dml_service_error e = {0}; dml_admin_cleanup_result r = {0};
    reset();
    if (i < 2) {
      fault_stage = stages[i]; fail_fault = 1;
      assert(dml_admin_inspect(repo, DML_ADMIN_STAGING, &h, &e) == DML_SERVICE_RESOURCE_ERROR && !h);
      assert(e.cause == DML_STORAGE_ERROR);
      if (i == 1) assert(e.cleanup_native_code && strstr(e.cleanup_detail, "file close"));
    } else {
      h = inspection(repo, DML_ADMIN_STAGING, token, NULL);
      fault_stage = stages[i]; fail_fault = 1;
      assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_RESOURCE_ERROR);
      assert(r.reinspection_required);
      if (i == 2) assert(!r.removed_files && e.cleanup_native_code);
      else assert(r.removed_files == 2 && r.removed_directories == (i == 4 ? 1u : 0u));
      dml_admin_destroy(h);
    }
    reset(); h = inspection(repo, DML_ADMIN_STAGING, token, NULL); memset(&r, 0, sizeof(r));
    assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
    assert(!remove_directory(stage)); delete_state(repo);
  }
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, false);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL);
  reset(); fault_stage = "unlink"; fail_fault = 2; secondary_close = true;
  dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_RESOURCE_ERROR);
  assert(r.removed_files == 1 && strstr(e.detail, "deletion failure") && e.native_code == EIO);
  assert(e.cleanup_native_code == EIO && strstr(e.cleanup_detail, "directory close"));
  reset(); dml_admin_destroy(h); h = inspection(repo, DML_ADMIN_STAGING, token, NULL); memset(&r, 0, sizeof(r));
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
}
static void renamed_mutation(void) {
#ifndef _WIN32
  char repo[128], stage[256], moved[512], token[65], p[512]; staging_fixture(repo, stage, false);
  snprintf(moved, sizeof(moved), "%s-moved", stage);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL);
  reset(); rename_from = stage; rename_to = moved; dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_CONFLICT);
  assert(r.removed_files == 1 && r.reinspection_required);
  reset(); dml_admin_destroy(h);
  snprintf(p, sizeof(p), "%s/outside", stage); FILE *f = fopen(p, "rb"); assert(f && fgetc(f) == 'u'); fclose(f);
  assert(!remove(p)); assert(!remove_directory(stage)); assert(!rename(moved, stage));
  h = inspection(repo, DML_ADMIN_STAGING, token, NULL); memset(&r, 0, sizeof(r));
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
#endif
}
static void caller_partial_failure(void) {
  char path[128], token[65]; dml_operation_handle *op = new_state(path, 4); dml_operation_destroy(op);
  dml_admin_handle *h = inspection(path, DML_ADMIN_CALLER_STATE, token, NULL);
  reset(); fault_stage = "unlink"; fail_fault = 2; dml_service_error e = {0}; dml_admin_cleanup_result r = {0};
  assert(dml_admin_cleanup(h, token, false, false, &r, &e) == DML_SERVICE_RESOURCE_ERROR);
  assert(r.removed_files == 1 && !r.removed_states && r.reinspection_required);
  reset(); dml_admin_destroy(h);
  h = inspection(path, DML_ADMIN_CALLER_STATE, token, "invalid_state_envelope"); assert(!token[0]); dml_admin_destroy(h);
  delete_state(path);
}
static void resource_bounds(void) {
  dml_admin_handle *h = NULL; dml_service_error e = {0}; char deep[1024]; size_t n = 0;
  for (size_t i = 0; i <= DML_ADMIN_MAX_DEPTH; i++) { deep[n++] = '.'; deep[n++] = '/'; } deep[n] = 0;
  assert(dml_admin_inspect(deep, DML_ADMIN_STAGING, &h, &e) == DML_SERVICE_INVALID_BOUNDS && !h);
  char *long_path = malloc(32770); assert(long_path); memset(long_path, 'x', 32769); long_path[32769] = 0;
  assert(dml_admin_inspect(long_path, DML_ADMIN_STAGING, &h, &e) == DML_SERVICE_INVALID_BOUNDS && !h); free(long_path);
#ifndef _WIN32
  char repo[128], stage[256], p[512], token[65]; staging_fixture(repo, stage, false);
  snprintf(p, sizeof(p), "%s/.capture-abcdefgh/capture.dmll", stage);
  FILE *f = fopen(p, "wb"); assert(f); assert(!ftruncate(fileno(f), (off_t)(UINT64_C(1) << 40) + 1)); fclose(f);
  h = inspection(repo, DML_ADMIN_STAGING, token, "malformed"); assert(!token[0]); dml_admin_destroy(h);
  write_artifact(stage, ".capture-abcdefgh/capture.dmll", bytes("temporary bytes"));
  h = inspection(repo, DML_ADMIN_STAGING, token, NULL); dml_admin_cleanup_result r = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
#endif
}
static void captured_repository_identity(void) {
  char repo[128], state[128], cwd[32769], absolute[33000], marker[256], old[256], token[65];
  state_directory(repo); state_directory(state); write_artifact(repo, "data.mdb", bytes("not an LMDB environment"));
  assert(current_directory(cwd, sizeof(cwd))); snprintf(absolute, sizeof(absolute), "%s/%s", cwd, repo);
#ifdef _WIN32
  for (char *p = absolute; *p; p++) if (*p == '\\') *p = '/';
#endif
  dml_buffer id = {0}; dml_service_error e = {0}; dml_operation_handle *op = NULL;
  assert(dml_operation_path_identity(absolute, true, &id, &e) == DML_SERVICE_OK);
  size_t capacity = strlen(INTENT) + strlen(absolute) + id.len + 512; char *intent = malloc(capacity); assert(intent);
  size_t prefix = strlen(INTENT) - strlen("null}"); memcpy(intent, INTENT, prefix);
  snprintf(intent+prefix, capacity-prefix,
    "{\"repository\":\"%s\",\"repository_identity\":\"%.*s\",\"remote_name\":\"origin\",\"definition\":null,\"tracking_expected\":[{\"kind\":\"head\",\"name\":\"main\",\"expected\":null}],\"owned_directory\":null}}",
    absolute, (int)id.len, id.data);
  assert(dml_operation_create(state, bytes(intent), &op, &e) == DML_SERVICE_OK); dml_operation_destroy(op);
  dml_admin_handle *h = inspection(state, DML_ADMIN_CALLER_STATE, token, "\"classification\":\"paused\""); assert(token[0]); dml_admin_destroy(h);
  snprintf(marker, sizeof(marker), "%s/data.mdb", repo); snprintf(old, sizeof(old), "%s/original.mdb", repo);
  assert(!rename(marker, old)); write_artifact(repo, "data.mdb", bytes("replacement"));
  h = inspection(state, DML_ADMIN_CALLER_STATE, token, "invalid_state_envelope"); assert(!token[0]); dml_admin_destroy(h);
  assert(!remove(marker));
#ifndef _WIN32
  assert(!symlink("original.mdb", marker));
  h = inspection(state, DML_ADMIN_CALLER_STATE, token, "invalid_state_envelope"); assert(!token[0]); dml_admin_destroy(h); assert(!remove(marker));
#endif
  /* A missing captured repository is deliberately inspectable offline. */
  h = inspection(state, DML_ADMIN_CALLER_STATE, token, "\"classification\":\"paused\""); assert(token[0]); dml_admin_destroy(h);
  assert(!rename(old, marker)); dml_buffer_free(&id); free(intent); delete_state(state); delete_state(repo);
}
static void invalid_outputs(void) {
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, false);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL), *dirty = h; dml_service_error e = {0};
  assert(dml_admin_inspect(NULL, DML_ADMIN_STAGING, &dirty, &e) == DML_SERVICE_INVALID_ARGUMENT && dirty == h);
  assert(dml_admin_inspect(repo, DML_ADMIN_STAGING, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_inspect(repo, DML_ADMIN_STAGING, &dirty, &e) == DML_SERVICE_INVALID_ARGUMENT && dirty == h);
  union { dml_admin_handle *h; dml_service_error e; } output_alias = {0};
  assert(dml_admin_inspect(repo, DML_ADMIN_STAGING, &output_alias.h, &output_alias.e) == DML_SERVICE_INVALID_ARGUMENT && !output_alias.h);
  dml_buffer report = {(uint8_t *)(uintptr_t)1, 9};
  assert(dml_admin_report_copy(h, &report, &e) == DML_SERVICE_INVALID_ARGUMENT && report.len == 9);
  assert(dml_admin_report_copy(NULL, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_plan_copy(NULL, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_plan_copy(h, &report, &e) == DML_SERVICE_INVALID_ARGUMENT && report.len == 9);
  union { dml_buffer b; dml_service_error e; } report_alias = {0};
  assert(dml_admin_report_copy(h, &report_alias.b, &report_alias.e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_plan_copy(h, &report_alias.b, &report_alias.e) == DML_SERVICE_INVALID_ARGUMENT);
  dml_admin_cleanup_result r = {0};
  assert(dml_admin_cleanup(NULL, token, true, false, &r, &e) == DML_SERVICE_INVALID_ARGUMENT);
  assert(dml_admin_cleanup(h, token, true, false, NULL, &e) == DML_SERVICE_INVALID_ARGUMENT);
  r.removed_files = 1;
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_INVALID_ARGUMENT && r.removed_files == 1);
  union { dml_admin_cleanup_result r; dml_service_error e; char expected[65]; } cleanup_alias = {0};
  assert(dml_admin_cleanup(h, token, true, false, &cleanup_alias.r, &cleanup_alias.e) == DML_SERVICE_INVALID_ARGUMENT);
  memcpy(cleanup_alias.expected, token, 65);
  assert(dml_admin_cleanup(h, cleanup_alias.expected, true, false, &cleanup_alias.r, &e) == DML_SERVICE_INVALID_ARGUMENT);
  memset(&r, 0, sizeof(r)); assert(dml_admin_cleanup(h, token, true, false, &r, NULL) == DML_SERVICE_OK && r.removed_files == 2);
  dml_admin_destroy(h); assert(!remove_directory(stage)); delete_state(repo);
}
static void cleanup_allocation_failures(void) {
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, false);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL); dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  reset(); assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK);
  size_t count = allocation_count; dml_admin_destroy(h); assert(!remove_directory(stage)); delete_state(repo); assert(count);
  for (size_t n = 1; n <= count; n++) {
    reset(); staging_fixture(repo, stage, false); h = inspection(repo, DML_ADMIN_STAGING, token, NULL);
    reset(); fail_allocation = n; memset(&r, 0, sizeof(r));
    dml_service_code c = dml_admin_cleanup(h, token, true, false, &r, &e);
    assert(c == DML_SERVICE_RESOURCE_ERROR && e.cause == DML_OUT_OF_MEMORY);
    assert(r.removed_files <= 2 && !r.removed_states);
    char p[512]; struct stat info; size_t remaining = 0;
    snprintf(p, sizeof(p), "%s/.capture-abcdefgh/capture.dmll", stage); if (!stat(p, &info)) remaining++;
    snprintf(p, sizeof(p), "%s/.capture-abcdefgh/manifest", stage); if (!stat(p, &info)) remaining++;
    assert(r.removed_files == 2 - remaining);
    if (r.removed_files || r.removed_directories) assert(r.reinspection_required);
    reset(); dml_admin_destroy(h); char next[65]; h = inspection(repo, DML_ADMIN_STAGING, next, NULL);
    if (r.removed_files || r.removed_directories) assert(strcmp(next, token));
    memset(&r, 0, sizeof(r)); assert(dml_admin_cleanup(h, next, true, false, &r, &e) == DML_SERVICE_OK);
    dml_admin_destroy(h); assert(!remove_directory(stage)); delete_state(repo);
  }
}
static void allocation_failures(void) {
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, true);
  reset(); dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL); size_t count = allocation_count; dml_admin_destroy(h);
  assert(count);
  /* Exhaust every allocation in the handle/traversal/JSON owner. */
  for (size_t n = 1; n <= count; n++) {
    reset(); fail_allocation = n; h = NULL; dml_service_error e = {0};
    dml_service_code c = dml_admin_inspect(repo, DML_ADMIN_STAGING, &h, &e);
    /* inspection helper's final report-copy allocation is outside inspect. */
    assert(c == DML_SERVICE_RESOURCE_ERROR || c == DML_SERVICE_OK);
    if (c == DML_SERVICE_RESOURCE_ERROR) assert(!h);
    dml_admin_destroy(h);
  }
  reset(); h = inspection(repo, DML_ADMIN_STAGING, token, NULL); dml_admin_cleanup_result r = {0}; dml_service_error e = {0};
  assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  assert(!remove_directory(stage)); delete_state(repo);
}
static void plan_allocation_failures(void) {
  char repo[128], stage[256], token[65]; staging_fixture(repo, stage, true);
  dml_admin_handle *h = inspection(repo, DML_ADMIN_STAGING, token, NULL); dml_buffer plan = {0}; dml_service_error e = {0};
  reset(); assert(dml_admin_plan_copy(h, &plan, &e) == DML_SERVICE_OK); size_t count = allocation_count; dml_buffer_free(&plan);
  for (size_t n = 1; n <= count; n++) {
    reset(); fail_allocation = n;
    assert(dml_admin_plan_copy(h, &plan, &e) == DML_SERVICE_RESOURCE_ERROR && !plan.data && !plan.len);
  }
  reset(); dml_admin_cleanup_result r = {0}; assert(dml_admin_cleanup(h, token, true, false, &r, &e) == DML_SERVICE_OK);
  dml_admin_destroy(h); assert(!remove_directory(stage)); delete_state(repo);
}
static int driver(int argc, char **argv) {
  if (argc != 6 || strcmp(argv[1], "--fault-cleanup")) return -1;
  dml_admin_kind kind = !strcmp(argv[2], "staging") ? DML_ADMIN_STAGING : DML_ADMIN_CALLER_STATE;
  dml_service_error e = {0}; dml_admin_handle *h = NULL; reset();
  if (dml_admin_inspect(argv[3], kind, &h, &e)) { fprintf(stderr, "driver inspect: %s\n", e.detail); return 2; }
  dml_buffer plan = {0};
  if (dml_admin_plan_copy(h, &plan, &e)) { dml_admin_destroy(h); return 4; }
  fault_stage = !strcmp(argv[5], "rmdir") ? "rmdir" : "unlink"; fail_fault = !strcmp(fault_stage, "unlink") ? 2 : 1;
  dml_admin_cleanup_result r = {0}; dml_service_code c = dml_admin_cleanup(h, argv[4], true, true, &r, &e);
  dml_admin_destroy(h);
  if (c != DML_SERVICE_RESOURCE_ERROR || !r.reinspection_required || (!r.removed_files && !r.removed_directories)) {
    fprintf(stderr, "driver cleanup: %d %s (%" PRIu64 " files)\n", c, e.detail, r.removed_files); dml_buffer_free(&plan); return 3;
  }
  printf("{\"status\":\"storage_error\",\"removed_states\":%" PRIu64 ",\"removed_files\":%" PRIu64
    ",\"removed_directories\":%" PRIu64 ",\"removed_bytes\":%" PRIu64 ",\"reinspection_required\":true,\"cleanup_plan\":%.*s}\n",
    r.removed_states, r.removed_files, r.removed_directories, r.removed_bytes, (int)plan.len, plan.data);
  dml_buffer_free(&plan); return 0;
}
static void packed_faults(const char *path) {
  dml_admin_handle *h=NULL;dml_service_error error={0};reset();
  assert(dml_admin_inspect(path,DML_ADMIN_CALLER_STATE,&h,&error)==DML_SERVICE_OK);
  size_t allocations=allocation_count;dml_admin_destroy(h);
  for(size_t i=1;i<=allocations;i++) {
    reset();fail_allocation=i;h=NULL;
    assert(dml_admin_inspect(path,DML_ADMIN_CALLER_STATE,&h,&error)==DML_SERVICE_RESOURCE_ERROR&&!h);
  }
  reset();fault_stage="file-read";h=NULL;
  assert(dml_admin_inspect(path,DML_ADMIN_CALLER_STATE,&h,&error)==DML_SERVICE_OK);
  size_t reads=fault_count;assert(reads);dml_admin_destroy(h);
  for(size_t i=1;i<=reads;i++) {
    reset();fault_stage="file-read";fail_fault=i;h=NULL;
    assert(dml_admin_inspect(path,DML_ADMIN_CALLER_STATE,&h,&error)==DML_SERVICE_RESOURCE_ERROR&&!h&&error.cause==DML_STORAGE_ERROR);
  }
  reset();printf("packed admin: %zu allocator + %zu streaming-read faults checked\n",allocations,reads);
}
#define PACKED_ADMIN_FAULTS(path) packed_faults(path)
#include "packed_admin_cases.h"
int main(int argc, char **argv) {
  if (argc > 1) { int result = driver(argc, argv); return result < 0 ? 2 : result; }
  char packed_root[128];state_directory(packed_root);packed_admin_contract(packed_root);assert(!remove_directory(packed_root));
  state_classes(); state_foreign_and_stale(); staging_positive(); staging_unknown_and_links(); copied_state(); partial_failure();
  low_level_faults(); renamed_mutation(); caller_partial_failure(); resource_bounds(); captured_repository_identity();
  invalid_outputs(); allocation_failures(); cleanup_allocation_failures(); plan_allocation_failures();
  return 0;
}

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
/* Installed C-only operation consumer: no Python or private/vendor headers. */
#include <dml/operation.h>
#include <dml/dml.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <sys/stat.h>
#define current_directory _getcwd
#include <process.h>
#define mkdir_mode(p) _mkdir(p)
#define remove_directory(p) _rmdir(p)
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define current_directory getcwd
#define mkdir_mode(p) mkdir((p), 0700)
#define remove_directory(p) rmdir(p)
#endif

#define HASH "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
#define ID "0123456789abcdef0123456789abcdef"
#define INTENT "{\"profile\":\"dml-sync-operation-v1\",\"version\":1,\"action\":\"push\",\"target\":{\"backend\":\"plugin\",\"label\":\"x\"},\"operation_id\":\"op\",\"updates\":[{\"kind\":\"head\",\"name\":\"main\",\"op\":\"put\",\"expected\":null,\"target\":\"" ID "\"}],\"roots\":[\"" ID "\"],\"pointers\":[{\"ref_kind\":\"head\",\"root\":\"" ID "\",\"stream_sha256\":\"" HASH "\",\"manifest_sha256\":\"" HASH "\"}],\"stream_sha256\":\"" HASH "\",\"manifest_sha256\":\"" HASH "\",\"local\":null}"

static dml_bytes bytes(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static void accepted(dml_operation_document kind, const char *input) {
  dml_buffer out = {0}, copy = {0}; dml_service_error error = {0};
  assert(dml_operation_canonicalize(kind, bytes(input), false, &out, &error) == DML_SERVICE_OK);
  assert(out.data && out.len);
  assert(dml_operation_canonicalize(kind, (dml_bytes){out.data, out.len}, true, &copy, &error) == DML_SERVICE_OK);
  assert(out.len == copy.len && !memcmp(out.data, copy.data, out.len));
  dml_buffer_free(&copy); dml_buffer_free(&out);
}
static unsigned directory_sequence;
static void state_directory(char path[128]) {
#ifdef _WIN32
  unsigned long pid = GetCurrentProcessId();
#else
  unsigned long pid = (unsigned long)getpid();
#endif
  do { snprintf(path, 128, "operation-state-%lu-%u", pid, directory_sequence++); }
  while (mkdir_mode(path) && errno == EEXIST);
  struct stat info; assert(!stat(path, &info));
}
static void delete_state(const char *path) {
  const char *names[] = {"identity.json", "intent.json", "seal.json", "binding.json", "attempt.json",
      "acknowledged.json", "completed.json", "lifecycle.json", "data.mdb"};
  for (size_t i = 0; i < sizeof(names)/sizeof(*names); i++) {
    char p[256]; snprintf(p, sizeof(p), "%s/%s", path, names[i]);
    assert(!remove(p) || errno == ENOENT);
  }
  assert(!remove_directory(path));
}
static void write_artifact(const char *path, const char *name, dml_bytes value) {
  char p[256]; snprintf(p, sizeof(p), "%s/%s", path, name);
  FILE *f = fopen(p, "wb"); assert(f);
  assert(fwrite(value.data, 1, value.len, f) == value.len); assert(!fclose(f));
}
static dml_operation_info state_info(dml_operation_handle *h) {
  dml_operation_info info = {0}; dml_service_error error = {0};
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_OK); return info;
}
static void lifecycle_contract(const char *executable) {
  char path[128]; state_directory(path);
  dml_service_error error = {0}; dml_operation_handle *h = NULL, *loaded = NULL;
  dml_buffer id = {0}, same = {0}, intent = {0};
  assert(dml_operation_path_identity(path, false, &id, &error) == DML_SERVICE_OK);
  assert(dml_operation_path_identity(path, false, &same, &error) == DML_SERVICE_OK);
  assert(id.len == same.len && !memcmp(id.data, same.data, id.len));
#ifdef _WIN32
  assert(id.len == 72 && !memcmp(id.data, "windows:", 8));
#else
  assert(id.len == 70 && !memcmp(id.data, "posix:", 6));
#endif
  dml_buffer_free(&id); dml_buffer_free(&same);
  assert(dml_operation_create(path, bytes(INTENT), &h, &error) == DML_SERVICE_OK);
  assert(dml_operation_create(path, bytes(INTENT), &loaded, &error) == DML_SERVICE_CONFLICT && !loaded);
  assert(state_info(h).classification == DML_OPERATION_PAUSED);
  assert(dml_operation_intent_copy(h, &intent, &error) == DML_SERVICE_OK);
  assert(dml_operation_load(path, &loaded, &error) == DML_SERVICE_OK);
  dml_operation_destroy(loaded); loaded = NULL;
  if (executable) {
#ifdef _WIN32
    assert(_spawnl(_P_WAIT, executable, executable, "--load-operation", path, NULL) == 0);
#else
    pid_t pid = fork(); assert(pid >= 0);
    if (!pid) { execl(executable, executable, "--load-operation", path, (char *)NULL); _exit(127); }
    int status; assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
#endif
  }
  assert(dml_operation_acknowledge(h, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_complete(h, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_pre_mutation_failed(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).classification == DML_OPERATION_PRE_MUTATION_FAILED);
  assert(dml_operation_pause(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_check_binding(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_OK);
  assert(!state_info(h).bound);
  assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_OK);
  assert(dml_operation_attempt(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_unknown(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).classification == DML_OPERATION_OUTCOME_UNKNOWN);
  assert(dml_operation_attempt(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).classification == DML_OPERATION_OUTCOME_UNKNOWN);
  assert(dml_operation_acknowledge(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).acknowledged);
  assert(dml_operation_pre_mutation_failed(h, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_complete(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_pause(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_unknown(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).classification == DML_OPERATION_COMPLETED);
  dml_operation_destroy(h); h = NULL;
  assert(dml_operation_load(path, &h, &error) == DML_SERVICE_OK);
  assert(state_info(h).completed);
  write_artifact(path, "seal.json", bytes("{}"));
  dml_operation_info info = {0};
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_INTEGRITY_ERROR);
  assert(!info.completed && !info.bound);
  dml_operation_destroy(h); dml_buffer_free(&intent); delete_state(path);
}
static void fetch_lifecycle_contract(void) {
  char repository[128], state[128], cwd[32769], path[33000];
  state_directory(repository); state_directory(state);
  write_artifact(repository, "data.mdb", bytes("repository identity fixture"));
  assert(current_directory(cwd, sizeof(cwd)));
  snprintf(path, sizeof(path), "%s/%s", cwd, repository);
#ifdef _WIN32
  /* JSON uses portable slashes; the native helper canonicalizes the OS path. */
  for (char *p = path; *p; p++) if (*p == '\\') *p = '/';
#endif
  dml_service_error error = {0}; dml_buffer id = {0};
  assert(dml_operation_path_identity(path, true, &id, &error) == DML_SERVICE_OK);
  size_t capacity = strlen(INTENT) + strlen(path) * 2 + id.len + 512;
  char *intent = malloc(capacity); assert(intent);
  size_t prefix = strlen(INTENT) - strlen("null}");
  memcpy(intent, INTENT, prefix);
  snprintf(intent + prefix, capacity - prefix,
      "{\"repository\":\"%s\",\"repository_identity\":\"%.*s\",\"remote_name\":\"origin\",\"definition\":null,\"tracking_expected\":[{\"kind\":\"head\",\"name\":\"main\",\"expected\":null}],\"owned_directory\":null}}",
      path, (int)id.len, id.data);
  char *action = strstr(intent, "\"push\""); assert(action);
  memmove(action + 7, action + 6, strlen(action + 6) + 1); memcpy(action, "\"fetch\"", 7);
  dml_operation_handle *h = NULL;
  assert(dml_operation_create(state, bytes(intent), &h, &error) == DML_SERVICE_OK);
  assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){0}, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_bind(h, bytes(HASH), (dml_bytes){id.data, id.len}, &error) == DML_SERVICE_OK);
  assert(dml_operation_attempt(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_acknowledge(h, &error) == DML_SERVICE_CONFLICT);
  assert(dml_operation_unknown(h, &error) == DML_SERVICE_OK);
  assert(dml_operation_complete(h, &error) == DML_SERVICE_OK);
  assert(state_info(h).completed && !state_info(h).acknowledged);
  char data_path[256], old_data_path[256];
  snprintf(data_path, sizeof(data_path), "%s/data.mdb", repository);
  snprintf(old_data_path, sizeof(old_data_path), "%s/original.mdb", repository);
  assert(!rename(data_path, old_data_path));
  write_artifact(repository, "data.mdb", bytes("replaced repository"));
  dml_operation_info info = {0}; dml_operation_handle *loaded = NULL;
  assert(dml_operation_inspect(h, &info, &error) == DML_SERVICE_CONFLICT && !info.completed);
  assert(dml_operation_load(state, &loaded, &error) == DML_SERVICE_CONFLICT && !loaded);
  assert(!remove(old_data_path));
  dml_operation_destroy(h); free(intent); dml_buffer_free(&id);
  delete_state(state); delete_state(repository);
}
int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--load-operation")) {
    dml_operation_handle *h = NULL; dml_service_error error = {0};
    assert(dml_operation_load(argv[2], &h, &error) == DML_SERVICE_OK);
    assert(state_info(h).classification == DML_OPERATION_PAUSED);
    dml_operation_destroy(h); return 0;
  }
  lifecycle_contract(argc ? argv[0] : NULL);
  fetch_lifecycle_contract();
  accepted(DML_OPERATION_INTENT, INTENT);
  accepted(DML_OPERATION_SEAL, "{\"profile\":\"dml-operation-seal-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\"}");
  accepted(DML_OPERATION_BINDING, "{\"profile\":\"dml-operation-binding-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\",\"receiver_identity\":\"" HASH "\",\"destination_identity\":null}");
  accepted(DML_OPERATION_STATE, "{\"profile\":\"dml-operation-state-v1\",\"version\":1,\"intent_sha256\":\"" HASH "\",\"stage\":\"outcome_unknown\"}");
  accepted(DML_OPERATION_RECEIPT, "{\"intent\":" INTENT ",\"created_at\":18446744073709551615}");
  dml_service_error error = {0}; dml_buffer out = {0};
  uint8_t digest[32], copy[32];
  memset(digest, 0xa5, sizeof(digest)); memcpy(copy, digest, sizeof(copy));
  assert(dml_operation_digest(bytes("{}"), digest, &error) != DML_SERVICE_OK);
  assert(!memcmp(digest, copy, sizeof(copy)));
  assert(dml_operation_digest(bytes(INTENT), digest, &error) == DML_SERVICE_OK);
  /* Independent stdlib compact-sorted JSON + SHA256 vector, shared with Python. */
  static const uint8_t expected_digest[32] = {
    0xa4, 0x0b, 0x80, 0x67, 0x76, 0x9e, 0xd5, 0x74,
    0x65, 0x53, 0x37, 0xb1, 0xec, 0x43, 0x88, 0xdf,
    0x78, 0xf6, 0xb4, 0xf0, 0xc8, 0x11, 0x3b, 0x27,
    0xde, 0xa9, 0x3c, 0x90, 0x2e, 0x18, 0x71, 0x16
  };
  assert(!memcmp(digest, expected_digest, sizeof(digest)));
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), true, &out, &error) != DML_SERVICE_OK);
  assert(!out.data && !out.len);
  assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(INTENT), false, &out, &error) == DML_SERVICE_OK);
  assert(dml_operation_digest((dml_bytes){out.data, out.len}, copy, &error) == DML_SERVICE_OK);
  assert(!memcmp(digest, copy, sizeof(copy)));
  dml_buffer_free(&out);
  const char *bad[] = {"{}", "[]", "null", "{\"profile\":\"dml-incremental-sync-v1\"}", "{\"profile\":1,\"profile\":2}"};
  for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); i++) {
    assert(dml_operation_canonicalize(DML_OPERATION_INTENT, bytes(bad[i]), false, &out, &error) != DML_SERVICE_OK);
    assert(!out.data && !out.len);
  }
  return 0;
}

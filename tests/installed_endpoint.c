/* Public-only strict protocol and native endpoint consumer; no Python. */
#include <dml/dml.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir_private(p) _mkdir(p)
#else
#include <sys/stat.h>
#define mkdir_private(p) mkdir(p, 0700)
#endif
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "endpoint:%d: %s\n", __LINE__, #x);                      \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
#define OK(x) CHECK((x) == DML_OK)
#define SERVICE(x)                                                             \
  do {                                                                         \
    dml_service_code c = (x);                                                  \
    if (c) {                                                                   \
      fprintf(stderr, "service %s at %d\n", dml_service_code_name(c),          \
              __LINE__);                                                       \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
#define BYTES(s)                                                               \
  (dml_bytes) { (const uint8_t *)(s), strlen(s) }
static const char *repository_caps =
    "{\"features\":[\"has_batch\",\"list_heads\",\"push_receipts\",\"atomic_"
    "batch\"],\"identity\":"
    "\"1111111111111111111111111111111111111111111111111111111111111111\","
    "\"limits\":{\"batch_max\":256,\"count_max\":16777216,\"manifest_max\":"
    "2147483648,\"piece_max\":16777240,\"total_max\":1099511627776},\"mode\":"
    "\"repository\",\"protocol\":\"dml-remote-adapter-v1\",\"ref_kinds\":["
    "\"head\",\"tag\"]}";
static const char *cas_caps =
    "{\"checksum\":\"sha256\",\"features\":[\"head_batch\"],\"identity\":"
    "\"1111111111111111111111111111111111111111111111111111111111111111\","
    "\"limits\":{\"batch_max\":256,\"metadata_max\":1048576,\"object_max\":"
    "2147483648},\"mode\":\"cas-store\",\"protocol\":\"dml-remote-adapter-"
    "v1\"}";
#ifdef DML_ENDPOINT_TEST_DRIVER
static size_t allocation_count, allocation_fail;
void *dml_endpoint_test_malloc(size_t n) {
  if (++allocation_count == allocation_fail)
    return NULL;
  return malloc(n);
}
void *dml_endpoint_test_realloc(void *p, size_t n) {
  if (++allocation_count == allocation_fail)
    return NULL;
  return realloc(p, n);
}
static void allocation_checks(void) {
  size_t reached = 0;
  for (size_t i = 1; i < 200; ++i) {
    allocation_count = 0;
    allocation_fail = i;
    dml_service_code code = dml_endpoint_validate_capabilities(
        DML_ENDPOINT_REPOSITORY, BYTES(repository_caps), NULL);
    allocation_fail = 0;
    if (code == DML_SERVICE_OK) {
      reached = i;
      break;
    }
    CHECK(code == DML_SERVICE_RESOURCE_ERROR);
  }
  CHECK(reached > 2);
}
#endif
static void range_checks(void) {
  char caps[1024];
  const char *features[] = {"\"head_batch\",\"get_range\"",
                           "\"get_range\",\"head_batch\",\"list_page\",\"delete_object\""};
  for (size_t i = 0; i < sizeof(features) / sizeof(*features); ++i) {
    snprintf(caps, sizeof(caps),
             "{\"checksum\":\"sha256\",\"features\":[%s],\"identity\":\"%064d\","
             "\"limits\":{\"batch_max\":256,\"metadata_max\":1048576,\"object_max\":2147483648},"
             "\"mode\":\"cas-store\",\"protocol\":\"dml-remote-adapter-v1\"}", features[i], 1);
    SERVICE(dml_endpoint_validate_capabilities(DML_ENDPOINT_CAS_STORE, BYTES(caps), NULL));
  }
  const char *valid[] = {"[0,0]", "[7,9]", "[0,2147483647]",
                         "[18446744073709551615,18446744073709551615]"};
  const char *invalid[] = {"null", "true", "[]", "[0]", "[0,1,2]", "[true,1]",
                           "[-1,0]", "[1,0]", "[0,2147483648]",
                           "[0,18446744073709551615]", "[0,18446744073709551616]"};
  char req[256];
  for (size_t i = 0; i < sizeof(valid) / sizeof(*valid); ++i) {
    snprintf(req, sizeof(req), "{\"key\":\"x\",\"op\":\"get\",\"range\":%s}", valid[i]);
    SERVICE(dml_endpoint_validate_request(DML_ENDPOINT_CAS_STORE, BYTES(req), NULL));
  }
  for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
    snprintf(req, sizeof(req), "{\"key\":\"x\",\"op\":\"get\",\"range\":%s}", invalid[i]);
    CHECK(dml_endpoint_validate_request(DML_ENDPOINT_CAS_STORE, BYTES(req), NULL) == DML_SERVICE_PROTOCOL_ERROR);
  }
  strcpy(req, "{\"key\":\"x\",\"op\":\"get\",\"range\":[7,9]}");
  char reply[160];
  snprintf(reply, sizeof(reply), "{\"ok\":{\"sha256\":\"%064d\",\"size\":3}}", 1);
  SERVICE(dml_endpoint_validate_reply(DML_ENDPOINT_CAS_STORE, BYTES(req), BYTES(reply), NULL));
  snprintf(reply, sizeof(reply), "{\"ok\":{\"sha256\":\"%064d\",\"size\":4}}", 1);
  CHECK(dml_endpoint_validate_reply(DML_ENDPOINT_CAS_STORE, BYTES(req), BYTES(reply), NULL) == DML_SERVICE_PROTOCOL_ERROR);
  CHECK(dml_endpoint_validate_request(DML_ENDPOINT_CAS_STORE,
      BYTES("{\"op\":\"get_metadata\",\"range\":[0,0]}"), NULL) == DML_SERVICE_PROTOCOL_ERROR);
  CHECK(dml_endpoint_validate_request(DML_ENDPOINT_REPOSITORY, BYTES(req), NULL) == DML_SERVICE_PROTOCOL_ERROR);
}
static dml_object_id put(dml_txn *tx, dml_object_input input) {
  dml_buffer bytes = {0};
  dml_object_id id;
  OK(dml_object_encode(&input, &bytes, NULL));
  OK(dml_txn_put_object(tx, input.type, bytes.data, bytes.len, &id, NULL));
  dml_buffer_free(&bytes);
  return id;
}
static void hex(char *out, const uint8_t *bytes, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    out[i * 2] = "0123456789abcdef"[bytes[i] >> 4];
    out[i * 2 + 1] = "0123456789abcdef"[bytes[i] & 15];
  }
  out[n * 2] = 0;
}
static void copied_field(const char *reply, const char *key, char out[65]) {
  char find[100];
  snprintf(find, sizeof(find), "\"%s\":\"", key);
  const char *p = strstr(reply, find);
  CHECK(p);
  memcpy(out, p + strlen(find), 64);
  out[64] = 0;
}
static char *request(dml_endpoint *h, const char *json) {
  dml_endpoint_action a = {0};
  dml_service_error error = {0};
  dml_service_code code = dml_endpoint_request(h, BYTES(json), &a, &error);
  if (code) {
    fprintf(stderr, "request %s: %s/%s %s\n", json, dml_service_code_name(code),
            dml_status_name(error.cause), error.detail);
    exit(1);
  }
  CHECK(a.kind == DML_ENDPOINT_REPLY);
  char *result = malloc(a.bytes.len + 1);
  CHECK(result);
  memcpy(result, a.bytes.data, a.bytes.len);
  result[a.bytes.len] = 0;
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_advance(h, (dml_bytes){0}, &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_DONE || a.kind == DML_ENDPOINT_CLOSE);
  return result;
}
static void rejected_request(dml_endpoint *h, const char *json,
                             dml_service_code expected) {
  dml_endpoint_action a = {0};
  CHECK(dml_endpoint_request(h, BYTES(json), &a, NULL) == expected);
  CHECK(a.kind == DML_ENDPOINT_DONE && !a.bytes.data && !a.bytes.len &&
        !a.size);
}
int main(int argc, char **argv) {
  CHECK(argc == 2);
  CHECK(mkdir_private(argv[1]) == 0);
  range_checks();
  SERVICE(dml_endpoint_validate_capabilities(DML_ENDPOINT_REPOSITORY,
                                             BYTES(repository_caps), NULL));
  SERVICE(dml_endpoint_validate_capabilities(DML_ENDPOINT_CAS_STORE,
                                             BYTES(cas_caps), NULL));
  CHECK(dml_endpoint_validate_capabilities(DML_ENDPOINT_REPOSITORY, BYTES("{}"),
                                           NULL) ==
        DML_SERVICE_UNSUPPORTED_PROFILE);
  CHECK(dml_endpoint_validate_capabilities(
            DML_ENDPOINT_REPOSITORY, (dml_bytes){0}, NULL) != DML_SERVICE_OK);
  union {
    dml_service_error error;
    char json[1024];
  } aliased;
  strcpy(aliased.json, repository_caps);
  CHECK(dml_endpoint_validate_capabilities(
            DML_ENDPOINT_REPOSITORY, BYTES(aliased.json), &aliased.error) ==
        DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!strcmp(aliased.json, repository_caps));
  CHECK(dml_endpoint_validate_request(DML_ENDPOINT_SSH,
                                      BYTES("{\"op\":\"has_batch\"}"),
                                      NULL) == DML_SERVICE_PROTOCOL_ERROR);
  CHECK(dml_endpoint_validate_result(BYTES("gc_collect"),
                                     BYTES("{\"removed\":true}"),
                                     NULL) == DML_SERVICE_PROTOCOL_ERROR);
  SERVICE(dml_endpoint_validate_result(BYTES("gc_collect"),
                                       BYTES("{\"removed\":0}"), NULL));
  CHECK(dml_endpoint_validate_reply(
            DML_ENDPOINT_CAS_STORE, BYTES("{\"key\":\"x\",\"op\":\"head\"}"),
            BYTES("{\"ok\":{}}"), NULL) == DML_SERVICE_PROTOCOL_ERROR);
#ifdef DML_ENDPOINT_TEST_DRIVER
  allocation_checks();
#endif
  char path[4096];
  CHECK(snprintf(path, sizeof(path), "%s/repo", argv[1]) > 0);
  dml_repo *repo = NULL;
  dml_txn *tx = NULL;
  dml_repo_options options = {true, 64u << 20};
  OK(dml_repo_open(path, &options, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  dml_object_id tree = put(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_input input = {.type = DML_REC_COMMIT};
  input.value.commit.tree = tree;
  dml_object_id root = put(tx, input);
  OK(dml_txn_ref_create(tx, BYTES("main"), &root, NULL));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_repo_close(&repo, NULL));
  char root_hex[33];
  hex(root_hex, root.bytes, 16);
  dml_endpoint_options endpoint_options = {path, 64u << 20, 0, 0,
                                           DML_ENDPOINT_SSH};
  dml_endpoint *endpoint = NULL;
#ifdef DML_ENDPOINT_TEST_DRIVER
  size_t create_failures = 0, request_failures = 0;
  for (size_t i = 1; i <= 160; ++i) {
    dml_endpoint *h = NULL;
    allocation_count = 0;
    allocation_fail = i;
    dml_service_code code = dml_endpoint_create(&endpoint_options, &h, NULL);
    allocation_fail = 0;
    if (code) {
      CHECK(code == DML_SERVICE_RESOURCE_ERROR);
      CHECK(!h);
      ++create_failures;
    }
    dml_endpoint_destroy(h);
  }
  for (size_t i = 1; i <= 160; ++i) {
    dml_endpoint *h = NULL;
    SERVICE(dml_endpoint_create(&endpoint_options, &h, NULL));
    dml_endpoint_action action = {0};
    allocation_count = 0;
    allocation_fail = i;
    dml_service_code code =
        dml_endpoint_request(h,
                             BYTES("{\"op\":\"capabilities\",\"profile\":\"dml-"
                                   "incremental-sync-v1\"}"),
                             &action, NULL);
    allocation_fail = 0;
    if (code) {
      CHECK(code == DML_SERVICE_RESOURCE_ERROR);
      CHECK(!action.kind && !action.bytes.data && !action.bytes.len &&
            !action.size);
      ++request_failures;
    }
    dml_endpoint_destroy(h);
  }
  CHECK(create_failures >= 3 && request_failures >= 10);
#endif
  CHECK(dml_endpoint_create(NULL, &endpoint, NULL) ==
        DML_SERVICE_INVALID_ARGUMENT);
  SERVICE(dml_endpoint_create(&endpoint_options, &endpoint, NULL));
  char original_path_first = path[0];
  path[0] = '!';
  endpoint_options.path = "mutated caller options";
  endpoint_options.grants = DML_ENDPOINT_ALL_GRANTS;
  rejected_request(endpoint, "{\"op\":\"list_heads\"}",
                   DML_SERVICE_UNSUPPORTED_PROFILE);
  char *reply = request(
      endpoint,
      "{\"op\":\"capabilities\",\"profile\":\"dml-incremental-sync-v1\"}");
  CHECK(strstr(reply, "\"ref_kinds\":[\"head\",\"tag\"]"));
  CHECK(!strstr(reply, "native_gc"));
  free(reply);
  path[0] = original_path_first;
  endpoint_options.path = path;
  endpoint_options.grants = 0;
  rejected_request(endpoint, "{\"op\":\"gc_collect\"}",
                   DML_SERVICE_UNSUPPORTED_PROFILE);
  rejected_request(endpoint, "{\"op\":\"staging_inspect\"}",
                   DML_SERVICE_UNSUPPORTED_PROFILE);
  char json[8192];
  snprintf(json, sizeof(json),
           "{\"expected\":\"%s\",\"op\":\"delete_head\",\"ref\":\"main\"}",
           root_hex);
  rejected_request(endpoint, json, DML_SERVICE_UNSUPPORTED_PROFILE);
  reply = request(endpoint, "{\"op\":\"list_refs\"}");
  CHECK(strstr(reply, root_hex));
  free(reply);
  dml_endpoint_action dirty = {.size = 1};
  CHECK(dml_endpoint_request(endpoint, BYTES("{\"op\":\"list_heads\"}"), &dirty,
                             NULL) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dirty.size == 1);
  snprintf(json, sizeof(json),
           "{\"op\":\"select\",\"ref\":\"main\",\"root\":\"%s\"}", root_hex);
  reply = request(endpoint, json);
  char manifest[65], stream[65];
  copied_field(reply, "manifest_sha256", manifest);
  copied_field(reply, "stream_sha256", stream);
  free(reply);
  snprintf(json, sizeof(json),
           "{\"items\":[{\"digest\":\"%s\",\"size\":null}],\"kind\":"
           "\"manifests\",\"op\":\"has_batch\"}",
           manifest);
  reply = request(endpoint, json);
  CHECK(!strcmp(reply, "{\"ok\":[true]}"));
  free(reply);
  char intent[4096];
  snprintf(intent,sizeof(intent),
      "{\"action\":\"push\",\"local\":null,\"manifest_sha256\":null,\"operation_id\":\"packed-reject\",\"pointers\":[],\"profile\":\"dml-sync-operation-v1\",\"roots\":[\"%s\"],\"stream_sha256\":null,\"target\":{\"backend\":\"plugin\",\"label\":\"x\"},\"updates\":[{\"expected\":null,\"kind\":\"head\",\"name\":\"packed-forbidden\",\"op\":\"put\",\"target\":\"%s\"}],\"version\":1}",root_hex,root_hex);
  const char *packed_ops[]={"publish","lookup","publish_batch","lookup_batch"};
  for(size_t i=0;i<4;i++) {
    snprintf(json,sizeof(json),"{\"intent\":%s,\"op\":\"%s\"}",intent,packed_ops[i]);
    CHECK(dml_endpoint_validate_request(DML_ENDPOINT_SSH,BYTES(json),NULL)==DML_SERVICE_PROTOCOL_ERROR);
    CHECK(dml_endpoint_validate_request(DML_ENDPOINT_REPOSITORY,BYTES(json),NULL)==DML_SERVICE_PROTOCOL_ERROR);
    rejected_request(endpoint,json,DML_SERVICE_PROTOCOL_ERROR);
  }
  snprintf(
      intent, sizeof(intent),
      "{\"action\":\"push\",\"local\":null,\"manifest_sha256\":\"%s\","
      "\"operation_id\":\"native-endpoint\",\"pointers\":[{\"manifest_sha256\":"
      "\"%s\",\"ref_kind\":\"head\",\"root\":\"%s\",\"stream_sha256\":\"%s\"}],"
      "\"profile\":\"dml-sync-operation-v1\",\"roots\":[\"%s\"],\"stream_"
      "sha256\":\"%s\",\"target\":{\"backend\":\"plugin\",\"label\":\"x\"},"
      "\"updates\":[{\"expected\":null,\"kind\":\"head\",\"name\":\"copy\","
      "\"op\":\"put\",\"target\":\"%s\"}],\"version\":1}",
      manifest, manifest, root_hex, stream, root_hex, stream, root_hex);
  snprintf(json, sizeof(json), "{\"intent\":%s,\"op\":\"publish_batch\"}",
           intent);
  reply = request(endpoint, json);
  CHECK(strstr(reply, "\"copy\""));
  free(reply);
  snprintf(json, sizeof(json), "{\"intent\":%s,\"op\":\"lookup_batch\"}",
           intent);
  reply = request(endpoint, json);
  CHECK(strstr(reply, root_hex));
  free(reply);
  reply = request(
      endpoint,
      "{\"op\":\"inspect_receipt\",\"operation_id\":\"native-endpoint\"}");
  CHECK(strstr(reply, "\"profile\":\"dml-push-receipt-v1\""));
  free(reply);
  /* Known SHA256('x') exercises native streamed put/get and truncated cleanup.
   */
  const char *digest =
      "2d711642b726b04401627ca9fbac32f5c8530fb1903cc4db02258717921a4881";
  snprintf(json, sizeof(json),
           "{\"digest\":\"%s\",\"kind\":\"pieces\",\"op\":\"put\",\"scope\":"
           "null,\"size\":1}",
           digest);
#ifdef DML_ENDPOINT_TEST_DRIVER
  size_t advance_failures = 0;
  for (size_t i = 1; i <= 120; ++i) {
    dml_endpoint *h = NULL;
    SERVICE(dml_endpoint_create(&endpoint_options, &h, NULL));
    char *caps_reply = request(
        h, "{\"op\":\"capabilities\",\"profile\":\"dml-incremental-sync-v1\"}");
    free(caps_reply);
    dml_endpoint_action pending = {0};
    SERVICE(dml_endpoint_request(h, BYTES(json), &pending, NULL));
    CHECK(pending.kind == DML_ENDPOINT_READ);
    memset(&pending, 0, sizeof(pending));
    allocation_count = 0;
    allocation_fail = i;
    dml_service_code code = dml_endpoint_advance(h, BYTES("x"), &pending, NULL);
    allocation_fail = 0;
    if (code) {
      CHECK(code == DML_SERVICE_RESOURCE_ERROR);
      CHECK(!pending.kind && !pending.bytes.data && !pending.bytes.len &&
            !pending.size);
      ++advance_failures;
    }
    dml_endpoint_destroy(h);
  }
  CHECK(advance_failures >= 3);
#endif
  dml_endpoint_action a = {0};
  SERVICE(dml_endpoint_request(endpoint, BYTES(json), &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_READ && a.size == 1);
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_advance(endpoint, BYTES("x"), &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_REPLY);
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_advance(endpoint, (dml_bytes){0}, &a, NULL));
  snprintf(json, sizeof(json),
           "{\"digest\":\"%s\",\"kind\":\"pieces\",\"op\":\"get\",\"scope\":"
           "null,\"size\":1}",
           digest);
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_request(endpoint, BYTES(json), &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_REPLY);
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_advance(endpoint, (dml_bytes){0}, &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_WRITE && a.bytes.len == 1 &&
        a.bytes.data[0] == 'x');
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_advance(endpoint, (dml_bytes){0}, &a, NULL));
  CHECK(a.kind == DML_ENDPOINT_DONE);
  snprintf(json, sizeof(json),
           "{\"digest\":\"%s\",\"kind\":\"pieces\",\"op\":\"put\",\"scope\":"
           "null,\"size\":2}",
           digest);
  memset(&a, 0, sizeof(a));
  SERVICE(dml_endpoint_request(endpoint, BYTES(json), &a, NULL));
  memset(&a, 0, sizeof(a));
  CHECK(dml_endpoint_advance(endpoint, (dml_bytes){0}, &a, NULL) ==
        DML_SERVICE_PROTOCOL_ERROR);
  CHECK(!a.bytes.data && a.kind == DML_ENDPOINT_DONE);
  reply = request(endpoint, "{\"op\":\"close\"}");
  free(reply);
  dml_endpoint_destroy(endpoint);
  endpoint = NULL;
  endpoint_options.grants = DML_ENDPOINT_ALL_GRANTS;
  SERVICE(dml_endpoint_create(&endpoint_options, &endpoint, NULL));
  reply = request(
      endpoint,
      "{\"op\":\"capabilities\",\"profile\":\"dml-incremental-sync-v1\"}");
  CHECK(strstr(reply, "native_gc"));
  free(reply);
  reply = request(endpoint, "{\"op\":\"gc_inspect\"}");
  CHECK(strstr(reply, "\"clean\":true"));
  free(reply);
  reply = request(endpoint, "{\"op\":\"gc_collect\"}");
  CHECK(strstr(reply, "\"removed\":0"));
  free(reply);
#ifdef DML_ENDPOINT_TEST_DRIVER
  /* Test-copy-only reduced envelope ceiling proves early bounded enumeration;
   * neither the ceiling nor allocator hooks enter installed libdml. */
  OK(dml_repo_open(path, &options, &repo, NULL));
  OK(dml_txn_begin(repo, DML_TXN_WRITE, &tx, NULL));
  for (size_t i = 0; i < 200; ++i) {
    char name[32];
    snprintf(name, sizeof(name), "bounded-%03zu", i);
    OK(dml_txn_ref_create(tx, BYTES(name), &root, NULL));
  }
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_repo_close(&repo, NULL));
  rejected_request(endpoint, "{\"op\":\"list_heads\"}",
                   DML_SERVICE_INVALID_BOUNDS);
  rejected_request(endpoint, "{\"op\":\"list_refs\"}",
                   DML_SERVICE_INVALID_BOUNDS);
  for (size_t i = 0; i < 8; ++i) {
    char another[4096];
    strcpy(another, intent);
    char *operation = strstr(another, "native-endpoint");
    CHECK(operation);
    operation[strlen("native-endpoint") - 1] = (char)('0' + i);
    char *name = strstr(another, "\"name\":\"copy\"");
    CHECK(name);
    name[strlen("\"name\":\"cop")] = (char)('0' + i);
    snprintf(json, sizeof(json), "{\"intent\":%s,\"op\":\"publish_batch\"}",
             another);
    reply = request(endpoint, json);
    free(reply);
  }
  rejected_request(endpoint, "{\"op\":\"list_receipts\"}",
                   DML_SERVICE_INVALID_BOUNDS);
#endif
  dml_endpoint_destroy(endpoint);
  endpoint = NULL;
  endpoint_options.protocol = DML_ENDPOINT_REPOSITORY;
  SERVICE(dml_endpoint_create(&endpoint_options, &endpoint, NULL));
  reply = request(endpoint, "{\"backend\":\"plugin\",\"op\":\"capabilities\","
                            "\"protocol\":\"dml-remote-adapter-v1\",\"runtime_"
                            "options\":{},\"target\":{\"label\":\"x\"}}");
  CHECK(strstr(reply, "\"mode\":\"repository\""));
  free(reply);
  reply = request(endpoint, "{\"op\":\"tip\",\"ref\":\"main\"}");
  CHECK(strstr(reply, root_hex));
  free(reply);
  reply = request(endpoint, "{\"op\":\"close\"}");
  free(reply);
  dml_endpoint_destroy(endpoint);
  endpoint = NULL;
  endpoint_options.protocol = DML_ENDPOINT_CAS_STORE;
  CHECK(dml_endpoint_create(&endpoint_options, &endpoint, NULL) ==
            DML_SERVICE_INVALID_ARGUMENT &&
        !endpoint);
  endpoint_options.protocol = DML_ENDPOINT_SSH;
  endpoint_options.grants = 128;
  CHECK(dml_endpoint_create(&endpoint_options, &endpoint, NULL) ==
            DML_SERVICE_INVALID_ARGUMENT &&
        !endpoint);
  endpoint_options.grants = 0;
  endpoint_options.receipt_ttl_seconds = 1;
  CHECK(dml_endpoint_create(&endpoint_options, &endpoint, NULL) ==
            DML_SERVICE_INVALID_ARGUMENT &&
        !endpoint);
  puts("Strict current-v1 validators, native dispatch/publication/receipts, "
       "bounded payload actions and independent grants passed.");
  return 0;
}

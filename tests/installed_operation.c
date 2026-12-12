/* Installed C-only operation consumer: no Python or private/vendor headers. */
#include <dml/operation.h>
#include <dml/dml.h>
#include <assert.h>
#include <string.h>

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
int main(void) {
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

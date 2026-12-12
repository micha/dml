/* Independent installed C consumer: no Python or private/vendor headers. */
#include <dml/structured.h>
#include <dml/dml.h>
#include <assert.h>
#include <string.h>

static dml_bytes bytes(const char *text) {
  dml_bytes result = {(const uint8_t *)text, strlen(text)};
  return result;
}

static void canonical(const char *input, const char *expected) {
  dml_structured_options options = {4096, 4096, false};
  dml_buffer out = {0};
  dml_service_error error = {0};
  assert(dml_structured_canonicalize(bytes(input), &options, &out, &error) == DML_SERVICE_OK);
  assert(out.len == strlen(expected) && memcmp(out.data, expected, out.len) == 0);
  options.require_canonical = true;
  dml_buffer copy = {0};
  dml_bytes canonical_bytes = {out.data, out.len};
  assert(dml_structured_canonicalize(canonical_bytes, &options, &copy, &error) == DML_SERVICE_OK);
  dml_buffer_free(&copy);
  dml_buffer_free(&out);
  assert(out.data == NULL && out.len == 0);
}

int main(void) {
  canonical("{\"z\":1.0,\"a\":18446744073709551616}", "{\"a\":18446744073709551616,\"z\":1.0}");
  canonical("[-0.0,1e-6,1e-5,1e16,5e-324]", "[-0.0,1e-06,1e-05,1e+16,5e-324]");
  canonical("{\"\\ud800\\udc00\":\"\\u00e9/\",\"\\ue000\":true}",
            "{\"\\ue000\":true,\"\\ud800\\udc00\":\"\\u00e9/\"}");
  canonical("{\"profile\":\"wire\",\"backend\":\"s3\"}", "{\"backend\":\"s3\",\"profile\":\"wire\"}");
  dml_structured_options options = {4096, 4096, true};
  dml_service_error error = {0};
  dml_buffer out = {0};
  assert(dml_structured_canonicalize(bytes(" {\"a\":1}"), &options, &out, &error) != DML_SERVICE_OK);
  assert(out.data == NULL && out.len == 0);
  assert(dml_structured_target(bytes("ssh"), bytes("{\"host\":\"example.org\"}"), true, &out, &error) == DML_SERVICE_OK);
  dml_buffer_free(&out);
  assert(dml_structured_target(bytes("plugin"), bytes("{\"nested\":[{\"CrEdEnTiAlS\":{}}]}"), false, &out, &error) == DML_SERVICE_INVALID_ARGUMENT);
  assert(out.data == NULL && out.len == 0);
  assert(dml_structured_target(bytes("plugin"), bytes("{\"nested\":[{\"custom\":1.0}]}"), false, &out, &error) == DML_SERVICE_OK);
  dml_buffer_free(&out);
  const char *bad[] = {"{\"a\":1,\"a\":2}", "1e400", "NaN", "\"\\ud800\"", "{\"\\u0000\":1}"};
  for (size_t i = 0; i < sizeof bad / sizeof *bad; ++i) {
    assert(dml_structured_canonicalize(bytes(bad[i]), &options, &out, &error) != DML_SERVICE_OK);
    assert(out.data == NULL && out.len == 0);
  }
  return 0;
}

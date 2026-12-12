#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dml/structured.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "structured:%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define B(s) ((dml_bytes){(const uint8_t *)(s), sizeof(s)-1})
static size_t allocations, fail_allocation;
void *dml_structured_test_malloc(size_t n) { return ++allocations == fail_allocation ? NULL : malloc(n); }
void *dml_structured_test_realloc(void *p, size_t n) { return ++allocations == fail_allocation ? NULL : realloc(p,n); }
static const dml_structured_options defaults = {DML_STRUCTURED_MAX_SIZE,DML_STRUCTURED_MAX_SIZE,false};
static void canonical(dml_bytes input, const char *expected) {
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_structured_canonicalize(input,&defaults,&out,&error);
  if (code) fprintf(stderr,"code=%s detail=%s\n",dml_service_code_name(code),error.detail);
  CHECK(code == DML_SERVICE_OK); CHECK(out.len == strlen(expected)); CHECK(!memcmp(out.data,expected,out.len));
  dml_structured_options strict = defaults; strict.require_canonical = true;
  dml_buffer copy = {0}; CHECK(dml_structured_canonicalize((dml_bytes){out.data,out.len},&strict,&copy,&error) == DML_SERVICE_OK);
  dml_buffer_free(&out); dml_buffer_free(&copy);
}
static void rejected(dml_bytes input, dml_service_code expected) {
  dml_buffer out = {0}; dml_service_error error = {0};
  CHECK(dml_structured_canonicalize(input,&defaults,&out,&error) == expected);
  CHECK(out.data == NULL && out.len == 0); CHECK(error.code == expected);
}
static void target(dml_bytes backend, dml_bytes input, bool valid) {
  dml_buffer out = {0}; dml_service_error error = {0};
  CHECK(dml_structured_target(backend,input,false,&out,&error) == (valid ? DML_SERVICE_OK : DML_SERVICE_INVALID_ARGUMENT));
  if (valid) { CHECK(out.len > 0); dml_buffer_free(&out); }
  else CHECK(out.data == NULL && out.len == 0);
}
static void faults(dml_bytes input, bool remote) {
  dml_buffer out = {0}; dml_service_error error = {0};
  allocations = fail_allocation = 0;
  CHECK((remote ? dml_structured_target(B("custom"),input,false,&out,&error) :
      dml_structured_canonicalize(input,&defaults,&out,&error)) == DML_SERVICE_OK);
  size_t count = allocations; CHECK(count > 0); dml_buffer_free(&out);
  for (size_t i = 1; i <= count; i++) {
    allocations = 0; fail_allocation = i;
    dml_service_code code = remote ? dml_structured_target(B("custom"),input,false,&out,&error) :
        dml_structured_canonicalize(input,&defaults,&out,&error);
    if (code != DML_SERVICE_RESOURCE_ERROR) fprintf(stderr,"fault %zu/%zu: %s\n",i,count,dml_service_code_name(code));
    CHECK(code == DML_SERVICE_RESOURCE_ERROR); CHECK(error.cause == DML_OUT_OF_MEMORY);
    CHECK(out.data == NULL && out.len == 0);
  }
  fail_allocation = 0;
}
int main(void) {
  canonical(B(" {\"z\":-0,\"b\":1e0,\"a\":-0.0} "),"{\"a\":-0.0,\"b\":1.0,\"z\":0}");
  canonical(B("[-1e-999,1e-999,-0,0]"),"[-0.0,0.0,0,0]");
  canonical(B("[0.0001,0.00001,1e15,1e16,1e20,1e-7,5e-324,1.7976931348623157e308]"),
      "[0.0001,1e-05,1000000000000000.0,1e+16,1e+20,1e-07,5e-324,1.7976931348623157e+308]");
  canonical(B("[2.4703282292062327208828439643411068618252990130716238221279284125033775363510437593264991818081799618989828234772285886546332835517796989819938739800539093906315035659515570226392290858392449105184435931802849936536152500319370457678249219365623669863658480757001585769269903706311928279558551332927834338409351978015531246597263579574622766465272827220056374006485499977096599470454020828166226237857393450736339007967761930577506740176324673600968951340535537458516661134223766678604162159680461914467291840300530057530849048765391711386591646239524912623653881879636239373280423891018672348497668235089863388587925628302755995657524455507255189313690836254779186948667994968324049705821028513185451396213837722826145437693412532098591327667236328125e-324]"),"[0.0]");
  canonical(B("{\"\\ud83d\\ude00\":\"/\\b\\t\\n\\f\\r\\u0001\\\\\\\"\",\"\\ue000\":null,\"a\":\"\\u0000\"}"),
      "{\"a\":\"\\u0000\",\"\\ue000\":null,\"\\ud83d\\ude00\":\"/\\b\\t\\n\\f\\r\\u0001\\\\\\\"\"}");
  canonical(B("[123456789012345678901234567890123456789012345678901234567890,-12345678901234567890,true,false,null]"),
      "[123456789012345678901234567890123456789012345678901234567890,-12345678901234567890,true,false,null]");
  rejected(B("{\"a\":1,\"a\":2}"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("{\"a\":1,\"\\u0061\":2}"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("{\"\\u0000\":1}"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("\"\\ud800\""),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("\"\\udfff\""),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("\"\xc0\xaf\""),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("NaN"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("Infinity"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("1e309"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("[01]"),DML_SERVICE_INVALID_ARGUMENT);
  rejected(B("[]x"),DML_SERVICE_INVALID_ARGUMENT);
  target(B("filesystem"),B("{\"repository\":\"/not-opened\"}"),true);
  target(B("filesystem"),B("{\"repository\":\"relative\"}"),false);
  target(B("ssh"),B("{\"host\":\"peer.example-1\"}"),true);
  target(B("ssh"),B("{\"host\":\"user@host\"}"),false);
  target(B("ssh"),B("{\"host\":\"peer\",\"extra\":1}"),false);
  target(B("s3"),B("{\"bucket\":\"sample-bucket\",\"prefix\":\"dml/repo\",\"region\":\"us-east-1\"}"),true);
  target(B("s3"),B("{\"bucket\":\"127.0.0.1\",\"prefix\":\"x\",\"region\":\"us-east-1\"}"),false);
  target(B("s3"),B("{\"bucket\":\"sample-bucket\",\"prefix\":\"../x\",\"region\":\"us-east-1\"}"),false);
  target(B("custom"),B("{\"a\":[{\"scope\":1.0}],\"x\":\"ok\"}"),true);
  target(B("custom"),B("{\"a\":[{\"TIMEOUT\":1}]}"),false);
  target(B("custom"),B("{\"private_\\u212aey\":1}"),false);
  target(B("custom"),B("{\"x\":\"\\u0000\"}"),false);
  target(B("custom"),B("[]"),false);
  target(B("bad/name"),B("{}"),false);
  char nested[132];
  memset(nested,'[',64); nested[64]='0'; memset(nested+65,']',64); nested[129]=0;
  canonical((dml_bytes){(uint8_t *)nested,129},nested);
  memset(nested,'[',65); nested[65]='0'; memset(nested+66,']',65); nested[131]=0;
  rejected((dml_bytes){(uint8_t *)nested,131},DML_SERVICE_INVALID_BOUNDS);
  dml_buffer out = {0}; dml_service_error error = {0};
  char large[5009];
  memset(large,'7',5000); large[5000]=0;
  canonical((dml_bytes){(uint8_t *)large,5000},large);
  /* A target exactly at its canonical byte limit succeeds, one byte more
   * rejects; integers are never rounded through binary64. */
  memcpy(large,"{\"n\":",5); memset(large+5,'7',4090); large[4095]='}'; large[4096]=0;
  CHECK(dml_structured_target(B("custom"),(dml_bytes){(uint8_t *)large,4096},true,&out,&error) == DML_SERVICE_OK);
  CHECK(out.len == 4096); dml_buffer_free(&out);
  large[4095]='7'; large[4096]='}';
  CHECK(dml_structured_target(B("custom"),(dml_bytes){(uint8_t *)large,4097},false,&out,&error) == DML_SERVICE_INVALID_BOUNDS);
  dml_structured_options small = {2,2,false};
  CHECK(dml_structured_canonicalize(B("null"),&small,&out,&error) == DML_SERVICE_INVALID_BOUNDS);
  small = (dml_structured_options){32,2,false};
  CHECK(dml_structured_canonicalize(B("\"\\u00e9\""),&small,&out,&error) == DML_SERVICE_INVALID_BOUNDS);
  small = (dml_structured_options){32,32,true};
  CHECK(dml_structured_canonicalize(B("{ \"x\":1}"),&small,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  out.len = 1; CHECK(dml_structured_canonicalize(B("null"),&defaults,&out,&error) == DML_SERVICE_INVALID_ARGUMENT && out.len == 1); out.len = 0;
  uint8_t sentinel = 123; out.data = &sentinel;
  CHECK(dml_structured_canonicalize(B("null"),&defaults,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(out.data == &sentinel && out.len == 0 && sentinel == 123);
  CHECK(dml_structured_target(B("custom"),B("{}"),false,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(out.data == &sentinel && out.len == 0 && sentinel == 123); out.data = NULL;
  CHECK(dml_structured_canonicalize(B("null"),NULL,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  error.code = DML_SERVICE_CONFLICT;
  CHECK(dml_structured_canonicalize(B("null"),&defaults,NULL,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(error.code == DML_SERVICE_CONFLICT);
  CHECK(dml_structured_target(B("custom"),B("{}"),false,NULL,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(error.code == DML_SERVICE_CONFLICT);
  CHECK(dml_structured_canonicalize(B("null"),&defaults,&out,(dml_service_error *)&out) == DML_SERVICE_INVALID_ARGUMENT && !out.len);
  CHECK(dml_structured_canonicalize((dml_bytes){(uint8_t *)&out,sizeof(out)},&defaults,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  memcpy(error.detail,"null",4);
  CHECK(dml_structured_canonicalize((dml_bytes){(const uint8_t *)error.detail,4},&defaults,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(error.code == DML_SERVICE_CONFLICT && !memcmp(error.detail,"null",4));
  dml_structured_options alias_options = defaults;
  CHECK(dml_structured_canonicalize(B("null"),&alias_options,(dml_buffer *)&alias_options,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(alias_options.max_input == defaults.max_input && alias_options.max_output == defaults.max_output && !alias_options.require_canonical);
  CHECK(error.code == DML_SERVICE_CONFLICT);
  CHECK(dml_structured_canonicalize((dml_bytes){(const uint8_t *)&defaults,sizeof(defaults)},&defaults,&out,&error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(error.code == DML_SERVICE_CONFLICT && out.data == NULL && out.len == 0);
  const dml_bytes fixture = B("{\"z\":[1.2345678901234567890123456789,\"non-ASCII: \\u00e9\",{}],\"a\":-0.0}");
  faults(fixture,false); faults(fixture,true);
  const char *locales[] = {"de_DE.UTF-8","fr_FR.UTF-8","C"};
  for (size_t i=0;i<sizeof(locales)/sizeof(*locales);i++) if (setlocale(LC_NUMERIC,locales[i])) {
    canonical(B("[1.5,1e-7]"),"[1.5,1e-07]");
    printf("numeric locale parity: %s\n",locales[i]);
  }
  puts("native structured canonicalization, target schemas, bounds and allocation faults passed");
  return 0;
}

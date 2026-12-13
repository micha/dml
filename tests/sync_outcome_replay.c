/* Test-only observation dispatcher: exactly one public C API call per arg. */
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
  dml_sync_outcome *h = NULL;
  for (int i = 1; i < argc; ++i) {
    const char *op = argv[i];
    dml_service_code code = DML_SERVICE_OK;
    dml_sync_outcome_info info = {0};
    bool inspected = false;
    if (!strcmp(op, "create")) code = dml_sync_outcome_create(&h, NULL);
    else if (!strcmp(op, "destroy")) { dml_sync_outcome_destroy(h); h = NULL; }
    else if (!strcmp(op, "inspect")) {
      code = dml_sync_outcome_inspect(h, &info, NULL); inspected = !code;
    } else if (!strncmp(op, "request:", 8)) {
      const char *name = op + 8;
      code = dml_sync_outcome_request(h,
          (dml_bytes){(const uint8_t *)name, strlen(name)}, NULL);
    } else if (!strncmp(op, "reply:", 6)) {
      const char *name = op + 6;
      code = dml_sync_outcome_reply(h,
          (dml_bytes){(const uint8_t *)name, strlen(name)}, false, true, NULL);
    } else if (!strcmp(op, "cas_false")) {
      code = dml_sync_outcome_reply(h, (dml_bytes){0}, false, false, NULL);
    } else if (!strcmp(op, "terminal_reject")) {
      const char *status = "conflict";
      code = dml_sync_outcome_reply(h,
          (dml_bytes){(const uint8_t *)status, strlen(status)}, true, true, NULL);
    } else {
      char *end = NULL;
      long value = strtol(op, &end, 10);
      if (!*op || *end || value < -100 || value > 100) return 2;
      code = dml_sync_outcome_event(h, (dml_sync_outcome_event_kind)value, NULL);
    }
    /* Names, unlike service calls, have no state or side effects. */
    printf("{\"op\":\"%s\",\"status\":\"%s\",\"attempted\":%s,"
           "\"finalized\":%s,\"uncertain\":%s,\"outcome\":\"%s\",\"failure\":\"%s\"}\n",
           op, dml_service_code_name(code), info.attempted ? "true" : "false",
           info.finalized ? "true" : "false", info.uncertain ? "true" : "false",
           inspected && info.finalized ? dml_sync_outcome_name(info.outcome) : "",
           inspected ? dml_service_code_name(info.failure) : "");
  }
  /* Histories explicitly destroy; no hidden API call per step or at shutdown. */
  return h ? 3 : 0;
}

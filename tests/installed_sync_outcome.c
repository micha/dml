/* Installed public sync.h consumer: no Python, process or repository. */
#include <dml/sync.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { \
  fprintf(stderr, "sync-outcome:%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) CHECK((x) == DML_SERVICE_OK)
#ifdef DML_SYNC_TEST_DRIVER
static int fail_allocation;
void *dml_sync_test_calloc(size_t count, size_t size) {
  return fail_allocation ? NULL : calloc(count, size);
}
#endif
static dml_sync_outcome_info inspect(dml_sync_outcome *h) {
  dml_sync_outcome_info info = {0};
  OK(dml_sync_outcome_inspect(h, &info, NULL));
  return info;
}
static dml_sync_outcome *create(void) {
  dml_sync_outcome *h = NULL;
  OK(dml_sync_outcome_create(&h, NULL));
  CHECK(h != NULL);
  return h;
}
static void event(dml_sync_outcome *h, dml_sync_outcome_event_kind e) {
  OK(dml_sync_outcome_event(h, e, NULL));
}
static void clean_close(dml_sync_outcome *h) {
  event(h, DML_SYNC_CLOSE_REQUEST); event(h, DML_SYNC_CLOSE_ACK);
  event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_OK); event(h, DML_SYNC_FINISH);
}
static void happy_paths(void) {
  for (int reply = DML_SYNC_REPLY_ACK; reply <= DML_SYNC_REPLY_REJECT; ++reply) {
    dml_sync_outcome *h = create();
    event(h, DML_SYNC_READ_REQUEST); event(h, DML_SYNC_REPLY_ACK);
    CHECK(!inspect(h).attempted && !inspect(h).finalized);
    event(h, DML_SYNC_MUTATION_ATTEMPT);
    event(h, (dml_sync_outcome_event_kind)reply);
    CHECK(inspect(h).attempted && !inspect(h).finalized);
    clean_close(h);
    dml_sync_outcome_info i = inspect(h);
    CHECK(i.finalized && !i.uncertain && !i.failure);
    CHECK(i.outcome == (reply == DML_SYNC_REPLY_ACK ? DML_SYNC_ACKNOWLEDGED : DML_SYNC_REJECTED));
    CHECK(dml_sync_outcome_event(h, DML_SYNC_TRANSPORT, NULL) == DML_SERVICE_INVALID_ARGUMENT);
    CHECK(inspect(h).outcome == i.outcome);
    dml_sync_outcome_destroy(h);
  }
  dml_sync_outcome *h = create();
  event(h, DML_SYNC_MUTATION_ATTEMPT); event(h, DML_SYNC_TERMINAL_REJECT);
  event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_OK); event(h, DML_SYNC_FINISH);
  CHECK(inspect(h).outcome == DML_SYNC_REJECTED);
  dml_sync_outcome_destroy(h);
  h = create();
  clean_close(h); CHECK(inspect(h).outcome == DML_SYNC_NOT_ATTEMPTED);
  dml_sync_outcome_destroy(h);
  h = create();
  event(h, DML_SYNC_MUTATION_ATTEMPT); event(h, DML_SYNC_REPLY_ACK);
  event(h, DML_SYNC_MUTATION_ATTEMPT); event(h, DML_SYNC_REPLY_REJECT);
  clean_close(h); CHECK(inspect(h).outcome == DML_SYNC_ACKNOWLEDGED);
  dml_sync_outcome_destroy(h);
}
static void failure_paths(void) {
  const dml_sync_outcome_event_kind faults[] = {
    DML_SYNC_TRANSPORT, DML_SYNC_FRAMING, DML_SYNC_EOF, DML_SYNC_TIMEOUT,
    DML_SYNC_CANCEL, DML_SYNC_NOISE, DML_SYNC_CLOSE_FAILED, DML_SYNC_EXIT_FAILED,
    DML_SYNC_REPLY_UNCERTAIN};
  for (size_t f = 0; f < sizeof(faults) / sizeof(*faults); ++f)
    for (int attempted = 0; attempted < 2; ++attempted)
      for (int reply = 0; reply < 3; ++reply) {
        /* Independent fixtures: prewrite/partial write, provisional ACK/reject. */
        if (faults[f] == DML_SYNC_REPLY_UNCERTAIN && reply) continue;
        dml_sync_outcome *h = create();
        event(h, attempted ? DML_SYNC_MUTATION_ATTEMPT : DML_SYNC_READ_REQUEST);
        if (reply) event(h, reply == 1 ? DML_SYNC_REPLY_ACK : DML_SYNC_REPLY_REJECT);
        event(h, faults[f]);
        dml_sync_outcome_info before = inspect(h);
        CHECK(!before.finalized && before.failure && before.uncertain == !!attempted);
        event(h, DML_SYNC_TRANSPORT); /* A later failure cannot repair uncertainty. */
        CHECK(inspect(h).failure == before.failure);
        event(h, DML_SYNC_FINISH);
        dml_sync_outcome_info i = inspect(h);
        CHECK(i.finalized && i.outcome == (attempted ? DML_SYNC_UNKNOWN : DML_SYNC_NOT_ATTEMPTED));
        dml_sync_outcome_destroy(h);
      }
  dml_sync_outcome *h = create();
  event(h, DML_SYNC_MUTATION_ATTEMPT); event(h, DML_SYNC_FINISH);
  CHECK(inspect(h).outcome == DML_SYNC_UNKNOWN); /* Absent reply/receipt is not rejection. */
  dml_sync_outcome_destroy(h);
  h = create();
  event(h, DML_SYNC_MUTATION_ATTEMPT); event(h, DML_SYNC_REPLY_ACK);
  event(h, DML_SYNC_CLOSE_REQUEST); event(h, DML_SYNC_CLOSE_ACK);
  event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_FAILED); event(h, DML_SYNC_FINISH);
  CHECK(inspect(h).outcome == DML_SYNC_UNKNOWN);
  dml_sync_outcome_destroy(h);
}
#define TEXT(s) (dml_bytes){(const uint8_t *)(s), strlen(s)}
static void projections(void) {
  const char *const operations[] = {"publish", "publish_batch", "cas_metadata", "put_immutable",
    "prune_receipt", "prune_receipts_older_than", "delete_head", "delete_tag",
    "delete_object", "gc_collect", "staging_cleanup"};
  for (size_t n = 0; n < sizeof(operations) / sizeof(*operations); ++n) {
    dml_sync_outcome *h = create();
    OK(dml_sync_outcome_request(h, TEXT(operations[n]), NULL));
    CHECK(inspect(h).attempted);
    OK(dml_sync_outcome_reply(h, (dml_bytes){0}, false, true, NULL));
    clean_close(h); CHECK(inspect(h).outcome == DML_SYNC_ACKNOWLEDGED);
    dml_sync_outcome_destroy(h);
  }
  const char *const statuses[] = {"protocol_error", "transport_error", "read_error", "outcome_unknown"};
  for (size_t n = 0; n < sizeof(statuses) / sizeof(*statuses); ++n)
    for (int terminal = 0; terminal < 2; ++terminal) {
      dml_sync_outcome *h = create();
      OK(dml_sync_outcome_request(h, TEXT("publish"), NULL));
      OK(dml_sync_outcome_reply(h, TEXT(statuses[n]), !!terminal, true, NULL));
      if (terminal) { event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_OK); }
      event(h, DML_SYNC_FINISH);
      CHECK(inspect(h).outcome == DML_SYNC_UNKNOWN);
      dml_sync_outcome_destroy(h);
    }
  dml_sync_outcome *h = create();
  OK(dml_sync_outcome_request(h, TEXT("cas_metadata"), NULL));
  OK(dml_sync_outcome_reply(h, (dml_bytes){0}, false, false, NULL));
  OK(dml_sync_outcome_request(h, TEXT("close"), NULL));
  OK(dml_sync_outcome_reply(h, (dml_bytes){0}, false, true, NULL));
  event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_OK); event(h, DML_SYNC_FINISH);
  CHECK(inspect(h).outcome == DML_SYNC_REJECTED);
  dml_sync_outcome_destroy(h);
  h = create();
  OK(dml_sync_outcome_request(h, TEXT("tip"), NULL));
  OK(dml_sync_outcome_reply(h, TEXT("not_found"), false, true, NULL));
  clean_close(h); CHECK(inspect(h).outcome == DML_SYNC_NOT_ATTEMPTED);
  dml_sync_outcome_destroy(h);
  h = create();
  dml_service_error error = {0};
  CHECK(dml_sync_outcome_request(NULL, TEXT("publish"), &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, (dml_bytes){0}, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, TEXT("invalid-op"), &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, (dml_bytes){NULL, 1}, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, (dml_bytes){(const uint8_t *)"x", 65}, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, (dml_bytes){(const uint8_t *)h, 1}, NULL) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_request(h, TEXT("publish"), (dml_service_error *)h) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(NULL, (dml_bytes){0}, false, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(h, (dml_bytes){NULL, 1}, false, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(h, (dml_bytes){0}, false, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(h, (dml_bytes){0}, true, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!inspect(h).attempted);
  OK(dml_sync_outcome_request(h, TEXT("publish"), NULL));
  CHECK(dml_sync_outcome_reply(h, TEXT("bad-status"), false, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(h, TEXT("conflict"), false, true, (dml_service_error *)h) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_reply(h, (dml_bytes){(const uint8_t *)&error, 1}, false, true, &error) == DML_SERVICE_INVALID_ARGUMENT);
  OK(dml_sync_outcome_reply(h, TEXT("conflict"), true, true, NULL));
  event(h, DML_SYNC_EOF); event(h, DML_SYNC_EXIT_OK); event(h, DML_SYNC_FINISH);
  CHECK(inspect(h).outcome == DML_SYNC_REJECTED);
  dml_sync_outcome_destroy(h);
}
static void arguments(void) {
  dml_service_error error = {0};
  dml_sync_outcome_info out = {0};
  CHECK(dml_sync_outcome_create(NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_event(NULL, DML_SYNC_FINISH, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_inspect(NULL, &out, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!out.attempted && !out.finalized && !out.uncertain && !out.outcome && !out.failure);
  dml_sync_outcome *h = create(), *dirty = h;
  CHECK(dml_sync_outcome_create(&dirty, &error) == DML_SERVICE_INVALID_ARGUMENT && dirty == h);
  CHECK(dml_sync_outcome_inspect(h, NULL, &error) == DML_SERVICE_INVALID_ARGUMENT);
  out.attempted = true;
  CHECK(dml_sync_outcome_inspect(h, &out, &error) == DML_SERVICE_INVALID_ARGUMENT && out.attempted);
  memset(&out, 0xa5, sizeof(out));
  CHECK(dml_sync_outcome_inspect(h, &out, &error) == DML_SERVICE_INVALID_ARGUMENT);
  memset(&out, 0, sizeof(out));
  CHECK(dml_sync_outcome_event(h, (dml_sync_outcome_event_kind)-1, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_event(h, (dml_sync_outcome_event_kind)100, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_REPLY_ACK, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_CLOSE_ACK, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!inspect(h).attempted);
  event(h, DML_SYNC_MUTATION_ATTEMPT);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_READ_REQUEST, &error) == DML_SERVICE_INVALID_ARGUMENT);
  event(h, DML_SYNC_REPLY_REJECT);
  event(h, DML_SYNC_CLOSE_REQUEST); event(h, DML_SYNC_CLOSE_ACK); event(h, DML_SYNC_EOF);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_EOF, &error) == DML_SERVICE_INVALID_ARGUMENT);
  event(h, DML_SYNC_EXIT_OK);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_EXIT_FAILED, &error) == DML_SERVICE_INVALID_ARGUMENT);
  event(h, DML_SYNC_FINISH);
  CHECK(dml_sync_outcome_event(h, DML_SYNC_FINISH, &error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(inspect(h).outcome == DML_SYNC_REJECTED);
  /* No alias rejection may overwrite input, output or live handle evidence. */
  CHECK(dml_sync_outcome_event(h, DML_SYNC_CANCEL, (dml_service_error *)h) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(dml_sync_outcome_inspect(h, (dml_sync_outcome_info *)h, NULL) == DML_SERVICE_INVALID_ARGUMENT);
  union { dml_service_error error; dml_sync_outcome_info info; dml_sync_outcome *handle; } alias = {0};
  CHECK(dml_sync_outcome_create(&alias.handle, &alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!alias.handle);
  CHECK(dml_sync_outcome_inspect(h, &alias.info, &alias.error) == DML_SERVICE_INVALID_ARGUMENT);
  CHECK(!alias.info.attempted);
  CHECK(dml_sync_outcome_inspect(h, &out, (dml_service_error *)h) == DML_SERVICE_INVALID_ARGUMENT);
  dml_sync_outcome_destroy(h); dml_sync_outcome_destroy(NULL);
  CHECK(!strcmp(dml_sync_outcome_name(DML_SYNC_UNKNOWN), "unknown"));
  CHECK(!strcmp(dml_sync_outcome_name((dml_sync_outcome_kind)99), "invalid"));
#ifdef DML_SYNC_TEST_DRIVER
  h = NULL; fail_allocation = 1;
  CHECK(dml_sync_outcome_create(&h, &error) == DML_SERVICE_RESOURCE_ERROR);
  CHECK(!h && error.cause == DML_OUT_OF_MEMORY);
  fail_allocation = 0;
  h = create(); dml_sync_outcome_destroy(h);
#endif
}
int main(void) {
  happy_paths(); failure_paths(); projections(); arguments();
  puts("sync outcomes: independent clean ACK/rejection, pre/postwrite failure matrix, sticky uncertainty, boundaries/allocation passed");
  return 0;
}

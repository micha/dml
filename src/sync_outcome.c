#include "dml/sync.h"
#include "service_internal.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef DML_SYNC_TEST_ALLOCATOR
extern void *dml_sync_test_calloc(size_t count, size_t size);
#define outcome_calloc dml_sync_test_calloc
#else
#define outcome_calloc calloc
#endif

struct dml_sync_outcome {
  bool attempted, acknowledged, uncertain, finalized;
  bool pending, pending_mutation, pending_close, pending_cas;
  bool close_ack, eof, exited, exit_ok;
  dml_service_code failure;
  dml_sync_outcome_kind outcome;
};
static bool overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static dml_service_code invalid(dml_service_error *error) {
  return dml_service_fail(error, DML_SERVICE_INVALID_ARGUMENT, DML_OK, 0,
                          "sync.outcome", "invalid outcome argument/transition");
}
static void fail(dml_sync_outcome *h, dml_service_code code) {
  if (!h->failure) h->failure = code;
  if (h->attempted) h->uncertain = true;
}
const char *dml_sync_outcome_name(dml_sync_outcome_kind outcome) {
  switch (outcome) {
    case DML_SYNC_NOT_ATTEMPTED: return "not_attempted";
    case DML_SYNC_REJECTED: return "rejected";
    case DML_SYNC_ACKNOWLEDGED: return "acknowledged";
    case DML_SYNC_UNKNOWN: return "unknown";
  }
  return "invalid";
}
dml_service_code dml_sync_outcome_create(dml_sync_outcome **out,
                                         dml_service_error *error) {
  if (overlap(out, sizeof(*out), error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!out || *out) return invalid(error);
  dml_sync_outcome *h = outcome_calloc(1, sizeof(*h));
  if (!h)
    return dml_service_fail(error, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY,
                            0, "sync.outcome", "allocate session outcome");
  *out = h;
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
void dml_sync_outcome_destroy(dml_sync_outcome *h) { free(h); }
dml_service_code dml_sync_outcome_inspect(const dml_sync_outcome *h,
                                          dml_sync_outcome_info *out,
                                          dml_service_error *error) {
  if (overlap(h, sizeof(*h), out, sizeof(*out)) ||
      overlap(h, sizeof(*h), error, sizeof(*error)) ||
      overlap(out, sizeof(*out), error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  const dml_sync_outcome_info zero = {0};
  if (!h || !out ||
      memcmp(&out->attempted, &zero.attempted, sizeof(out->attempted)) ||
      memcmp(&out->finalized, &zero.finalized, sizeof(out->finalized)) ||
      memcmp(&out->uncertain, &zero.uncertain, sizeof(out->uncertain)) ||
      out->outcome || out->failure) return invalid(error);
  *out = (dml_sync_outcome_info){h->attempted, h->finalized, h->uncertain,
                                h->outcome, h->failure};
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
dml_service_code dml_sync_outcome_event(dml_sync_outcome *h,
                                        dml_sync_outcome_event_kind event,
                                        dml_service_error *error) {
  if (overlap(h, sizeof(*h), error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || h->finalized || event < DML_SYNC_READ_REQUEST ||
      event > DML_SYNC_FINISH) return invalid(error);
  /* Work on a copy: invalid transitions cannot mutate even sticky evidence. */
  dml_sync_outcome next = *h;
  switch (event) {
    case DML_SYNC_READ_REQUEST:
    case DML_SYNC_MUTATION_ATTEMPT:
    case DML_SYNC_CLOSE_REQUEST:
      if (next.failure || next.pending || next.close_ack || next.eof || next.exited)
        return invalid(error);
      next.pending = true;
      next.pending_cas = false;
      next.pending_mutation = event == DML_SYNC_MUTATION_ATTEMPT;
      next.pending_close = event == DML_SYNC_CLOSE_REQUEST;
      if (next.pending_mutation) next.attempted = true;
      break;
    case DML_SYNC_REPLY_ACK:
    case DML_SYNC_REPLY_REJECT:
    case DML_SYNC_REPLY_UNCERTAIN:
    case DML_SYNC_TERMINAL_REJECT:
      if (next.failure || !next.pending || next.pending_close || next.close_ack ||
          next.eof || next.exited) return invalid(error);
      if (event == DML_SYNC_REPLY_UNCERTAIN) fail(&next, DML_SERVICE_TRANSPORT_ERROR);
      if (event == DML_SYNC_REPLY_ACK && next.pending_mutation)
        next.acknowledged = true;
      next.pending = next.pending_mutation = false;
      if (event == DML_SYNC_TERMINAL_REJECT) next.close_ack = true;
      break;
    case DML_SYNC_CLOSE_ACK:
      if (next.failure || !next.pending_close || !next.pending || next.close_ack ||
          next.eof || next.exited) return invalid(error);
      next.pending = next.pending_close = false;
      next.close_ack = true;
      break;
    case DML_SYNC_EOF:
      if (next.eof) return invalid(error);
      next.eof = true;
      if (!next.close_ack) fail(&next, DML_SERVICE_TRANSPORT_ERROR);
      break;
    case DML_SYNC_EXIT_OK:
    case DML_SYNC_EXIT_FAILED:
      if (next.exited) return invalid(error);
      next.exited = true;
      next.exit_ok = event == DML_SYNC_EXIT_OK;
      if (!next.exit_ok) fail(&next, DML_SERVICE_TRANSPORT_ERROR);
      break;
    case DML_SYNC_FRAMING:
    case DML_SYNC_NOISE:
      fail(&next, DML_SERVICE_PROTOCOL_ERROR);
      break;
    case DML_SYNC_CANCEL:
      fail(&next, DML_SERVICE_CANCELLED);
      break;
    case DML_SYNC_TRANSPORT:
    case DML_SYNC_TIMEOUT:
    case DML_SYNC_CLOSE_FAILED:
      fail(&next, DML_SERVICE_TRANSPORT_ERROR);
      break;
    case DML_SYNC_FINISH:
      if (!next.close_ack || !next.eof || !next.exited || !next.exit_ok ||
          next.pending_mutation) fail(&next, DML_SERVICE_TRANSPORT_ERROR);
      next.finalized = true;
      next.outcome = !next.attempted ? DML_SYNC_NOT_ATTEMPTED
          : next.uncertain ? DML_SYNC_UNKNOWN
          : next.acknowledged ? DML_SYNC_ACKNOWLEDGED : DML_SYNC_REJECTED;
      break;
  }
  *h = next;
  dml_service_error_clear(error);
  return DML_SERVICE_OK;
}
static bool equal(dml_bytes bytes, const char *text) {
  return bytes.len == strlen(text) && !memcmp(bytes.data, text, bytes.len);
}
static bool text_valid(dml_bytes text, bool empty) {
  if ((!text.data && text.len) || text.len > 64 || (!empty && !text.len))
    return false;
  for (size_t i = 0; i < text.len; ++i)
    if (text.data[i] != '_' && (text.data[i] < 'a' || text.data[i] > 'z'))
      return false;
  return true;
}
static bool input_alias(dml_sync_outcome *h, dml_bytes bytes,
                        dml_service_error *error) {
  return overlap(h, sizeof(*h), bytes.data, bytes.len) ||
      overlap(h, sizeof(*h), error, sizeof(*error)) ||
      overlap(bytes.data, bytes.len, error, sizeof(*error));
}
dml_service_code dml_sync_outcome_request(dml_sync_outcome *h,
                                          dml_bytes operation,
                                          dml_service_error *error) {
  if (input_alias(h, operation, error)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !text_valid(operation, false)) return invalid(error);
  static const char *const mutations[] = {
    "publish", "publish_batch", "cas_metadata", "put_immutable", "prune_receipt",
    "prune_receipts_older_than", "delete_head", "delete_tag", "delete_object",
    "gc_collect", "staging_cleanup"};
  dml_sync_outcome_event_kind kind = DML_SYNC_READ_REQUEST;
  if (equal(operation, "close")) kind = DML_SYNC_CLOSE_REQUEST;
  for (size_t i = 0; i < sizeof(mutations) / sizeof(*mutations); ++i)
    if (equal(operation, mutations[i])) kind = DML_SYNC_MUTATION_ATTEMPT;
  dml_service_code code = dml_sync_outcome_event(h, kind, error);
  if (!code) h->pending_cas = equal(operation, "cas_metadata");
  return code;
}
dml_service_code dml_sync_outcome_reply(dml_sync_outcome *h,
                                        dml_bytes status, bool terminal,
                                        bool published,
                                        dml_service_error *error) {
  if (input_alias(h, status, error)) return DML_SERVICE_INVALID_ARGUMENT;
  if (!h || !text_valid(status, true) || (terminal && !status.len))
    return invalid(error);
  if (!status.len)
    return dml_sync_outcome_event(h, h->pending_close ? DML_SYNC_CLOSE_ACK :
        h->pending_cas && !published ? DML_SYNC_REPLY_REJECT : DML_SYNC_REPLY_ACK,
        error);
  if (h->finalized || h->failure || !h->pending || h->close_ack || h->eof || h->exited)
    return invalid(error);
  if (h->pending_close)
    return dml_sync_outcome_event(h, DML_SYNC_CLOSE_FAILED, error);
  bool uncertain = equal(status, "protocol_error") || equal(status, "transport_error") ||
      equal(status, "read_error") || equal(status, "outcome_unknown");
  dml_service_code code = dml_sync_outcome_event(h, terminal ? DML_SYNC_TERMINAL_REJECT :
      uncertain ? DML_SYNC_REPLY_UNCERTAIN : DML_SYNC_REPLY_REJECT, error);
  if (!code && terminal && uncertain) fail(h, DML_SERVICE_TRANSPORT_ERROR);
  return code;
}

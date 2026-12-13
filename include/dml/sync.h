#ifndef DML_SYNC_H
#define DML_SYNC_H

#include <stdbool.h>
#include "dml/service.h"
#include "dml/record.h"

/* Independent remote mutation outcome, meaningful only after FINISH. */
typedef enum {
  DML_SYNC_NOT_ATTEMPTED = 0,
  DML_SYNC_REJECTED,
  DML_SYNC_ACKNOWLEDGED,
  DML_SYNC_UNKNOWN
} dml_sync_outcome_kind;

typedef enum {
  DML_SYNC_READ_REQUEST = 0,
  DML_SYNC_MUTATION_ATTEMPT,
  DML_SYNC_CLOSE_REQUEST,
  DML_SYNC_REPLY_ACK,
  DML_SYNC_REPLY_REJECT,
  DML_SYNC_REPLY_UNCERTAIN,
  DML_SYNC_TERMINAL_REJECT,
  DML_SYNC_CLOSE_ACK,
  DML_SYNC_EOF,
  DML_SYNC_EXIT_OK,
  DML_SYNC_EXIT_FAILED,
  DML_SYNC_TRANSPORT,
  DML_SYNC_FRAMING,
  DML_SYNC_TIMEOUT,
  DML_SYNC_CANCEL,
  DML_SYNC_NOISE,
  DML_SYNC_CLOSE_FAILED,
  DML_SYNC_FINISH
} dml_sync_outcome_event_kind;

typedef struct dml_sync_outcome dml_sync_outcome;
typedef struct {
  bool attempted;
  bool finalized;
  bool uncertain;
  dml_sync_outcome_kind outcome; /* Zero placeholder before finalized. */
  dml_service_code failure; /* First session failure, separate from outcome. */
} dml_sync_outcome_info;

const char *dml_sync_outcome_name(dml_sync_outcome_kind outcome);
/* Constant-size state only: no process, pipe, transaction, deadline, retry or
 * receipt lookup. Hosts validate/encode a complete local request first, then
 * send MUTATION_ATTEMPT immediately before its first attempted write (including
 * a partial/failed write). READ_REQUEST and CLOSE_REQUEST also precede writes.
 * A framed reply resolves the pending request provisionally; reply uncertainty
 * and all transport/framing/cancellation failures are sticky. TERMINAL_REJECT
 * is a framed rejection with an implicit close, still requiring EOF/EXIT_OK.
 *
 * EOF is clean only after CLOSE_ACK or TERMINAL_REJECT. FINISH is sent after
 * host cleanup/reaping, including failed cleanup. It alone finalizes outcome;
 * missing close/EOF/zero exit or an unresolved mutation means transport failure.
 * After any failure no new request/reply is accepted; closure/failure events
 * remain accepted until FINISH. No event is accepted after FINISH.
 *
 * Outputs must be NULL/zero and disjoint from handle/error storage. Failure
 * leaves outputs and state unchanged. error is optional; aliases reject without
 * writing diagnostics. Accepted failure events return OK: inspect reports the
 * session failure independently of API misuse. Destroy accepts NULL. */
dml_service_code dml_sync_outcome_create(dml_sync_outcome **out,
                                         dml_service_error *error);
dml_service_code dml_sync_outcome_event(dml_sync_outcome *session,
                                        dml_sync_outcome_event_kind event,
                                        dml_service_error *error);
dml_service_code dml_sync_outcome_inspect(const dml_sync_outcome *session,
                                          dml_sync_outcome_info *out,
                                          dml_service_error *error);
/* Protocol projections for already validated current-v1 requests/replies.
 * request classifies the operation and remembers CAS-metadata replies; call it
 * immediately before writing, never before complete local operand validation.
 * reply accepts an empty status for success (published is relevant only to CAS
 * metadata), otherwise a validated wire error status. terminal is an SSH
 * terminal rejection. Native code owns mutation/error/CAS classification. */
dml_service_code dml_sync_outcome_request(dml_sync_outcome *session,
                                          dml_bytes operation,
                                          dml_service_error *error);
dml_service_code dml_sync_outcome_reply(dml_sync_outcome *session,
                                        dml_bytes status, bool terminal,
                                        bool published,
                                        dml_service_error *error);
void dml_sync_outcome_destroy(dml_sync_outcome *session);

#endif

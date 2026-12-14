#ifndef DML_SYNC_H
#define DML_SYNC_H

#include <stdbool.h>
#include "dml/service.h"
#include "dml/record.h"
#include "dml/endpoint.h"
#include "dml/operation.h"
#include "dml/cas.h"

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

/* Transport-neutral driver. One pending action, at most 256 probe rows, and a
 * private bounded LMDB inventory. No repository/scratch transaction crosses an
 * action. The host executes typed IO only; it must not refresh guards, retry a
 * publication, select another root or adopt another metadata ETag.
 *
 * Full sessions consume a canonical captured intent. state_directory optionally
 * loads and retains the native saved-operation handle until destroy. Runtime
 * options are copied, never persisted in the intent. select_only instead copies
 * a current select_batch request and target, negotiates and captures the pinned
 * source selection. Its canonical result is borrowed in LOCAL_READY.selection.
 * Repository transfer_only uses manifest_path and push for candidate IO; it
 * cannot publish or modify saved state. Repository data contains pieces/ and
 * manifests/; packed data contains only the closed plan/packs/downloads grammar.
 * Budget counts missing pieces (repository) or packs (packed) actually transferred
 * across all roots; index ranges and already-staged resumed packs consume none.
 * protocol is the underlying current-v1 transport (CAS_STORE for CAS), not the
 * repository-shaped facade capabilities exposed by a host adapter. */
typedef struct dml_sync dml_sync;
typedef struct {
  dml_bytes intent;
  const char *directory;
  const char *state_directory;
  const char *scratch_parent;
  const char *pack_cache;
  dml_repo *repository; /* Borrowed; must outlive the driver. */
  size_t import_map_size; /* Packed scratch import capacity: zero = 64 MiB;
                            nonzero >= 1 MiB. Copied runtime option; no growth. */
  const char *manifest_path;
  dml_bytes destination_identity;
  dml_endpoint_protocol protocol;
  bool lookup_only;
  bool bounded_budget;
  uint64_t piece_budget;
  size_t probe_max; /* Runtime callback bound 1..256; zero selects 256. */
  bool transfer_only;
  bool verify_source; /* Transfer-only fetch: additionally probe entire source. */
  bool select_only;
  dml_bytes selection; /* Canonical current select_batch request; copied. */
  dml_bytes target; /* Explicit canonical target including backend; copied. */
  bool push;
} dml_sync_options;
typedef enum {
  DML_SYNC_ACTION_DONE = 0,
  DML_SYNC_ACTION_NEGOTIATE,
  DML_SYNC_ACTION_LOOKUP,
  DML_SYNC_ACTION_SNAPSHOT,
  DML_SYNC_ACTION_VALIDATE_RETAINED,
  DML_SYNC_ACTION_PREFLIGHT,
  DML_SYNC_ACTION_RECOVER,
  DML_SYNC_ACTION_GET_MANIFEST,
  DML_SYNC_ACTION_MATERIALIZE,
  DML_SYNC_ACTION_PROBE,
  DML_SYNC_ACTION_STAGE,
  DML_SYNC_ACTION_GET_PIECE,
  DML_SYNC_ACTION_INVENTORY,
  DML_SYNC_ACTION_PUBLISH,
  DML_SYNC_ACTION_CLOSE,
  DML_SYNC_ACTION_LOCAL_READY,
  DML_SYNC_ACTION_PAUSED,
  DML_SYNC_ACTION_SELECT,
  DML_SYNC_ACTION_GET_PACK_INDEX,
  DML_SYNC_ACTION_GET_PACK
} dml_sync_action_kind;
typedef struct {
  dml_sync_action_kind kind;
  uint64_t sequence;
  bool manifest; /* Repository PROBE/STAGE only. */
  const dml_manifest_row *rows;
  const dml_cas_pack_info *packs; /* count rows; never combined with rows. */
  bool ranged, recheck; /* recheck only SNAPSHOT after a false packed CAS. */
  uint64_t range_start, range_end;
  dml_bytes metadata; /* Native-built packed PUBLISH candidate. */
  size_t count;
  const char *path;
  dml_bytes intent;
  dml_bytes etag;
  dml_bytes selection; /* SELECT request; result on LOCAL_READY/DONE. */
  dml_cas_snapshot *snapshot; /* Borrowed; validate via M25, never close it. */
  bool push;
  bool attempted;
  bool acknowledged;
  dml_sync_outcome_kind outcome;
  dml_service_code failure;
} dml_sync_action;
typedef enum {
  DML_SYNC_EVENT_COMPLETE = 0,
  DML_SYNC_EVENT_CAPABILITIES,
  DML_SYNC_EVENT_FOUND,
  DML_SYNC_EVENT_NOT_FOUND,
  DML_SYNC_EVENT_METADATA,
  DML_SYNC_EVENT_AVAILABLE,
  DML_SYNC_EVENT_ATTEMPT,
  DML_SYNC_EVENT_CLOSED,
  DML_SYNC_EVENT_FINISH,
  DML_SYNC_EVENT_FAILURE,
  DML_SYNC_EVENT_CANCEL,
  DML_SYNC_EVENT_INTEGRATED,
  DML_SYNC_EVENT_SELECTED /* SELECT repository response, canonical JSON bytes. */
} dml_sync_event_kind;
typedef struct {
  dml_sync_event_kind kind;
  uint64_t sequence; /* Must equal the pending action's sequence. */
  dml_bytes bytes; /* CAPABILITIES or original metadata. */
  dml_bytes etag; /* METADATA only; original copied once, recheck is separate. */
  const bool *available;
  size_t count;
  dml_service_code failure; /* FAILURE, or publication NOT_FOUND rejection.
                              Zero publication rejection defaults to conflict. */
  bool close_ack, eof, exit_ok, reaped;
  bool created; /* Packed STAGE COMPLETE only. */
} dml_sync_event;
/* All outputs start NULL/zero, stay unchanged on failure, and must be disjoint
 * from inputs, handle and error storage. Options/identity/intent/path inputs are
 * copied at create. Action payloads borrow the driver until the next accepted
 * event, advance or destroy. next_action is repeatable while pending. Invalid
 * events leave the pending action unchanged. CAS STAGE accepts ATTEMPT immediately
 * before an absent immutable PUT; its reply/uncertainty belongs to the session,
 * not saved ref publication, so clean budget pauses remain resumable. PUBLISH
 * ATTEMPT is mandatory immediately before the first possible metadata/ref write;
 * it persists publication attempt+unknown first, independently of earlier stages.
 * CLOSE consumes CLOSED only after host cleanup/reaping, then FINISH separately;
 * ACK is durable only after clean FINISH. If ACK-marker persistence fails after
 * finalized clean acknowledgment, the pending action becomes terminal DONE with
 * acknowledged=true and the work failure. Saved evidence remains as actually
 * persisted: without an ACK marker a prior unknown remains unresolved, while
 * an ACK marker may survive a later persistence failure. No LOCAL_READY is
 * authorized and FINISH must not be retried.
 * LOCAL_READY is NOT local completion:
 * Fetch LOCAL_READY accepts a separate ATTEMPT immediately before receiving
 * local mutation, without changing the remote outcome; INTEGRATED alone records
 * completion after that local transaction. Saved fetch completion requires this
 * local attempt. Filesystem/persistence/validation failures are terminal work
 * failures, not permission to repeat IO; invalid events alone preserve state.
 * destroy accepts NULL and never cancels host IO or deletes caller staging. */
dml_service_code dml_sync_create(const dml_sync_options *options,
    dml_sync **out, dml_service_error *error);
dml_service_code dml_sync_next_action(dml_sync *sync, dml_sync_action *out,
    dml_service_error *error);
dml_service_code dml_sync_accept_event(dml_sync *sync,
    const dml_sync_event *event, dml_service_error *error);
void dml_sync_destroy(dml_sync *sync);
const char *dml_sync_action_name(dml_sync_action_kind kind);

#endif

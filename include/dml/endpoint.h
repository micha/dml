#ifndef DML_ENDPOINT_H
#define DML_ENDPOINT_H

#include "dml/admin.h"
#include "dml/manifest.h"

#define DML_ENDPOINT_JSON_MAX 4096u
#define DML_ENDPOINT_BATCH_MAX 256u
#define DML_ENDPOINT_BLOCK_MAX 65536u
#define DML_ENDPOINT_ADMIN_MAX (1024u * 1024u)
#define DML_ENDPOINT_LIST_MAX (10u * 1024u * 1024u)

typedef enum {
  DML_ENDPOINT_SSH = 0,
  DML_ENDPOINT_REPOSITORY,
  DML_ENDPOINT_CAS_STORE
} dml_endpoint_protocol;
/* Pure current-v1 validators. JSON must be canonical, bounded and
 * duplicate-free. No negotiation with predecessor/scalar-only peers or implicit
 * permissions. Input and error storage must be disjoint; no I/O or staging
 * occurs. */
dml_service_code
dml_endpoint_validate_capabilities(dml_endpoint_protocol protocol,
                                   dml_bytes json, dml_service_error *error);
dml_service_code dml_endpoint_validate_result(dml_bytes operation,
                                              dml_bytes json,
                                              dml_service_error *error);
dml_service_code dml_endpoint_validate_request(dml_endpoint_protocol protocol,
                                               dml_bytes json,
                                               dml_service_error *error);
dml_service_code dml_endpoint_validate_reply(dml_endpoint_protocol protocol,
                                             dml_bytes request, dml_bytes json,
                                             dml_service_error *error);

/* Optional repository privileges are independent; mandatory sync/receipt/batch
 * capabilities are not grants. Unknown option bits reject before staging. */
#define DML_ENDPOINT_FORCE (1u << 0)
#define DML_ENDPOINT_RECEIPT_EXPIRY (1u << 1)
#define DML_ENDPOINT_RECOVERY (1u << 2)
#define DML_ENDPOINT_HEAD_DELETE (1u << 3)
#define DML_ENDPOINT_TAG_DELETE (1u << 4)
#define DML_ENDPOINT_GC (1u << 5)
#define DML_ENDPOINT_STAGING (1u << 6)
#define DML_ENDPOINT_ALL_GRANTS 127u

typedef struct {
  const char *path; /* Existing repository, UTF-8; copied at creation. */
  size_t map_size;
  uint32_t grants;
  uint64_t receipt_ttl_seconds;
  dml_endpoint_protocol protocol; /* SSH or REPOSITORY, not CAS_STORE. */
} dml_endpoint_options;
typedef struct dml_endpoint dml_endpoint;
typedef enum {
  DML_ENDPOINT_DONE = 0,
  DML_ENDPOINT_REPLY,
  DML_ENDPOINT_READ,
  DML_ENDPOINT_WRITE,
  DML_ENDPOINT_CLOSE
} dml_endpoint_action_kind;
typedef struct {
  dml_endpoint_action_kind kind;
  dml_bytes bytes; /* Borrowed until next request/advance/destroy; copy for
                      async IO. */
  size_t size; /* READ: exact maximum next chunk, never greater than 64 KiB. */
} dml_endpoint_action;
/* Creation copies options/path and computes copied native identity. No staging
 * is created. Output handles/actions start NULL/zero and remain so on failure;
 * all input/output/error storage is disjoint. No transaction spans an action.
 * Every REPLY contains a complete canonical success envelope (without newline).
 * Hosts own newline framing, deadlines, process lifecycle and configured
 * grants. Failures return service diagnostics, no success action, and discard
 * unfinished owned temporary payloads. They never undo already acknowledged
 * native work. M21's session-outcome aggregation is deliberately outside this
 * API. */
dml_service_code dml_endpoint_create(const dml_endpoint_options *options,
                                     dml_endpoint **out,
                                     dml_service_error *error);
void dml_endpoint_destroy(dml_endpoint *endpoint);
dml_service_code dml_endpoint_request(dml_endpoint *endpoint, dml_bytes request,
                                      dml_endpoint_action *out,
                                      dml_service_error *error);
/* Acknowledge REPLY/WRITE with empty input; satisfy READ with 1..size bytes.
 * An empty READ event is truncated framing and cancels the pending payload. */
dml_service_code dml_endpoint_advance(dml_endpoint *endpoint, dml_bytes input,
                                      dml_endpoint_action *out,
                                      dml_service_error *error);

#endif

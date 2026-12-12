#ifndef DML_OPERATION_H
#define DML_OPERATION_H

#include "dml/structured.h"

#define DML_OPERATION_MAX_SIZE (256u * 1024u)
#define DML_OPERATION_MARKER_MAX_SIZE 4096u

typedef enum {
  DML_OPERATION_INTENT = 0,
  DML_OPERATION_SEAL,
  DML_OPERATION_BINDING,
  DML_OPERATION_STATE,
  DML_OPERATION_RECEIPT
} dml_operation_document;

/* Pure bounded saved-operation v1 codec. No filesystem, lifecycle decisions,
 * repository, callback or network I/O. Input is borrowed; output is owned and
 * freed with dml_buffer_free. Output must initially be empty and stays unchanged
 * on failure. Input, output and error storage must not overlap.
 *
 * Validates exact current schemas and explicit typed descriptors, target, guard,
 * root and pointer coverage. Canonicalizes JSON and sorts descriptors, roots,
 * pointers and aligned guards. require_canonical rejects any different stored
 * spelling or ordering. Intent and receipt bounds are MAX_SIZE; all other
 * documents use MARKER_MAX_SIZE. Unsupported profiles/versions reject rather
 * than loading historical state. SHA256 host identities are opaque in this
 * codec; opening files and checking those identities belong to the lifecycle.
 */
dml_service_code dml_operation_canonicalize(dml_operation_document document,
    dml_bytes input, bool require_canonical, dml_buffer *out,
    dml_service_error *error);

/* Validate and normalize a complete intent, then hash its canonical bytes.
 * Digest is unchanged on failure and must not overlap input or error storage. */
dml_service_code dml_operation_digest(dml_bytes input, uint8_t digest[32],
    dml_service_error *error);

#endif

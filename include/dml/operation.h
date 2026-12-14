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
 * than loading historical state. Local identities are platform-tagged native
 * digests; receiver identities may also be opaque backend SHA256 digests.
 */
dml_service_code dml_operation_canonicalize(dml_operation_document document,
    dml_bytes input, bool require_canonical, dml_buffer *out,
    dml_service_error *error);

/* Validate and normalize a complete intent, then hash its canonical bytes.
 * Digest is unchanged on failure and must not overlap input or error storage. */
dml_service_code dml_operation_digest(dml_bytes input, uint8_t digest[32],
    dml_service_error *error);

/* Native saved state. Paths are UTF-8 and must not traverse symlinks/reparse
 * points. Identity hashes canonical JSON [platform,path,device,inode] on POSIX,
 * [platform,path,volume_serial,file_id] on Windows; output is the ASCII string
 * "posix:<sha256>" or "windows:<sha256>", without a trailing NUL. Repository
 * identity opens data.mdb; directory identity opens the directory itself.
 * Output buffers/handles must initially be empty, and stay empty on failure.
 * No operation holds an LMDB transaction or invokes user/network code. */
dml_service_code dml_operation_path_identity(const char *path, bool repository,
    dml_buffer *out, dml_service_error *error);

typedef struct dml_operation_handle dml_operation_handle;
typedef enum {
  DML_OPERATION_PAUSED = 0,
  DML_OPERATION_PRE_MUTATION_FAILED,
  DML_OPERATION_OUTCOME_UNKNOWN,
  DML_OPERATION_ACKNOWLEDGED,
  DML_OPERATION_COMPLETED
} dml_operation_classification;
typedef struct {
  dml_operation_classification classification;
  bool bound;
  bool attempted;
  bool acknowledged;
  bool completed;
} dml_operation_info;
/* Empty byte spans denote missing optional documents. This pure classifier
 * checks canonical bytes, digest/filename correspondence and marker ordering.
 * It does not validate filesystem attachment; load/inspect do that. Info outputs
 * must be zero-initialized and remain zero on failure. */
typedef struct {
  dml_bytes binding;
  dml_bytes attempt;
  dml_bytes acknowledged;
  dml_bytes completed;
  dml_bytes lifecycle;
} dml_operation_evidence;
dml_service_code dml_operation_classify(dml_bytes intent,
    const dml_operation_evidence *evidence, dml_operation_info *out,
    dml_service_error *error);

/* create uses an existing directory and rejects ANY preexisting state artifact.
 * Persistence is fresh-temp + file fsync + atomic no-replace installation or
 * summary replacement + POSIX directory fsync where supported. Interrupted create remains incomplete, never fresh.
 * Windows has no directory-fsync/power-loss durability guarantee.
 * load never repairs missing/altered/copied state. Handles own copied intent,
 * original guards and opened directory identity until destroy. Every action
 * rechecks attachment, saved bytes, evidence and captured local identities.
 * Packed-push load/inspection never probes its source repository: receipt-first
 * lookup is source-independent. Resume checks source attachment only after
 * receipt absence, and again before any post-ACK local tracking writer. Owned
 * state-directory identity remains mandatory; repository/fetch rules are unchanged. */
dml_service_code dml_operation_create(const char *directory, dml_bytes intent,
    dml_operation_handle **out, dml_service_error *error);
dml_service_code dml_operation_load(const char *directory,
    dml_operation_handle **out, dml_service_error *error);
void dml_operation_destroy(dml_operation_handle *operation);
dml_service_code dml_operation_intent_copy(dml_operation_handle *operation,
    dml_buffer *out, dml_service_error *error);
dml_service_code dml_operation_inspect(dml_operation_handle *operation,
    dml_operation_info *out, dml_service_error *error);
/* A missing binding can be created only by bind, never by check_binding.
 * Receiver is a tagged native or opaque backend identity string, destination
 * is empty for push and exactly the captured repository identity for fetch.
 * A binding is immutable. Credentials/runtime options cannot enter this API. */
dml_service_code dml_operation_bind(dml_operation_handle *operation,
    dml_bytes receiver, dml_bytes destination, dml_service_error *error);
dml_service_code dml_operation_check_binding(dml_operation_handle *operation,
    dml_bytes receiver, dml_bytes destination, dml_service_error *error);
dml_service_code dml_operation_attempt(dml_operation_handle *operation,
    dml_service_error *error);
dml_service_code dml_operation_acknowledge(dml_operation_handle *operation,
    dml_service_error *error);
dml_service_code dml_operation_complete(dml_operation_handle *operation,
    dml_service_error *error);
dml_service_code dml_operation_pause(dml_operation_handle *operation,
    dml_service_error *error);
dml_service_code dml_operation_pre_mutation_failed(dml_operation_handle *operation,
    dml_service_error *error);
dml_service_code dml_operation_unknown(dml_operation_handle *operation,
    dml_service_error *error);

#endif

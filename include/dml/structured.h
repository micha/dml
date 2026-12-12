#ifndef DML_STRUCTURED_H
#define DML_STRUCTURED_H

#include "dml/record.h"
#include "dml/service.h"

#define DML_STRUCTURED_MAX_DEPTH 64u
#define DML_STRUCTURED_MAX_SIZE (16u * 1024u * 1024u)
#define DML_STRUCTURED_TARGET_MAX_SIZE 4096u

typedef struct {
  size_t max_input;
  size_t max_output;
  bool require_canonical;
} dml_structured_options;

/* Pure bounded JSON services: no filesystem, repository, callback or network I/O.
 * Input bytes are borrowed for this call. Options are required; both limits must
 * be nonzero and no greater than MAX_SIZE. Results are owned ASCII JSON matching
 * CPython compact sorted-key ensure_ascii=True, allow_nan=False serialization,
 * not RFC 8785. Free with dml_buffer_free. Outputs must initially be empty and
 * remain unchanged on failure. Input, options, output and error storage must
 * not overlap. The two immutable target byte spans may overlap each other.
 *
 * Accepts arbitrary decimal integers, finite binary64 JSON numbers, scalar
 * Unicode strings, arrays and objects. Rejects duplicate keys, NUL object keys,
 * invalid UTF-8/surrogates, nonfinite numbers and more than 64 nested containers.
 * require_canonical additionally rejects bytes unequal to their reserialization.
 * Malformed input is INVALID_ARGUMENT; input/output/depth bounds are
 * INVALID_BOUNDS; allocation failure is RESOURCE_ERROR with OUT_OF_MEMORY cause.
 */
dml_service_code dml_structured_canonicalize(dml_bytes input,
    const dml_structured_options *options, dml_buffer *out,
    dml_service_error *error);

/* Backend is a separate native name-profile selector. Input must be an object.
 * Both document bounds are 4096 bytes. Recursively rejects the remote-target
 * reserved credential/runtime fields (case-insensitive) and NUL string values.
 * Filesystem, SSH and S3 use their exact built-in schemas; other valid backend
 * names permit plugin objects subject to these common restrictions. Filesystem
 * absolute-path syntax follows the platform; no existence/resolution is done.
 */
dml_service_code dml_structured_target(dml_bytes backend, dml_bytes input,
    bool require_canonical, dml_buffer *out, dml_service_error *error);

#endif

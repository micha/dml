# Records and datums

Status: implemented datum codec and immutable-object identity, record format 1.

## Authority boundary

This document owns the implemented datum kinds, packed encoding, canonicalization,
record hashing, value-buffer ownership and error representation in this as-built
specification. For persistence, reference validation and transaction ownership, see
[repository.md](repository.md). For node/DAG/tree/commit bodies and views, see
[objects.md](objects.md). For implementation status, see [README.md](README.md).
Terms follow the shared [glossary](glossary.md).

Full-record content identity is implemented. The hashing API does not supply
computational reuse identities or researcher-controlled identity masks.

## Datum model

A datum MUST be one of these kinds:

| Kind | Value / payload |
| --- | --- |
| NULL | Empty payload |
| BOOL | One byte, 0 or 1 |
| I64 | Eight-byte signed integer representation |
| F64 | Eight-byte IEEE-754 binary64 |
| BYTES | Uninterpreted bytes |
| STRING | UTF-8 normalized to NFC |
| URI | Canonical absolute URI text |
| LIST | Ordered datum-ID sequence; duplicates allowed |
| SET | Sorted unique datum IDs |
| MAP | Sorted unique key-datum-ID / value-datum-ID pairs |
| ERROR | One target datum ID; error as first-class data |
| MULTISET | Sorted datum IDs, retaining every repeated occurrence |

Composite values reference datum IDs, not arbitrary node or object IDs. Codec
validation checks structure; repository validation checks that those references
resolve. See [repository.md](repository.md#writes-and-reference-validation).

LIST order MUST be preserved. The encoder sorts SET and MULTISET members and MAP
entries. MULTISET MUST retain duplicates; duplicate SET items or MAP keys MUST be
rejected, not silently removed. MAP keys may be any datum kind; they are not
restricted to string names.

## Packed representation

Integer fields MUST use little-endian encoding, without native C structure padding.

The record envelope is 20 bytes:

| Offset | Field | Width |
| --- | --- | --- |
| 0 | Magic `0x314c4d44` | u32 |
| 4 | Record format version, currently 1 | u16 |
| 6 | Record type: metadata 1, datum 2, node 3, DAG 4, tree 5, commit 6 | u16 |
| 8 | Total record length | u32 |
| 12 | Reserved flags, zero | u32 |
| 16 | Checksum, zero | u32 |

The datum prefix extends the envelope to 40 bytes:

| Offset | Field | Width |
| --- | --- | --- |
| 20 | Datum kind, 1 through 12 in table order above | u32 |
| 24 | Payload length | u64 |
| 32 | Payload offset, exactly 40 | u64 |

The payload MUST occupy the complete remainder of the record. Gaps, trailing bytes,
unsupported versions, nonzero reserved envelope fields and inconsistent lengths
MUST be rejected.

Collections begin with a u32 count followed by 16-byte IDs (LIST/SET/MULTISET) or
32-byte key/value ID pairs (MAP). Unordered collection ordering uses lexicographic
ID bytes. IDs in stored SETs and MAP keys MUST be strictly increasing; MULTISET
IDs MUST be nondecreasing. `DML_DATUM_MULTISET = 12` is a datum kind, not a new
record type. Datum identity records values and multiplicity, not source Nodes;
[collection profiles](profile.md#exact-v1-roles) separately preserve source edges.

ERROR (`DML_DATUM_ERROR = 11`) has exactly one raw 16-byte datum ID at offset 40,
without a collection-count prefix: 56 bytes total, payload length 16 and decoded
`count = 1`. `dml_datum_input.value.target` supplies that ID;
`dml_datum_view_id(view, 0, ...)` copies it. The target may be any datum kind;
the native core does not require an application-specific error payload.

`dml_record_validate()` supports only metadata (`DML_REC_META = 1`) and immutable
datum/node/DAG/tree/commit records (`DML_REC_DATUM` through `DML_REC_COMMIT`, values 2–6).
With a valid envelope, every other record type, including 7–10, MUST return
`invalid_kind`; no tombstone
body is interpreted. Refs are raw repository values, not record types. Repository
metadata uses the envelope plus a u32 repository schema version, currently 1.
This is distinct from the record-envelope version 1; see
[repository initialization](repository.md#repository-contents-and-initialization).

## Text, numbers and URIs

- The STRING encoder normalizes valid UTF-8 to NFC. Validation of an already packed
  STRING MUST reject non-NFC text rather than silently changing its record.
- F64 encoding normalizes negative zero to positive zero and all NaNs to bits
  `0x7ff8000000000000`. Packed validation MUST reject noncanonical forms.
- URI input MUST be absolute RFC 3986 syntax, ASCII and free of NUL. Raw non-ASCII
  input and relative references are rejected. `dml:` references are valid data; storing
  a URI does not grant execution permission. The core does not execute URI values.
- `dml_uri_canonicalize()` provides canonicalization. It lowercases scheme/host,
  normalizes percent escapes and hierarchical dot segments, while preserving
  significant delimiters, query order, fragments and explicit ports. It does not
  infer scheme-specific equivalence such as default-port removal.
- The URI datum encoder requires input already in that canonical form; it MUST
  reject an input changed by canonicalization. This differs from STRING encoding.

URI equality concerns the recorded reference, not captured external bytes or proof
of external availability.

## Record identity

`dml_object_id_compute()` validates an immutable datum/node/DAG/tree/commit record
and hashes a copy with the envelope's magic, total-length and checksum fields zeroed.
Record type, format version and the complete body still contribute. Metadata and
refs MUST NOT be accepted as immutable objects. `dml_datum_id()` uses the same
hashing rule but MUST accept only datums. The algorithm is unseeded XXH3-128; the result
is 16 canonical bytes, high 64 bits followed by low 64 bits, each big-endian.

Text formatting uses 32 lowercase hex characters. Parsing MUST reject other lengths
and uppercase/nonhex text.

This describes the current full-record hashing domain. Header-field zeroing is an
encoding rule, not a researcher-controlled identity mask. Hashes do not authenticate
writers, establish scientific validity or prove complete environment capture.

## C API ownership

Public declarations are in [record.h](../../include/dml/record.h).

- Encoders, `dml_uri_canonicalize()` and repository object reads return owned
  `dml_buffer` allocations. The caller MUST release them with
  `dml_buffer_free()`.
- Output buffers MUST initially be empty. `dml_buffer_free()` is null-safe and
  clears the buffer.
- `dml_datum_decode()` produces a borrowed view. The caller MUST keep the original
  packed bytes alive and unchanged while using it or its element accessors.
  Snapshot/history views follow [the same lifetime rule](objects.md#c-codec-and-views).
- The [checked typed dependency cursor](objects.md#checked-typed-dependency-enumeration)
  accepts untrusted immutable records, borrows their unchanged bytes until close,
  and copies direct typed IDs, including datum MAP keys/values and ERROR targets.
  It requires no repository or transaction.

## Errors

The API returns `dml_status`. Optional caller-owned `dml_error` records contain a
status, native code and a fixed 128-byte detail field; they require no error-path
allocation. The public status enumeration is in [error.h](../../include/dml/error.h).

Codec failures distinguish invalid header, bounds, kind, payload and UTF-8, plus
argument and allocation failures. Where record validation uses structured details,
they have the form `record_type=<type>;detail=<reason>`; API argument errors need
not use that form. Unknown general record types report an unsupported-type error.

## Implementation evidence

- [record.c](../../src/record.c): encoding, decoding and validation.
- [object_id.c](../../src/object_id.c): hashing and ID text conversion.
- [text.c](../../src/text.c) and [uri.c](../../src/uri.c): normalization boundaries.

The [feasibility checkpoint](README.md#what-exists-today) preserves earlier tests and results.

# Native structured data and remote descriptors

## Authority boundary

This document owns canonical JSON bytes, bounded structured-data validation and
remote-target schemas in [`structured.h`](../../include/dml/structured.h).
[Python APIs](python.md#structured-data-binding) own host-value conversion;
[remote adapters](remote-adapters.md) own executable framing and negotiation.
[Repository metadata](repository.md#named-remotes) retains opaque target-byte
storage and transactional guards. These services perform no filesystem, network
or repository IO and open no LMDB transaction.

## Canonical JSON

For accepted values, canonical bytes MUST equal CPython
`json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
allow_nan=False).encode("ascii")`. This is **not** RFC 8785/JCS.

- Values are null, booleans, arbitrary-size decimal integers bounded by the
  document limit, finite IEEE-754 binary64 floats, scalar Unicode strings,
  arrays and string-keyed objects. Integers never pass through binary64.
- Integer and float identities remain distinct: `1`, `1.0` and `-0.0` have those
  exact spellings. Float tokens are correctly rounded on read. Serialization
  uses shortest round-trip digits, fixed notation for decimal exponents -4
  through 15, and otherwise lowercase `e`, an explicit exponent sign and at least
  two exponent digits. Underflow may produce signed zero; overflow rejects.
- Keys sort by Unicode scalar value, not UTF-16 code units. Strings are not
  normalized. Quote and backslash escape; ordinary `/` does not. The five named
  control escapes are `\b`, `\t`, `\n`, `\f`, `\r`; remaining controls and
  non-ASCII scalars use lowercase `\uXXXX`, with surrogate pairs for non-BMP
  scalars.
- Duplicate object members, non-finite constants/numbers, invalid UTF-8,
  unpaired surrogate escapes and NUL object keys reject. General string values
  may contain NUL; remote-target strings may not.
- At most 64 nested containers are accepted, counting objects and arrays but
  not scalar leaves. Both input and canonical output obey their document bounds.

Raw caller JSON may contain whitespace, unsorted keys, UTF-8 scalars or alternate
number/escape spellings and be canonicalized. Identity-bearing stored/wire JSON
MUST equal reserialization exactly; strict validation rejects otherwise and
never repairs the stored bytes.

## C API, ownership and errors

`dml_structured_canonicalize(input, options, out, error)` borrows `dml_bytes`
for one call. Required `dml_structured_options` specifies `max_input`,
`max_output` and `require_canonical`. Both bounds MUST be nonzero and at most
`DML_STRUCTURED_MAX_SIZE` (16 MiB). Protocol/schema-specific smaller bounds
remain the caller's responsibility; a successful result is complete, never
truncated. The global ceiling accommodates the existing 10-MiB list protocol.

`dml_structured_target(backend, input, require_canonical, out, error)` uses the
remote-target rules below and fixed 4096-byte input/output bounds. Backend is a
separate native ASCII name-profile selector, not a member inserted into target
JSON.

Both calls return `dml_service_code`, leaving core-only `dml_status` unchanged.
Malformed values, schema violations and noncanonical strict input return
`DML_SERVICE_INVALID_ARGUMENT`; document/depth bounds return
`DML_SERVICE_INVALID_BOUNDS`; allocation failure returns
`DML_SERVICE_RESOURCE_ERROR` with `DML_OUT_OF_MEMORY` cause. Diagnostics use
stage `structured`. No result is returned on failure.

`out` MUST initially contain `{NULL, 0}`. Success returns owned ASCII bytes,
released by `dml_buffer_free`; an initially empty output stays empty on every
error. Dirty outputs reject unchanged, without freeing caller storage. Null
outputs and overlap between input/options/output/error storage reject before
writing diagnostics or outputs. The two immutable target byte spans may overlap.
`error` is optional. No vendor types or test fault hooks enter the installed API.

## Remote-target rules

A target MUST be an object. Every target key/string MUST be NUL-free. At every
object nesting level, including objects inside arrays, these fields reject
case-insensitively:

`backend`, `runtime_options`, `credentials`, `credential`, `ssh_config`, `timeout`,
`pack_cache`, `piece_budget`, `cache_directory`, `cache_dir`, `profile`,
`aws_profile`, `access_key`, `access_key_id`, `secret_key`, `secret_access_key`,
`session_token`, `aws_access_key_id`, `aws_secret_access_key`, `aws_session_token`,
`password`, `private_key`, `tls`, `tls_verify`, `tls_ca`, `endpoint_url`.

This exclusion applies **only to target subtrees**, not whole protocol or
operation documents: general documents may legitimately contain `profile` and
`backend`. Plugin-specific secret names cannot be inferred from JSON; callers
and adapter authors MUST keep credentials/runtime options external even under
other names.

Built-in schemas reject unknown fields:

| Backend | Exact target fields and checks |
| --- | --- |
| `filesystem` | `repository`: absolute path string; POSIX leading `/`; Windows leading slash/backslash, rooted drive or UNC syntax. No existence check, path resolution or IO. |
| `ssh` | `host`: 1–253 ASCII characters, first alphanumeric, remaining alphanumeric or `._-`. |
| `s3` | `bucket`, `prefix`, `region`: strings with the checks below. |

S3 bucket names contain 3–63 lowercase ASCII letters/digits, dots or hyphens,
start/end alphanumeric, contain no adjacent dots, and are not four all-numeric
dot-separated components. Prefixes `xn--`, `sthree-`, `amzn-s3-demo-` and suffixes
`-s3alias`, `--ol-s3`, `.mrap`, `--x-s3`, `--table-s3` reject. A prefix is 1–877
ASCII bytes of slash-separated native name-profile components, without empty
components. A region has at least two nonempty lowercase ASCII alphanumeric
components separated by hyphens.

Other valid backend names accept plugin objects under the common scalar,
reserved-field, depth and size rules. Plugin schema negotiation remains the
adapter's responsibility and is not performed here. Repository `DMLR` storage
still treats target bytes as opaque and may contain bytes rejected by this
higher-level service.

## Integration and independent codecs

The installed Python binding, named-remote helpers and shared sync JSON helpers
use this native authority. Host conversion does not sort keys or decide canonical
float spelling. Stored targets and saved/wire documents use strict validation;
raw caller JSON is explicitly canonicalized. The separate native
[saved-operation codec](operation.md) owns operation schemas, normalization and
identity on top of this JSON/target authority. [Native CAS](cas.md) owns metadata
validation, publication, administration and bounded temporary LMDB indexes;
Python supplies bounded transport/cache callbacks and result conversion.

The standalone S3 adapter deliberately retains its independent stdlib codec and
has no libdml/daggerml dependency. Independent CPython and S3 vectors check bytes,
including integer boundaries/long integers, binary64 subnormals/rounding/exponent
transitions, negative zero, Unicode order/escaping and general-document fields.
Native tests separately exercise rejection, bounds, allocation failures and
empty-output cleanup. Private yyjson/Ryu sources, immutable upstream revisions,
licenses, file hashes and integration adaptations are recorded in the
[vendor manifest](../../vendor/README.md); builds use committed sources without
downloading these dependencies. C installs include the three upstream license
texts under `share/licenses/dml/`; wheels include them and the provenance manifest
under `dist-info/licenses/`, not as runtime modules or development headers.
The separate [DMLK codec](cas.md#dmlk-v1-codec) adds its private miniz MIT notice
to those same C-install and wheel license inventories.

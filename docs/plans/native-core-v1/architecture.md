# Native core v1 architecture freeze

Status: Agreed implementation direction for M01–M30; **not implemented by M00**.
Baseline: `0de22dcc1abc072874ecb4647186e5ebefc08e6c`.

## Authority boundary

This document owns the epic's target architecture, canonical v1 shapes and
cross-milestone invariants. The [epic](../native-core-v1.md) owns scheduling;
[inventory](inventory.md) assigns current sources; [handoffs](handoffs.md) bounds
successor work. The [as-built contracts](../../spec/README.md) remain authoritative
until each implementation milestone updates them. Proposed names below are
boundary sketches, not declarations of installed APIs. M00 adds only installed-C
discovery and its consumer checks; it changes no repository or wire format.

## Six resolved gates

| Gate | Decision | Reason and consequence |
| --- | --- | --- |
| CAS | Retain **per-record CAS**: `pieces/`, `manifests/`, one `metadata.json`, original-ETag publication, complete all-published validation and receipt-root retention. | This already preserves cross-snapshot deduplication and has independent integrity/GC evidence. Packed CAS would add frame-import, pack-index/cache and repack authority unrelated to semantic extraction. `DMLF`, `DMLK`, `dml-cas-packed-v1`, pack caches and repacking are excluded from this epic; the packed design remains a separate proposal. M18 updates CAS receipt intents atomically; M25 must not change their shape again. |
| Topology | One installed **`libdml`**, one discovery name **`dml`**, current headers plus focused service headers. | No second ABI, mandatory Python runtime, or SDK dependency. Internal modules, not separate libraries, enforce layering. Split large source/binding files by behavior as their milestones land; do not front-load a mechanical rewrite. |
| Errors | Keep **`dml_status` core-only**; service errors carry a service code, optional core cause and a separate outcome. | Transport uncertainty is not a storage error. Existing low-level API statuses and poisoning remain intact. A clean rejection, pre-mutation transport failure and possibly committed mutation must never collapse into the same result. See precedence below. |
| Index/JSON | Use **ephemeral bounded LMDB** indexes; native canonical JSON must match independent Python adapters byte-for-byte. Vendor reviewed JSON/number-conversion code privately. | No SQLite runtime dependency in the final shared services, no unbounded hash sets, no JSON-number coercion through `double` for integers. Scratch exhaustion is a real error, not permission to switch implementations. See resource and JSON rules below. |
| Restricted SSH | Retain a **thin Python RPC/process shell**; put endpoint semantics in a transport-neutral C service. | The shell allowlists framing, maps binary payload I/O and configured grants, and calls native services. It does not retain `LocalEndpoint` domain policy. No new installed C server binary or shell fallback is required. Standalone C callers use the same endpoint actions without Python. |
| Receipts/capabilities/platforms | Use one inspectable receipt schema; require current typed/batch declarations, retain independently optional privileges, and make Windows source/CI evidence explicit. | Complete descriptor inspection removes Python offset/digest reconstruction. Optional maintenance permissions do not become mandatory sync permissions. Disabled Windows CI cannot be called a pass. See exact rules below. |

## Native layers and host responsibilities

All layers are linked into the same library. Dependencies flow downward only.

| Layer | Proposed public boundary | Private ownership | Host responsibilities left outside C |
| --- | --- | --- | --- |
| Records/storage | Existing `record.h`, `object.h`, `repo.h`, `transfer.h`; checked dependency cursor in `object.h` | `record.c`, `object.c`, repository transaction/ref/receipt/check modules, transfer import | None of their format/validity semantics |
| Local semantic services | `history.h`, `merge.h`, `profile.h`, `author.h`, `builtin.h`, `calls.h` | Commit-graph helper; separate porcelain and builtin profile recognizers over shared checked DAG access | Python value freezing, wrappers, callbacks, exceptions, thread/context integration and display |
| Identity/files | `structured.h`, `manifest.h`, `operation.h`, `admin.h` | Canonical JSON, DMLM capture, sealed state, OS no-follow/identity helpers | Explicit paths/options and user confirmation; no independent seal/cleanup policy |
| Sync/remote | `endpoint.h`, `sync.h`, `cas.h` | Semantic RPC validation, sticky session outcome, action/event driver, CAS planning/publication/GC | Process spawning/pipes/deadlines, SSH configuration, SDK calls, credentials, bounded binary I/O |

`repo.c` is incrementally separated into repository/open/transactions, refs,
remote definitions and receipts, retaining private declarations in
`repo_internal.h`; no network or CAS SDK code enters these modules.
`python/dml_core.c` retains module initialization and shared capsule/error helpers;
new `python/core_{objects,repo,transfer,services}.c` units register focused method
tables through a private header. No Python C API types enter installed headers.
Milestones touching the same module serialize edits. M07/M12 share checked DAG
access, **not** a single permissive profile recognizer; their policy stays distinct.

### Ownership and transactions

- Inputs are borrowed only for the documented call. Stateful services copy
  identities, guards and options at creation. Action payloads borrow the service
  until the next event/advance or destruction; asynchronous hosts copy them.
- Decoded record/cursor views borrow immutable caller bytes. Dependency IDs are
  copied values. No cursor borrows a movable Python temporary or LMDB page after
  its transaction ends. Results that survive a transaction use `dml_buffer` or
  opaque owning handles, with one documented destroy operation.
- Output handles/buffers start empty and remain empty on failure. Callbacks may
  fail, but may not reenter the same handle/transaction; cancellation destroys
  only service-owned temporary resources. Fault injection remains test-only.
- Local transaction-scoped services neither begin nested writers nor commit the
  caller's writer. Existing mutation failure poisons the writer; commit/abort
  remains the caller's responsibility. Read/plan failures do not mutate refs.
- Repository-level atomic imports continue to own their short writer. Snapshot
  capture owns one read snapshot, never a writer across user code/network I/O.
- Driver services emit I/O actions and consume results; no transaction spans an
  action. They never refresh captured guards, adopt a newer ETag or retry an
  uncertain mutation. Remote ACK and local tracking publication are distinct.

### Error taxonomy and precedence

Proposed `dml_service_error` contains `code`, `cause` (`dml_status`), native detail
and stage. Service codes are `invalid_argument`, `invalid_bounds`,
`unsupported_profile`, `conflict`, `not_found`, `integrity_error`, `resource_error`,
`transport_error`, `protocol_error`, `permission_denied`, `cancelled` and
`core_error`. `core_error` preserves the exact core status; memory/map failures
may be categorized as `resource_error` but retain `DML_OUT_OF_MEMORY`/`DML_MAP_FULL`.
No new network status is added to `dml_status`.

The independent outcome is `not_attempted`, `rejected`, `acknowledged` or
`unknown`. An attempted mutation means the first attempted write of its request,
not receipt of a reply. Final outcome is computed only after session closure.

Precedence is deliberate:

1. Validate handle/transaction mode, pointer/count arithmetic and complete local
   operand shape before side effects, capability negotiation or source capture.
   Existing low-level status order is preserved; extraction does not globally
   reorder core checks.
2. Require the exact current declaration and permission before staging or sending
   the affected operation. Unknown/mixed fields are not ignored.
3. New M02/M06 guarded services validate stored guard bytes and compare original
   expectations **before dereferencing a proposed target**. Malformed stored
   guards mean integrity damage; well-formed stale guards mean conflict. Only
   matching guards authorize target/ancestry validation and mutation. This is
   **not** a global low-level reorder: existing tracking-advance APIs explicitly
   validate their target before CAS and retain that target-first contract.
   M02/M06 specify and test the new service's exact call-local order.
4. A complete exact receipt match is historical acknowledgment without reading
   current refs/objects; collision rejects. Receipt inspection never repairs or
   expires state. An absent receipt is not proof of a failed publication.
5. After attempted mutation, framing/EOF/timeout/failed close overrides a plausible
   success **or rejection** as `outcome: unknown`. Before mutation it is a transport
   failure with `outcome: not_attempted`. A framed rejection is authoritative only
   after clean close. Local post-ACK conflict preserves `acknowledged` remotely.
6. Cleanup preserves the first operation failure, records cleanup failures
   separately and reports any partial deletion; it must not claim rollback.

## Bounded indexing and portable filesystem identity

Scratch indexes use private, newly created temporary directories, never the
repository environment. Typed `(kind,id)` keys, DFS active/done state, pending
work, GC inventory and pagination-token deduplication are disk-backed. Bound
count to 16,777,216, stream bytes to 1 TiB, record bytes to 16 MiB, copy blocks to
64 KiB, manifests to 2 GiB and root/update arrays to 256. Enumeration beyond a
bounded complete report returns `invalid_bounds`, never a truncated success.

Use the existing transfer scratch map ceiling: **256 MiB on Windows or 32-bit;
8 GiB on 64-bit POSIX**. This is virtual map capacity, not promised resident
memory or guaranteed usable record count. Use checked `size_t` conversions,
fixed-size bounded caches and deterministic key iteration. Do not map a 1-TiB
stream or grow scratch automatically. `MDB_MAP_FULL`, allocation, disk-full,
reader/cursor and short-I/O failures close handles, delete only owned temporary
artifacts and preserve repository/remote guards. Test each ceiling with a small
test-only map, not by exhausting the machine. Repository/scratch-import map sizes
remain separately explicit; current Python `MAP_SIZE` (4 GiB POSIX, 256 MiB
Windows/32-bit) is not silently substituted for the 8-GiB index ceiling.

POSIX file identity uses the opened handle's device/inode plus canonical path;
Windows uses a wide-character opened handle's volume serial/file ID plus
canonical path. Identity serialization is platform-tagged, not a fabricated
POSIX inode on Windows. State-directory ownership uses the same mechanism.
No-follow containment is OS-level, including reparse-point rejection on Windows;
string prefix checks cannot substitute. File contents are fsynced before rename;
POSIX directory fsync is required where supported. Windows's missing directory
fsync/power-loss guarantee is reported, not simulated.

### Canonical JSON parity and vendoring

The canonical serializer emits compact, sorted-key **ASCII** JSON matching
`json.dumps(..., sort_keys=True, separators=(",", ":"), ensure_ascii=True,
allow_nan=False)` for accepted values. It is not RFC 8785/JCS and must not be
silently replaced with it.

- Accept null, booleans, arbitrary-size integral decimal values bounded by the
  document limit, finite IEEE-754 binary64 values, scalar Unicode strings,
  arrays and string-keyed objects. Boolean is not an integer in typed fields.
- Reject duplicate members, non-finite constants/overflow, invalid UTF-8,
  unpaired surrogates, embedded NUL in target strings/keys and excessive nesting
  (maximum 64 containers). General protocol documents use the same scalar rules;
  individual schemas impose their narrower type/range restrictions.
- Sort keys by Unicode scalar value; do not normalize Unicode. Escape quote and
  backslash; use `\b`, `\t`, `\n`, `\f`, `\r` for those controls and lowercase
  `\uXXXX` otherwise. Non-BMP scalars use surrogate pairs. Escape `/` only when
  the character itself requires it (ordinary `/` stays literal).
- Preserve integer vs float identity: integer `1` and float `1.0` serialize
  differently; preserve `-0.0`. Binary64 uses shortest round-trip digits with
  CPython's fixed/exponent thresholds, exponent sign and two-digit minimum
  exponent spelling. Do not use locale-dependent `printf`, generic `%.17g`, or
  coercion of integers through binary64. Read float tokens using correctly
  rounded binary64 conversion, then serialize canonically.
- Raw caller JSON may be parsed and canonicalized; identity-bearing stored/wire
  JSON must equal reserialization exactly. Document limits apply to both input
  and output. **Remote target subtrees only** reject credential/runtime fields
  recursively using `remotes.py:_EXTERNAL`, case-insensitively. That set does not
  apply to whole protocol/operation documents, which legitimately contain
  `profile` and `backend`. Backend remains a separate stored selector;
  repository remote target bytes remain opaque to the low-level repository API.

M17 vendors a minimal private JSON parser supporting raw-number tokens (yyjson)
and correctly rounded conversion/shortest binary64 formatting (Ryu plus the
required read-side conversion). Pin reviewed immutable upstream revisions,
licenses, source hashes and local adaptations in a third-party manifest; build
without downloads and export no vendor symbols/headers. Adapt the formatter to
CPython spelling, not the reverse. Standalone adapters retain stdlib codecs and
independent vectors, not a libdml dependency. Parity vectors include all integer
boundaries, long integers, subnormals, exponent transitions, ties, `-0.0`, Unicode
sort/escape cases, duplicate/reserved fields and limits. A Python parser success
alone is not a native parity test.

## Exact target v1 contracts

These shapes are frozen targets, not claims about current readers. Integers in
binary layouts are little-endian; there is no padding or implicit trailing data.
IDs are 16 bytes; SHA-256 digests are 32 bytes. Text IDs/digests are lowercase hex.
Names retain the current ASCII `[A-Za-z0-9][A-Za-z0-9._-]{0,127}` contract.

### Records, schema and remotes

Immutable record envelope/version and supported bodies remain exactly the
[record](../../spec/records.md) and [object](../../spec/objects.md) contracts,
record version 1, immutable kinds 2–6 and meta kind 1. Remove public unsupported
kinds, including tombstone interpretation; retain internal ref scan classification
without making refs immutable records. Schema metadata becomes integer **1**;
retain the final current head/tag/index/typed tracking/remote/receipt key layout.
Initialization still rejects unrelated nonempty environments. Named remote
`DMLR` v1 stays `magic[4], version:u8=1, backend_len:u8,
target_len:u16, backend, target`, with current validation and bounds.

Compaction continues to copy/validate **only LMDB**, excluding
`.dml-incremental-sync-v1`, external caches, state and scratch. No packed cache
exclusion or pack lifetime is introduced. M03 updates its schema validation and
M24 tests the unchanged external-state exclusion.

### DMLL v1 and DMLM v1 (M14 atomic cutover)

DMLL uses the **current multi-root header shape**, renumbered to its sole v1:
`magic[4]="DMLL", version:u32=1, root_count:u32, reserved:u32=0,
record_count:u64`, followed by `root_count` sorted unique commit IDs, then frames.
Root count is 0–256; zero roots iff zero records. A frame remains
`kind:u16, reserved:u16=0, record_length:u32, id[16], packed_record`.
Single-ref APIs require exactly one root; delete-only operations require zero.
There is no alternate 32-byte single-root parser. Validate typed identity,
dependency-first ordering, unique records, complete all-parent closure, no
extraneous records, totals, trailing bytes and all roots, independently of hashes.

DMLM is ASCII with this **single** header and row grammar:

```text
DMLM 1 ROOT_COUNT RECORD_COUNT TOTAL_BYTES STREAM_SHA256\n
root COMMIT_ID\n                         # repeated ROOT_COUNT times
KIND OBJECT_ID FRAME_SHA256 FRAME_BYTES\n   # repeated RECORD_COUNT times
```

Comments above explain repetition and are not bytes. Decimal is `0` or a
nonzero digit followed by digits; no signs/leading zeros. Roots are sorted unique;
rows have exactly one space between fields and final LF, no extra fields/lines.
`TOTAL_BYTES = 24 + 16*ROOT_COUNT + sum(FRAME_BYTES)`; kinds are 2–6. Row order is
stream order, not digest order. Header/row lines are at most 256 bytes including
LF. The whole manifest is at most 2 GiB. Ref kind belongs to explicit operation
updates/pointers, **not** a head-default manifest variant. A pointer has exactly
`ref_kind, root, manifest_sha256, stream_sha256`; a per-root pointer manifest has
one root; batch union has all unique put roots. Empty union is valid only for a
delete-only operation. SHA-256 covers the complete canonical stream/manifest.

### Descriptors, DMLP v1 and inspection (M04)

All publication APIs normalize single and batch operations to an array of 1–256
unique `(kind,name)` descriptors, canonically sorted heads before tags and then
ASCII name bytes. Fields are exactly `kind, name, op, expected, target`.
Kinds are `head|tag`; operations `put|force_put|delete`; absent IDs are explicit
null. Tags permit absent-only put or exact-ID delete; forced put requires head
and a present expected ID; delete requires expected and null target. Fetch uses
`put` descriptors with present target and captured tracking expectation.

Descriptor bytes are the existing canonical batch encoding:
`kind:u8` (head 0/tag 1), `op:u8` (put 0/force_put 1/delete 2), `name_len:u16`,
`name`, `expected_present:u8`, `expected[16]`, `target_present:u8`, `target[16]`.
Absent slots are all zero, presence flags are 0/1. Descriptor digest is SHA-256 of
these concatenated bytes, without a count prefix. Roots are sorted unique
non-null targets.

DMLP v1 is one envelope:

| Offset | Field |
| --- | --- |
| 0 | `magic[4]="DMLP"` |
| 4 | `version:u8=1` |
| 5 | `operation:u8=1` (typed ref publication only) |
| 6 | `update_count:u16` (1–256) |
| 8 | `created_at:u64` (UTC epoch seconds) |
| 16 | `updates_sha256[32]` |
| 48 | `stream_sha256[32]` |
| 80 | Exact canonical descriptor bytes, no trailing data |

The operation ID remains the validated receipt key, not a second embedded ID.
This gives scalar and batch callers complete inspectable identity without two
formats. Matching compares operation, all descriptors and stream digest, excluding
creation time; it does not consult current refs/objects. Validate the digest
against descriptor bytes. Native receipt retention remains **no objects**.
CAS receipt retention remains **all non-delete put roots**.

Native and CAS inspection have exactly
`profile:"dml-push-receipt-v1", operation_id, created_at, updates,
updates_sha256, roots, stream_sha256, token`. No scalar-only or implicit-head
inspection schema remains. `token` is lowercase hex of the **complete validated
stored value**, not a hash; limit remains 512 KiB encoded. CAS token uses canonical
stored JSON bytes. Same-value pruning compares exact bytes in the mutation;
inspection never reads current heads or expires receipts. TTL is disabled by
default; inclusive cutoff, timestamp overflow, ID collision and uncertain close
semantics remain unchanged. Receipt IDs are permanently caller-unique even after
pruning. M04 switches native and Python/remote projections together.

### Saved operation, seals and lifecycle (M18)

One canonical `intent.json` has exactly:
`profile:"dml-sync-operation-v1", version:1, action, target, operation_id,
updates, roots, pointers, stream_sha256, manifest_sha256, local`.
`action` is `push|fetch`; ID is present for both (fetch identity is not a remote
receipt). `target` is the current validated object with explicit backend.
Descriptors/roots/pointers use the shapes above; pointers are sorted by
`(ref_kind,root)` and cover every distinct `(kind,target)` put pair. Stream and
manifest hashes are always present after capture, including empty delete union.
There is no persisted pre-capture partial intent. Fetch snapshots every selected
ref before saving and never substitutes a later tip.

`local` is null for a transport-only push, otherwise exactly
`repository, repository_identity, remote_name, definition, tracking_expected,
owned_directory`. `definition` is null for an explicit unnamed endpoint or
`{backend,target}` for captured named-remote bytes. Tracking guards are always an
array of `{kind,name,expected}`, aligned with canonical updates; no scalar/batch
split. `owned_directory` is null for caller-owned state or
`{path,identity}` for automatically owned state. Filesystem identities use the
platform-tagged native handle contract above. Fetch requires non-null local;
porcelain push requires captured local guards. Runtime options/credentials are
never persisted. There is no separate `porcelain.json` or porcelain seal. Keep the existing
256-KiB maximum for saved intents; the seal/binding/marker files are each bounded
to 4096 bytes. Repeated pointers/roots do not authorize larger unbounded state.

`seal.json` is exactly `{profile:"dml-operation-seal-v1",version:1,
intent_sha256}`. Hash the complete canonical intent. `binding.json` is exactly
`{profile:"dml-operation-binding-v1",version:1,intent_sha256,
receiver_identity,destination_identity}`; destination is null for push.
Lifecycle markers retain distinct filenames (`attempt.json`,
`acknowledged.json`, `completed.json`, `lifecycle.json`) but use one schema:
`{profile:"dml-operation-state-v1",version:1,intent_sha256,stage}`.
Stage is `attempt|acknowledged|completed|pre_mutation_failed|paused|outcome_unknown`
as appropriate to the filename; `lifecycle.json` is the replaceable summary,
not authority to invent an ACK. Attempt is persisted before mutation;
acknowledged only after clean close; completed only after local integration.
Contradictory markers, missing seal/binding, copied identity, changed guards or
unresolved mutation never silently resume as a fresh operation.

CAS receipts in metadata store exactly `{intent: INTENT_WITH_LOCAL_NULL,
created_at: UINT64}` for a push. The target, ID, descriptors, roots/pointers and
hashes remain explicit. Receipt identity excludes local host state. M18 switches
all metadata receipt producers/readers **and the metadata version-1 envelope**
atomically; M25 only moves that authority.

### CAS metadata v1 (M18 cutover; M25 native authority)

`metadata.json` is canonical ASCII JSON, at most 1 MiB, exactly
`profile:"dml-cas-typed-refs-v1", inventory_scope:"typed-sha256", version:1,
heads, tags, receipts`, plus optional positive uint64 `receipt_ttl_seconds`.
Head/tag maps contain the explicit pointer shape above; receipt map keys match
embedded operation IDs. No absent-kind defaults, pack keys or embedded credentials.
Digest-named `pieces/` values are complete current frames; `manifests/` values
are current DMLM v1. All retained closures, including receipt-only roots and all
parents, undergo native scratch-import validation **before any PUT**. An existing
damaged closure cannot be repaired by staging. Publication uses one original
preflight ETag; no automatic rebase/retry. Routine operations require no list/delete.
GC retains every live head/tag/receipt closure and validates the entire ordered
namespace, exact token and metadata guards; partial/unknown sweep requires a new
inspection under operator-asserted quiescence.

### Strict current protocols (M20)

Keep command/profile `dml-incremental-sync-v1` and executable protocol
`dml-remote-adapter-v1`; they identify protocol families, not saved-intent kinds.
Keep existing canonical newline-JSON/raw-length framing, exact reply envelopes,
allowlisted verbs, payload bounds, deadline and clean-close requirements from the
[remote contract](../../spec/remote-adapters.md#framing-and-lifecycle-normative).
Replace scalar-only capability variants, not the framing transport.

Repository executable capabilities have exactly `protocol, mode, identity,
limits, features, ref_kinds`, with `mode:"repository"`,
`ref_kinds:["head","tag"]`, existing five limit fields and **mandatory** features
`has_batch,list_heads,push_receipts,atomic_batch`. `batch_max` is exactly 256.
Strict SSH capabilities have the current profile/inventory/identity and four
native limit fields, plus `ref_kinds:["head","tag"]`, `batch_max:256`, and the
same mandatory features. Base limits retain their exact current values.
Force, receipt expiry, reachable recovery, head/tag deletion, native GC and
staging administration remain separately advertised/authorized features. A
server can deny privileged work without failing ordinary sync negotiation.
`push_receipts` includes exact inspection/list/prune, not implicit TTL permission.
Unknown features or omitted declarations reject before staging; no scalar
batch emulation. Requests retain the current verb field schemas except that
`intent` and receipt inspection use their new sole v1 shapes.

CAS capabilities have exactly `protocol, mode, identity, checksum, limits,
features`, with `mode:"cas-store"`, `checksum:"sha256"`, and limit fields
`object_max,metadata_max,batch_max`. Require `head_batch` plus current mandatory
immutable/metadata verbs; batch maximum is 256, object capacity at least 2 GiB
and metadata capacity at least 1 MiB. `list_page` and `delete_object` remain
optional **together** as effective CAS GC permission (no new `cas_gc` feature
name). No CAS client infers permission from repository-mode features. Every
required limit is validated before staging. S3 adapters stay independently
installable.

### Application profiles and external reports

Retain exact current v1 porcelain collection/projection/WIP roles and error datum
shape while moving their owner to native services. Retain builtin binding,
literal/source/arguments/operation/trace/return and closure v1 roles; the sole
`dml://source/builtin/map/get/v1` handler performs **keyed** lookup. Remove the v2
handler and scenarios that require executable historical versions. Unknown URIs
may be ordinary data but never execution fallbacks. Distinct example application
roles remain distinct and v1; they are not native record kinds. Shipped
`example.scale@1/@2`, argument-map `double@1/@2` and ordinary-call
implementation-version dispatch are not arbitrary user data: M11 removes their
historical execution distinction. Any
replacement current implementation pair must have genuinely different
implementation/capture identity (for example direct versus decomposed scale
composition), not renamed old getter handlers; both use the sole keyed getter.

Sidecar path stays `.dml-incremental-sync-v1`. External staging report
`dml-external-staging-admin-v1`, caller-state report
`dml-caller-state-admin-v1`, and CAS GC report `dml-cas-gc-v1` retain their current
field semantics/tokens except for the recognized canonical DMLM/operation grammar.
M24/M28 move their token authority, not weaken containment or complete validation.
External S3 API/HTTP/SigV4, LMDB APIs, package release `0.1.0` and arbitrary user
URIs/values are not project format-version renumbering targets.

## Verification policy and implementation consequences

No format/service extraction is authorized in M00. Each successor must remove
its replaced production semantics and switch all inventory-listed consumers in
that same milestone; do not leave dual codecs or transient format versions.
Independent test codecs remain independent. Exact packets state their focused
positive/negative/fault/resource cases and installed C growth requirement.

Every affected milestone runs the installed-C consumer suite, final Quint gate
and packaging where the boundary changes. POSIX and Windows codepaths must both
be reviewed. New filesystem identity, no-follow, durable-write or process code
needs native Windows execution in a re-enabled CI job or a documented manual
Windows runner before claiming Windows verified. When unavailable, report the
exact gap and owner; do not count a compile stub, skip, Unix wrapper or disabled
job as Windows evidence. M00's Linux harness is a portable starting point, not a
Windows result. M30 may not silently close missing Windows runtime evidence.

# Saved-operation identity and lifecycle

## Authority boundary

This document owns the native saved-operation v1 codec, canonical identity,
local envelope, seals, bindings, durable lifecycle and CAS receipt-intent envelope.
[Incremental sync](incremental-sync.md#saved-state-and-explicit-resume) owns
transport execution and explicit recovery; [Python synchronization](python.md#syncoperation-state-and-recovery)
owns attachment and local integration. [Native CAS](cas.md) owns the CAS metadata
envelope and validation; [remote adapters](remote-adapters.md#shared-repository-authority)
owns publication. [Structured data](structured.md)
owns canonical ASCII JSON and remote-target validation; [transfer](transfer.md)
owns normalized publication descriptors and DMLP v1 receipts.

## Native codec

Installed `dml/operation.h` (also included by `dml/dml.h`) exposes
`dml_operation_canonicalize` for intent, seal, binding, state and CAS receipt
documents, and `dml_operation_digest` for complete intents. The codec validates
exact fields and copies normalized canonical JSON into an owned `dml_buffer`.
Free it with `dml_buffer_free`. Input is borrowed. Outputs must initially be empty;
null, dirty and overlapping output/error/input storage rejects without modifying
output. The digest output is unchanged on failure.

The codec uses service-level diagnostics, not new `dml_status` values. Pure codec
calls perform no repository, filesystem, persistence, lifecycle or network work.
The separate native lifecycle service owns opened state handles, checks their
filesystem identity and persists evidence. Neither service opens a repository
transaction or executes network or user code.

`require_canonical=true` rejects any spelling or array order differing from the
normalized result. Canonicalization sorts descriptors heads before tags, then
ASCII name; roots are sorted unique, pointers sort by `(ref_kind,root)`, and local
guards align with descriptors. The complete canonical intent bytes, including
`local`, are hashed with SHA-256. No historical loader or migration exists.

The public Python primitives are
`core.operation_canonicalize(kind, data, require_canonical=False)` returning
copied `bytes`, and `core.operation_digest(data)` returning 32 copied bytes.
`kind` is `intent`, `seal`, `binding`, `state` or `receipt`. The binding has the
same validation and bounds as the installed C service.

## Native lifecycle and filesystem identity

`dml_operation_create` seals a complete intent in an existing state directory;
`dml_operation_load` opens an existing checkpoint without repair. Both return an
owning `dml_operation_handle`, released with `dml_operation_destroy`. Creation
rejects preexisting state artifacts. Interrupted creation is incomplete, not an
invitation to regenerate missing files. `dml_operation_intent_copy` returns owned
canonical bytes; `dml_operation_inspect` returns copied classification and
binding/attempt/acknowledgment/completion flags.

The explicit actions are `dml_operation_bind`, `dml_operation_attempt`,
`dml_operation_acknowledge`, `dml_operation_complete`, `dml_operation_pause`,
`dml_operation_pre_mutation_failed` and `dml_operation_unknown`.
`dml_operation_check_binding` is read-only, including when no binding exists.
A handle retains the opened directory and copied original intent and guards.
Handles are not cross-process operation locks: hosts must serialize actions on
one checkpoint, and inspection/cleanup retains its separate quiescence contract.
Every action rechecks attachment and persisted evidence before writing. It never
refreshes guards, retries publication or holds an LMDB transaction across host I/O.

Lifecycle errors use native service categories: altered, incomplete or
contradictory saved evidence is `integrity_error`; a well-shaped copied/replaced
filesystem identity or changed supplied immutable binding is `conflict`.
Oversized documents are `invalid_bounds`, unsupported intent profiles/versions
are `unsupported_profile`, and allocation failures are `resource_error` with
`DML_OUT_OF_MEMORY` preserved as the core cause. These distinctions replace the
former host-level `invalid_state` classification for altered saved state.

All checkpoints require a bounded native-private `identity.json`, at most 4096
bytes, exactly `{identity,profile:"dml-operation-directory-v1",version:1}`.
`identity` is the tagged native identity of the original state directory. This is
not a user-editable operation document or a cleanup authorization token. Missing,
copied, moved or replaced state rejects without regenerating identity. Existing
intent/seal/binding/marker schemas remain unchanged. The additional ownership
file applies equally to explicit caller-owned and automatically allocated state;
only the latter is eligible for automatic cleanup.

`dml_operation_path_identity(path, repository, ...)` opens a directory, or its
`data.mdb` when `repository=true`, and returns owned ASCII bytes. Identity is
`posix:SHA256` or `windows:SHA256`, where the digest covers canonical JSON
`["posix", canonical_path, device, inode]` or
`["windows", canonical_path, volume_serial, file_id]`. The numbers come from the
opened OS handle, not a fabricated Windows inode. Path traversal rejects symlinks
and Windows reparse points. State paths must be supplied without resolving away
such components. These trusted-filesystem guards do not promise immunity to
inode/file-ID reuse or malicious administrators. Local repository and owned-state
identities require the platform tag; remote backend identities may remain opaque
64-digit lowercase SHA-256 strings. Repository-mode push and all fetch retain
captured-local identity checks; missing local repositories remain permitted for
offline load as specified by those modes.

Packed-CAS **push** has strict receipt-first source deferral: operation load and
read-only lookup never open or probe captured `local.repository/data.mdb`.
State-directory identity, seal, binding and saved evidence remain strict. Exact
historical metadata lookup succeeds even if its source is missing, replaced,
symlinked or unreadable. After receipt **absence**, resume enforces the captured
repository identity before new planning, staging or publication: replacement,
symlinks and unreadability reject without fallback or adopting the current CLI
repository. Only genuine captured-path absence plus a complete verified saved
plan bypasses attachment. After successful same-physical-source attachment, the
existing complete-plan proof may also recover an unavailable selected closure
(for example after local GC), without repairing or certifying source content.
Post-ACK tracking separately requires the exact
captured local identity before exposing its writer; failure preserves remote ACK.
Envelope load remains payload-free; artifact validation follows receipt absence.

Persistence uses fresh temporary files, file fsync and atomic installation or
replacement, followed by POSIX directory fsync where supported. Immutable POSIX
artifacts use no-replace `linkat` installation followed by temporary-name removal;
the replaceable summary uses `renameat`. Windows uses `MoveFileExW`. Failures
preserve the first error and do not claim rollback after an installed artifact.
Temporary files are not completion evidence. Windows does not provide the POSIX directory-fsync/power-loss guarantee;
Windows runtime identity and durability require separate platform evidence.

`dml_operation_classify` validates canonical intent and optional evidence bytes
without opening paths. The caller-state scanner uses this classifier for marker
relationships and the lifecycle loader for filesystem attachment; its existing
no-follow scan and exact-content cleanup token remain separate policy.

Python exposes corresponding `core.operation_create`, `operation_load`,
`operation_close`, `operation_intent`, `operation_inspect`, `operation_classify`,
`operation_path_identity`, `operation_bind`, `operation_check_binding` and explicit
stage methods. Handles are opaque owning capsules; close is idempotent and later
use rejects. Results are copied bytes/dictionaries. Runtime options cannot enter
these lifecycle methods. `SyncOperation` retains its capsule across endpoint I/O.

## Intent

`intent.json` is canonical ASCII JSON, at most 256 KiB, with exactly:

```text
{profile:"dml-sync-operation-v1", version:1, action, target, operation_id,
 updates, roots, pointers, stream_sha256, manifest_sha256, local}
```

- `action` is `push` or `fetch`; both require a validated operation ID. A fetch
  ID is local recovery identity, not a remote publication receipt.
- `target` is the canonical remote target with an explicit `backend`. Reserved
  external fields are forbidden throughout its target subtree. Runtime options,
  credentials and SSH configuration are never captured.
- `updates` has 1–256 unique typed descriptors, exactly
  `{kind,name,op,expected,target}`. A scalar is one row, not another profile.
  Publication uses the existing native descriptor rules. Fetch uses `put` with
  a present target and the captured tracking expectation, including for tags.
- `roots` is the sorted unique set of non-null descriptor targets.
- Payload mode is structural, not selected by backend name. Repository mode has
  both nonnull hex64 digests and complete pointers: one
  `{ref_kind,root,manifest_sha256,stream_sha256}` per distinct `(kind,target)` put.
  Same-root pointers agree across kinds; a sole root agrees with union hashes.
  Delete-only repository mode still has canonical empty-stream digests.
- Packed mode has **both digests null and `pointers:[]`**, including delete-only.
  Mixed null/non-null digests or nonempty pointers with null digests reject.
  Repository drivers reject packed mode; packed drivers reject repository mode.
- Fetch fixes every selected target before saving; recovery never substitutes a
  moving tip. An empty all-ref fetch checks its named definition and creates no
  saved operation.

`local` is null for a transport-only push. Otherwise it is exactly:

```text
{repository, repository_identity, remote_name, definition,
 tracking_expected, owned_directory}
```

`repository` is absolute. `definition` is null for an unnamed endpoint, otherwise
`{backend,target}` containing the captured named definition (its target omits the
redundant backend). A tracking label may remain in `remote_name` for an explicitly
selected endpoint without a saved definition. `tracking_expected` is always an
array of `{kind,name,expected}`, aligned with updates. Fetch/head/delete guards
must match the corresponding descriptor; absent-only tag publication can retain
a different local tracking guard. `owned_directory` is null for caller-owned
state, otherwise `{path,identity}` for the automatically allocated directory.
Fetch requires non-null `local` and a valid non-null `remote_name` tracking
label; guarded porcelain push captures local state as well. Packed CLI/porcelain
prepare MUST capture a nonnull source repository/path identity; `remote_name` and
`definition` may both be null for a low-level CLI operation. Prepare validates
selected closures, definition and all tracking guards in one caller-owned READ
snapshot using [native source validation](cas.md#source-backed-prepare), without
DMLL capture or hidden refs. `local:null` remains valid for direct C push and
stored historical receipt identity.

There is no `porcelain.json`, `porcelain-seal.json`, head/tag profile split,
scalar/batch saved version split or persisted pre-capture intent. Older intent
profiles, omitted kinds and separate porcelain envelopes reject untouched.

## Seal, binding and state

Each document is canonical ASCII JSON, at most 4096 bytes:

```text
seal.json:
 {profile:"dml-operation-seal-v1",version:1,intent_sha256}
binding.json:
 {profile:"dml-operation-binding-v1",version:1,intent_sha256,
  receiver_identity,destination_identity}
attempt.json / acknowledged.json / completed.json / lifecycle.json:
 {profile:"dml-operation-state-v1",version:1,intent_sha256,stage}
```

The binding destination is null for push and the captured local repository
identity for fetch. Fixed marker filenames require their matching stage;
`lifecycle.json` is the optional replaceable summary with stage `completed`,
`pre_mutation_failed`, `paused` or `outcome_unknown`. Creation writes a paused
summary. A missing summary classifies from durable markers: completed, remotely
acknowledged, unknown after attempt, otherwise paused. An acknowledged operation
awaiting local integration is presented as paused in the caller-state report. The native lifecycle service validates filename, identity and ordering
relationships; the pure codec only validates each document's shape.

Attempt evidence precedes execution; push ACK evidence follows clean remote
close; completion follows local integration. ACK requires an attempt and binding;
completion requires those and, for push, ACK. A summary cannot invent ACK or
completion, or classify an acknowledged operation as a pre-mutation failure.
Completed evidence remains terminal even if a later explicit retry fails after
receipt pruning; its summary cannot be downgraded. Completion first durably
removes the old summary, installs completion evidence, then writes the completed
summary. Each interrupted prefix is conservatively classifiable without treating
a contradictory old summary as completion. Changed seals, bindings, guards, pointers or stages reject before
execution. Unsupported state is not rewritten or cleaned up as a fresh operation.
Runtime options and credentials remain outside saved documents and seals.
Loading unresolved or unknown state never creates a fresh operation or refreshes
its captured guards. Filesystem cleanup remains a separately guarded operation;
loading or destroying a lifecycle handle does not discard saved state.

## CAS receipt identity

A retained CAS receipt is exactly `{intent,created_at}`. `intent` is a complete
push intent with `local:null`; the map key must equal its operation ID.
`created_at` is an unsigned 64-bit epoch timestamp. The bounded receipt document
must fit 256 KiB, including its wrapper. Complete projected intent equality
(including target, descriptors, pointers and both union digests) determines CAS
operation-ID collision; local host state and creation time are excluded.
SSH and executable-repository push/lookup requests likewise project `local:null`;
the sender's saved seal and binding still cover its full local envelope. A
receiver does not interpret another platform's sender-only repository paths.

The `dml-push-receipt-v1` inspection field set is unchanged; packed projection
has `stream_sha256:null` and the native descriptor digest, never a fabricated
DMLP stream. Packed receipts retain zero packs/objects. CAS tokens are
lowercase hex of the complete canonical stored receipt JSON, not an invented
DMLP wrapper or a digest. DMLP v1 remains the sole native repository receipt.
The [native CAS service](cas.md) owns metadata validation and bounded closure
planning, publication and metadata administration while retaining this version-1
envelope and receipt shape. Hosts supply bounded transport callbacks and convert
results; they do not independently decide CAS policy.

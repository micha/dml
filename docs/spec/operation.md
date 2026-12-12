# Saved-operation identity

## Authority boundary

This document owns the native saved-operation v1 codec, canonical identity,
local envelope, seals, bindings, lifecycle document shapes and CAS receipt-intent
envelope. [Incremental sync](incremental-sync.md#saved-state-and-explicit-resume)
owns execution and recovery policy; [Python synchronization](python.md#syncoperation-state-and-recovery)
owns attachment and local integration. [Remote adapters](remote-adapters.md#shared-repository-authority)
owns the CAS metadata envelope and publication. [Structured data](structured.md)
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

The codec uses service-level diagnostics, not new `dml_status` values. It performs
no repository, filesystem, persistence, lifecycle or network work. Host identities
are opaque lowercase SHA-256 strings. The current Python host adapter computes
repository identity from canonical path and `data.mdb` device/inode; automatic
state-directory ownership uses canonical path and directory device/inode. This
is not native portable-handle identity or an inode-reuse security guarantee.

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
- `pointers` has exactly one `{ref_kind,root,manifest_sha256,stream_sha256}` for
  every distinct `(kind,target)` put pair. Pointer roots and hashes are explicit.
  Pointers for the same root across kinds have identical hashes; with one
  distinct root, those hashes equal the union hashes.
- Both union digests are always present after capture, including the canonical
  empty union for a delete-only push. Fetch captures every selected ref before
  saving; recovery never substitutes a moving tip. An empty all-ref fetch checks
  its named definition and returns empty maps without creating a saved operation.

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
label; guarded porcelain push captures local state as well.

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
`lifecycle.json` is the replaceable summary with stage `completed`,
`pre_mutation_failed`, `paused` or `outcome_unknown`. The native codec validates
allowed stages; the host validates filename/identity/ordering relationships.

Attempt evidence precedes execution; push ACK evidence follows clean remote
close; completion follows local integration. ACK requires an attempt and binding;
completion requires those and, for push, ACK. A summary cannot invent ACK or
completion, or classify an acknowledged operation as a pre-mutation failure.
Completed evidence remains terminal even if a later explicit retry fails after
receipt pruning; its summary cannot be downgraded. Changed seals, bindings, guards, pointers or stages reject before
execution. Unsupported state is not rewritten or cleaned up as a fresh operation.
Native lifecycle, durable state persistence and portable OS identity remain
separate work; this codec does not claim that authority.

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

The M04 `dml-push-receipt-v1` inspection projection is unchanged. CAS tokens are
lowercase hex of the complete canonical stored receipt JSON, not an invented
DMLP wrapper or a digest. DMLP v1 remains the sole native repository receipt.
CAS metadata stays Python-owned with disposable SQLite indexing; moving that
authority into C must retain this version-1 envelope and receipt shape.

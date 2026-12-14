# Native offline administration

## Authority boundary

This document owns the installed [`dml/admin.h`](../../include/dml/admin.h)
inspection, classification, exact-token cleanup and OS containment contracts.
[Saved operations](operation.md) own operation identity, intent and lifecycle
schemas; [native manifests](manifest.md) own DMLM v1 and typed pieces.
[Incremental sync](incremental-sync.md#external-staging-administration) owns
sidecar workflow/recovery and remote privilege negotiation. [Python APIs](python.md#caller-state-inspection-and-cleanup)
own immutable wrappers and explicit caller acknowledgement; [repositories](repository.md#explicit-compaction)
own compact-copy exclusion.

## Scope and ownership

`dml_admin_inspect(path, kind, &inspection, error)` selects either:

- `DML_ADMIN_STAGING`: `path/.dml-incremental-sync-v1`, requiring an ordinary
  `data.mdb` entry only as a filesystem selection marker.
- `DML_ADMIN_CALLER_STATE`: one saved operation directory, or a parent containing
  saved-operation directories.

Inspection MUST NOT open an LMDB environment, read/hash/write `data.mdb`, inspect
`lock.mdb`, contact an endpoint, perform receipt lookup, retry publication or
cancel an operation. It reads only recognized ordinary files. Access-time
updates from ordinary OS reads are not a no-atime guarantee. Caller state,
explicit pack caches and CAS objects are outside staging selection.

The owning inspection handle retains opened directories, exact identities,
classified entries, the deletion plan, token and report. No repository,
transaction, Python object or borrowed LMDB page is retained.
`dml_admin_report_copy` returns owned canonical ASCII JSON.
`dml_admin_plan_copy` separately returns canonical JSON arrays `files` and
`directories` in actual deletion order. These arrays remain available after
cleanup consumes the handle; they do not authorize deletion independently of its
token. `dml_buffer_free` releases either copy and `dml_admin_destroy` releases the handle.
Destroying an inspection never deletes inspected artifacts.

Handle/buffer outputs MUST start NULL/empty and remain empty on failure. Output,
input and error storage MUST be disjoint. Cleanup results start zero and are the
explicit exception to failure-empty outputs: they report the confirmed deleted
subset even on failure. `dml_status` remains core-only; service diagnostics retain
native causes, stage and separate cleanup failures.

## OS no-follow containment

Paths are UTF-8. POSIX traversal uses opened directory descriptors,
`openat`/`O_NOFOLLOW`, `fstatat(AT_SYMLINK_NOFOLLOW)` and `fstat`. Windows uses
wide-character `CreateFileW(FILE_FLAG_OPEN_REPARSE_POINT)` and
`GetFileInformationByHandle`; ancestor handles prevent replacement while an
operation resolves a child. Directory and file identities come from OS handles,
not string-prefix containment. Canonical path spelling is not independent
permission to traverse a symlink or reparse point.

Symlinks/reparse points in path ancestors reject selection. Recognized entries
that are links, wrong types, hardlinked regular files, unreadable or malformed
block the entire plan. Unknown files are never read; unknown directories are
opaque and never traversed. Cleanup rechecks attachment and exact file identity
before each mutation; directory node identity is rechecked after child removal.
No `rmtree` or generic recursive deletion is used.

All users MUST be stopped and path entries kept trusted and stable during
cleanup. Quiescence is an operator precondition, not a lock, active-session
detector or hostile-filesystem security boundary. This is not an atomic
filesystem snapshot or an identity-ABA generation guarantee.

## Recognized staging grammar

Only the sole canonical DMLM v1 multi-root grammar, native typed piece validation
and the following current scratch grammar are recognized. Completed filenames
are lowercase 64-hex SHA-256 digests and MUST match full file content. Pieces also
pass native record framing, packed-record and exact typed-ID checks; manifests
pass native header/row/count/total validation using the already opened reader.
This does not establish closure completeness or repository integrity.

`SUFFIX` is exactly eight lowercase ASCII letters, digits or underscores.
`EXPORT_SUFFIX` is six ASCII letters/digits, or three hyphen-separated decimal
fields of 1–10 digits. Temporary file contents may be partial and are not decoded,
but their complete content hashes and OS identities enter the token.

| Directory | Permitted files/directories |
| --- | --- |
| Sidecar root | `pieces`, `manifests`; `.capture-SUFFIX`, `.inventory-SUFFIX`, `.publish-SUFFIX`, `.receive-SUFFIX`, `.manifest-SUFFIX` directories |
| `pieces`, `manifests` | Completed digest files; `.incoming-SUFFIX` or `.incoming-EXPORT_SUFFIX` regular files |
| `.capture-SUFFIX` | `capture.dmll`, `manifest`; `dml-inventory-SUFFIX`, `.dml-export-EXPORT_SUFFIX` directories |
| `.inventory-SUFFIX` | `frame` |
| `.publish-SUFFIX` | `input.dmll`, `scratch` regular files |
| `.receive-SUFFIX` | `piece` |
| `.manifest-SUFFIX` | `manifest` |
| `.capture-SUFFIX/dml-inventory-SUFFIX` | `rows`, `piece` |
| `.capture-SUFFIX/.dml-export-EXPORT_SUFFIX` | `index` regular scratch file |

## Caller-state classification

Recognized metadata is exactly `identity.json`, `intent.json`, `seal.json`,
`binding.json`, `attempt.json`, `acknowledged.json`, `completed.json` and
`lifecycle.json`, plus optional `data`. Repository payload mode uses the staging
grammar above. Packed payload mode uses only the closed grammar below; it has
no manifest bridge or recursive temporary-directory exception.
The mandatory directory identity rejects copied/replaced paths. Canonical intent,
seal, binding and marker validation delegates to the saved-operation v1 codec
and pure classifier; no historical operation family or DMLM version is accepted.
Captured caller-owned directory identity must match this directory. Offline
administration checks an existing captured local repository's `data.mdb` handle
identity; a missing repository is allowed. This differs from packed-push envelope
load and historical lookup, which defer all source probing until receipt absence.
The admin no-follow identity probe does not read the file or open LMDB. Endpoint
paths are never contacted.

### Closed packed data grammar

Packed `data/` contains only `plan.json`, `packs/<hex64>` and
`downloads/<hex64>` with their directories. Push plan rows name `packs/`; fetch
rows name `downloads/`. Only complete declared payload files may be present;
missing declared files are resumable. Out-of-plan and unknown entries are never
read or automatically deleted. Interrupted temporary installs block cleanup.
All ancestor/entry no-follow, reparse, hardlink, identity and stale-token rules
above apply.

`plan.json` is canonical JSON, at most **1 MiB**, not the 4096-byte marker limit:

```text
{action:"push"|"fetch",intent_sha256,metadata_sha256,
 packs:[{sha256,size,index_offset,index_sha256,records},...],
 profile:"dml-packed-plan-v1",version:1}
```

Rows sort uniquely by whole SHA. Intent digest/action must match the complete
saved intent; hashes are lowercase hex64 and descriptors obey
[DMLK bounds](cas.md#dmlk-v1-codec). Inspection streams full-file and exact-tail
hashes and checks descriptor/file/index-header/footer agreement. It does not
inflate packs, open LMDB or certify record closure. A metadata hash is a freshness
trigger, not a keyed seal; [native resume](cas.md#saved-pack-plans-and-explicit-resume)
owns current-catalog/guard/closure revalidation. Envelope load and exact receipt
lookup do not scan payloads; artifact validation follows receipt absence.

Classification is:

- `completed`: confirmed completion, including local tracking integration.
- `pre_mutation_failed`: latest explicit execution failed before final mutation;
  this is not proof that no earlier attempt published.
- `paused`: prepared/unattempted state, explicit pause, or remote ACK awaiting
  local integration.
- `outcome_unknown`: attempted publication/import without confirmed completion;
  old attempted state without lifecycle evidence remains conservative unknown.
- `corrupt_or_foreign`: unknown entries or unverifiable envelope/data. Any such
  entry suppresses the token and blocks the entire parent cleanup.

Only `completed` and `pre_mutation_failed` are cleanup-safe by default. Other
valid states require explicit `include_unresolved=true`, relinquishing recovery
evidence without implying cancellation or remote failure.

## Reports, guards and partial failure

Reports retain `dml-external-staging-admin-v1` and
`dml-caller-state-admin-v1` field/token semantics. Tokens hash canonical JSON over
the absolute selected path and complete recognized inventory, including paths,
node/file identity, link count, size, timestamps and content SHA-256; staging
also includes repository node identity and sidecar presence. Python is only a
value/report projection and does not independently mint tokens or authorize
cleanup.

`dml_admin_cleanup(inspection, expected, quiescent, include_unresolved, &result, error)`
MUST reinspect and match both the exact original token and the supplied lowercase
SHA-256 token before mutation. Staging requires `quiescent=true`; unresolved
caller states require explicit acknowledgement. An absent sidecar is a guarded
zero-removal no-op, never implicit creation.

Staging removes recognized files and empty temporary directories only, keeping
its root and any `pieces`/`manifests` directories. Caller cleanup removes a
single selected state directory, or all selected states while leaving the empty
parent. Unknown/unrelated files and caller recovery outside the selected scope
are never deleted. Open handles are closed before directory removal; Windows
external handles can still deny deletion and are never forcibly closed.

Counts are confirmed `removed_states`, `removed_files`, `removed_directories`
and logical `removed_bytes`, not allocated storage or guaranteed immediately
reusable space. Once reinspection passes and cleanup enters the mutation phase,
it consumes its handle; argument/guard rejection does not. A partial error
preserves the primary failure, records secondary cleanup diagnostics separately
and returns the exact deleted subset with `reinspection_required=true`.
Confirmed counts identify exact leading prefixes of the immutable plan's `files`
and `directories` arrays; all file deletions precede directory deletions.
There is no rollback or implicit retry. Reinspect and use a new token. If envelope
evidence was deleted, the remainder is corrupt and requires manual operator
investigation. Windows provides no directory-fsync/power-loss guarantee.

## Bounds and verification

A complete report is required; bounds never return a truncated successful plan.
Public limits bound entry count, aggregate scan metadata/path allocation and
path depth. Paths are limited to 32,768 UTF-8 bytes; recognized grammar adds only
its fixed shallow depth. Artifact bytes are bounded to 1 TiB, manifests to 2 GiB,
pieces to 16 MiB plus framing, intents to 256 KiB and markers to 4096 bytes.
Canonical token/report serialization also obeys the structured service's 16-MiB
ceiling. POSIX timestamp nanoseconds must fit signed 64-bit storage; Windows
FILETIME-to-nanoseconds conversion must fit unsigned 64-bit storage. Unrepresentable
timestamps reject with `invalid_bounds`, never wrap into a different token.
Test-only reduced ceilings exercise exhaustion without consuming those
production limits. Fault hooks are absent from installed `libdml`.

[Installed-C consumers](../../tests/README.md#installed-c-consumers), native fault
checks, independent token vectors, Python/CLI workflows and wheel checks validate
these boundaries separately. Linux execution does not establish Windows/macOS
runtime behavior.

# Python APIs

## Authority boundary

This document owns the local `daggerml` porcelain, the public `daggerml.core`
module's Python arguments, results, errors and handle lifetime, and the installed
`daggerml.remotes` helpers. The [C core contracts](README.md#concept-ownership)
own repository and encoding semantics; [native profiles](profile.md) own exact
porcelain recognition, resolution, selection and provenance, and
[native authoring](author.md) owns frozen datum/staged-node plans, captured WIP
append/retention, profile construction and the canonical porcelain Error payload.
[Native structured data](structured.md) owns canonical JSON and target schemas.
[Native administration](admin.md) owns offline classification, cleanup tokens,
recognized file grammar and OS no-follow containment. [Native endpoints](endpoint.md)
owns current protocol validators and repository endpoint dispatch.
[Native synchronization](sync.md) owns action ordering, missing-piece planning and
shared first-write/reply/closure decisions.
The [unified CLI](cli.md) owns the
installed `dml` command and `python -m daggerml`; these compose the direct calls
without changing this API. See [Build and validation](../../README.md#install-the-python-binding)
for installation.

The binding targets GIL-enabled CPython 3.10 or newer in the main interpreter.
The public record constants are only `core.REC_DATUM = 2`, `core.REC_NODE = 3`,
`core.REC_DAG = 4`, `core.REC_TREE = 5` and `core.REC_COMMIT = 6`. It exports no
`REC_REF`, `REC_TOMBSTONE`, `REC_EXEC` or `REC_EXEC_REQUEST`. Ref selectors
`core.REF_HEAD = 0`, `core.REF_TAG = 1` and `core.REF_INDEX = 2` are separate from
record types. Schema and unsupported-kind rejection follow the
[native repository](repository.md#repository-contents-and-initialization) and
[record](records.md#packed-representation) contracts.
The `core` module exposes the local operations below, not the entire C API.
It has no implicit ref selections, transactions, retries or publication workflows.
The separate local porcelain owns the explicit workflows described next. See
[internal built-ins](../internal-builtins.md) for a separate installed module
that records fixed calls through this binding.

## Installed host surface

The wheel installs one native extension and the current host adapters below.
`dml` and `python -m daggerml` share one grammar, including restricted `serve`.
Private sync modules cannot be executed as alternate clients. Native methods are
part of the same wheel: host adapters call them directly, without feature probes
or compatibility fallbacks. Remote protocol capability negotiation is separate
and remains required.

| Modules | Host responsibility |
| --- | --- |
| `__init__`, `__main__` | Public exports and dispatch to the sole CLI. |
| `cli` | Arguments, presentation and explicit user confirmation. |
| `_completion` | Static shell-source generation from the CLI's argparse tree; no Tab-time Python runtime. |
| `_porcelain` | Repository/context lifetime and ergonomic ref/snapshot wrappers. |
| `_porcelain_errors`, `_merge` | Exception and copied native merge-result conversion. |
| `_porcelain_datums` | Freeze/thaw exact Python values and exception diagnostics; native authoring owns encoding. |
| `_porcelain_nodes`, `_porcelain_profiles` | Stored-identity references, native query conversion and immediate provenance authoring. |
| `_porcelain_builder` | User context/exception handling and native author-plan lifetime; no writer spans user code. |
| `builtin`, `calls` | Copied native profiles and scoped Python callbacks, thread/context and object ownership. |
| `remotes`, `_porcelain_remotes`, `_porcelain_tracking` | Typed descriptors, runtime-option conversion and lazy/offline selectors over native guarded operations. |
| `_porcelain_sync`, `_porcelain_batch`, `_operation` | Saved-operation handles and ergonomic recovery/result conversion; native state and guards remain authoritative. |
| `_record_stream`, `_incremental_files`, `_atomic_sync` | Export/manifest handle lifetime, copied selection consistency and bounded disk-I/O adapters. |
| `_sync_files` | Chunked file I/O, host-value conversion and native structured-data calls, not a domain codec. |
| `_incremental_sync`, `_sync_driver`, `_sync_outcome` | Transport selection, execution of native requested I/O and forwarding process evidence to native reducers. |
| `_sync_ssh`, `_incremental_ssh`, `remote_adapter` | Spawn, pipes, deadlines and bounded framing; restricted serving forwards to native endpoint dispatch under explicit grants. |
| `_object_store` | Bounded transport/cache callbacks and native CAS-plan lifetime, not metadata/publication/GC policy. |
| `_push_receipts`, `_porcelain_maintenance`, `_remote_admin`, `_state_admin`, `_staging_admin` | Option/report conversion, presentation and explicit administration; native services own receipts, classification, tokens and cleanup policy. |

The separately packaged SDK adapter remains independent of `daggerml`; see
[remote adapters](remote-adapters.md). Wheel audits assert this current module,
native-method and console-entrypoint surface, rather than loading historical
aliases. Removed interfaces reject; they are not compatibility shims.

## Native sync-driver binding

`core.sync_driver_open(intent, directory, state_directory=None, protocol="ssh",
lookup=False, piece_budget=None, destination_identity=None, manifest_path=None,
push=False, batch_max=None, selection=None, target=None, verify_source=False,
repository=None, pack_cache=None, import_map_size=0)`
returns an owning, creating-thread-bound capsule.
`intent` is canonical operation bytes; `directory` is immutable staging.
`state_directory` optionally loads the exact native saved operation.
`protocol` is `"ssh"`, `"repository"` or `"cas-store"`, the actual underlying
protocol rather than an adapter's repository-shaped facade. Identity is bytes or
`None`. Flags must be actual Booleans; budgets and batch sizes must be exact
nonnegative integers, not Booleans. Batch size defaults to the native maximum of
256. Paths accept filesystem-path objects and reject embedded NULs.
`import_map_size` is an exact non-Boolean `size_t` integer: zero selects the
64-MiB packed scratch-import default; nonzero must be at least 1 MiB. Negative or
overflowing values raise `OverflowError`. The option is copied, runtime-only,
and never automatically grows. CLI/porcelain forwards its explicit `map_size`
for packed saved-plan closure reconstruction; source/receiving repository maps
remain separate. Insufficient capacity reports `map_full` before publication.

With `intent=None` and `selection=None`, `manifest_path` and `push` select
transfer-only operation; it cannot publish or change saved state. Its optional
`verify_source` flag additionally verifies the complete source after fetching
locally missing pieces. With `selection` set to canonical `select_batch` request
bytes, `target` supplies canonical explicit-target bytes and selects pre-seal
native source selection. Full sessions use the sealed intent's direction, roots
and guards. Runtime credentials/options never enter that intent.

`core.sync_driver_next(handle)` returns a detached dictionary: action-name string
`kind`, integer `sequence`, tuple `rows`, tuple `packs`, optional `path`/`intent`,
copied `selection`/`metadata`/`etag` bytes or `None`, Boolean `manifest`, `ranged`,
`recheck`, `push`, `attempted`, `acknowledged`, integer `range_start`/`range_end`,
and `outcome`/`failure` strings. A repository row is
`(record_kind, object_id_bytes, sha256_bytes, size)`; `manifest` identifies its
repository immutable family. Packed actions instead carry pack-info mappings;
rows and packs are never both populated. PUBLISH metadata is the complete native
candidate, not a host-reconstructed snapshot. Recheck SNAPSHOT is read-only. Repeating this call does not consume
an action, including after a Python result-allocation failure.

`core.sync_driver_event(handle, sequence, event, bytes=None, etag=None,
available=None, failure="ok", close_ack=False, eof=False, exit_ok=False,
reaped=False, created=False)` returns `None`. `created` is meaningful only for
packed STAGE COMPLETE; it is an exact bool. Native events are `complete`, `capabilities`,
`found`, `not_found`, `metadata`, `available`, `attempt`, `closed`, `finish`,
`failure`, `cancel`, `integrated` and `selected`. `selection` carries the copied
request during `select` and the copied native result at `local_ready`/`done`.
Availability is an exact tuple of at most
256 actual Booleans; close flags must also be Booleans. Unsupported names raise
`ValueError`, operand-type errors raise `TypeError`, and native shape/order or
progress failures raise service `core.Error`. The native contract owns which
fields are valid for each pending action; arbitrary extra fields are not ignored.

`core.sync_driver_close(handle)` is idempotent on the creating thread and capsule
finalization also frees owned resources. Other calls reject closed/foreign-thread
handles with `RuntimeError`. The binding performs no network IO. The private
`_sync_driver` module executes typed actions and preserves the first host error,
reporting secondary cleanup failures separately. Local post-ACK integration errors
do not rewrite the remote outcome. See [the native driver](sync.md#transport-neutral-driver)
for ordering, closure, durability and resource contracts.

## Native session-outcome binding

`core.sync_outcome_open()` returns an opaque, creating-thread-bound capsule over
[the native outcome reducer](sync.md). `core.sync_outcome_close(handle)` destroys
it and is idempotent on the creating thread; capsule finalization also frees it.
Other calls reject closed handles or foreign-thread use with `RuntimeError`.
The capsule owns no process, pipe, timer or repository.

`core.sync_outcome_request(handle, operation)` reports an already validated
operation immediately before its first attempted request write.
`core.sync_outcome_reply(handle, status=None, terminal=False, published=True)`
reports its already validated reply; flags must be actual Booleans. `None` is
success, `status` is a wire error string, `terminal` marks an SSH terminal
rejection, and `published` projects a CAS-metadata result. Native code owns the
operation/error/CAS classification. These arguments are positional.

`core.sync_outcome_event(handle, event)` accepts the native event names:
`read_request`, `mutation_attempt`, `close_request`, `reply_ack`, `reply_reject`,
`reply_uncertain`, `terminal_reject`, `close_ack`, `eof`, `exit_ok`, `exit_failed`,
`transport`, `framing`, `timeout`, `cancel`, `noise`, `close_failed` and `finish`.
An unknown name raises `ValueError`; invalid native transitions raise
`core.Error` without changing the handle.

`core.sync_outcome_info(handle)` copies a dictionary with Boolean `attempted`,
`finalized` and `uncertain`, service-code string `failure`, and `outcome` equal
to `None` before finalization or `not_attempted`, `rejected`, `acknowledged` or
`unknown` afterward. Reporting a transport-failure event itself does not raise:
inspection separates the observed service failure from the mutation outcome.
SSH and executable hosts use this same native state and finish after child
cleanup/reaping; no process operation occurs inside the binding.

## Native endpoint binding

`core.endpoint_validate_capabilities(kind, json_bytes)`,
`core.endpoint_validate_request(kind, json_bytes)` and
`core.endpoint_validate_reply(kind, request_bytes, reply_bytes)` accept kind
`"ssh"`, `"repository"` or `"cas-store"` and return `None` after native validation.
`core.endpoint_validate_result(operation, json_bytes)` validates the native
maintenance result. Failures use the shared service `core.Error` diagnostics.

`core.endpoint_open(path, map_size, grants, receipt_ttl_seconds, kind="ssh")`
returns an owning, creating-thread-bound capsule. Numeric options MUST be exact
nonnegative integers, not booleans; map size, grants and TTL are range-checked as
`size_t`, uint32 and uint64 without truncation before path/native effects.
`core.endpoint_request(handle,
json_bytes)` and `core.endpoint_advance(handle, payload_bytes)` return detached
`(action, bytes, size)` tuples using `"reply"`, `"read"`, `"write"`, `"done"` or
`"close"`. The native [action lifecycle](endpoint.md#repository-dispatch) applies;
no IO callback or Python domain dispatch occurs in the service.
`core.endpoint_close(handle)` is idempotent. Capsule finalization also destroys
owned native state, but explicit close is preferred. The SSH shell only performs
bounded framing and process IO, maps native diagnostics and supplies configured
grants. The standalone S3 adapter does not import this binding.

## Local Python porcelain

`import daggerml as dml` exports `open`, `Repository`, `Head`, `Commit`, `Dag`,
`DagBuilder`, `Node`, `Uri`, `Map`, `Set`, `Error`, the remote descriptors/handles below,
`SyncOperation`, the frozen maintenance reports `RepoStats`, `IntegrityReport`,
`ReceiptInfo`, `StagingReport`, `StateReport`, `GcReport`, the state functions
`inspect_state` / `cleanup_state`, and the error classes below. These
stdlib-only helpers provide repository/ref administration, DAG authoring,
provenance-preserving collections, immutable local tags, offline typed tracking snapshots,
guarded local merging, typed remote definitions/lazy selection and explicit guarded
synchronization with sealed recovery.
They compose the native API without changing native records, CLI initialization,
`builtin`, `calls` or the `remotes` host-adapter module. Repository and thread restrictions in
[Handles and errors](#handles-and-errors) also apply.

### Repository and snapshots

- `dml.open(path, *, create=False, default_branch="main", map_size=0, read_only=False)` returns a
  `Repository` with context-manager support and idempotent explicit `close()`.
  A newly created environment (no `data.mdb` before open, and only the schema
  entry in the initial write snapshot) gets the universal empty-tree,
  zero-parent commit and the selected head. `default_branch=None` suppresses
  this. Opening existing storage never recreates a deleted default head;
  existing native/CLI-initialized ref-less storage remains ref-less.
- `repo.refs.heads` is a mapping with string names following the
  [native name profile](objects.md#names-and-canonical-ordering). Lookup returns
  a `Head` pinned to the observed commit. Assigning a same-Repository `Head` or
  `Commit` creates a ref and rejects an existing name. `del` and `pop` read and
  expected-delete atomically; `pop` returns the deleted `Commit` and supports
  the usual missing-key default. Missing keys raise `NotFoundError`, also a
  `KeyError`, so mapping `get` and membership work normally.
- `repo.refs.tags` is a separate mapping with the same name, create-only assignment,
  missing-key/default and atomic `del`/`pop` conventions as heads. Assignment
  accepts a same-Repository `Head` or `Commit`; lookup and `pop` return an immutable
  `Commit`, not a `Head`. There is no hidden tag authoring or overwrite operation.
  [Native local tags](repository.md#local-tags) retain complete history and objects.
  For both ref mappings, defaults and membership follow native `NotFoundError`,
  including a missing selected target, not merely raw-row absence. They are not
  integrity inspection or repair: `pop(name, default)` leaves such a dangling row
  untouched. Use native raw enumeration/expected-delete for explicit repair.
- `repo.refs.index` reads local [index refs](repository.md#index-refs) as immutable
  `Commit` snapshots. It supports lookup, iteration, length, membership, `get`
  and atomic expected-ID `del`/`pop` (including a missing-key default), but no
  assignment. Names and missing-target behavior follow the local ref mappings.
  These refs retain work in progress across crashes; they are not remote sync
  inventory or publication targets and do not block named-remote orphan guards.
- `Commit` is an immutable `Mapping[str, Node]` over a Tree. Its `id` is exactly
  16-byte `bytes`; `parents` is an ordered tuple of `Commit`s. It has no `dag`
  method. Commit equality and hashing compare repository identity and commit ID,
  not the optional tag origin described below.
- `Head` delegates snapshot reads and exposes `name`, `id`, `parents`, `commit`,
  `dag(name)`, DAG-entry deletion, `merge(other, *, ff_only=False, strict=False)` and `delete()`.
  A lookup does not refresh existing handles. Successful authoring, DAG-entry
  deletion or merge advances that handle in place; other handles remain pinned.
  `head.delete()` compares the stored ref with the handle's observed ID in the
  same write transaction; a moved or deleted branch raises `ConflictError`.
  This is a value-based guard, not a generation/ABA guard.

### Maintenance and history

The direct `core.history_open(txn, root_id, all_parents, limit)` binding returns an
owning capsule over a caller-owned read transaction. `core.history_next(cursor)`
returns `("row", {"id": bytes, "tree": bytes, "parents": tuple[bytes, ...]})`,
`("end", None)` or `("limit", None)`; all row values are detached copies.
`core.history_close(cursor)` is idempotent and reports explicit native cleanup
failure. The capsule retains its transaction;
ending that transaction while a cursor remains open raises `RuntimeError`.
Operations use the creating thread; dropping the capsule releases its private
scratch. Service failures use the existing three-argument `core.Error` shape,
with service code as status and additional `.cause`/`.stage` diagnostics, plus
secondary `.cleanup_native_code`/`.cleanup_detail` fields. Porcelain translation
preserves these attributes. The shared Python/CLI cursor-lifetime wrapper preserves
a primary exception if explicit close also fails, attaching cleanup diagnostics
separately. Implicit capsule finalization is best-effort; use explicit close for a
cleanup result. `dml_status` remains core-only.

`read_only=True` MUST be a boolean, rejects `create=True` with `InvalidStateError`,
and opens through `core.repo_open_readonly`; it does not extend `data.mdb` or apply
`map_size`. It still uses LMDB's ordinary lock file. `repo.read_only` exposes the
mode. Every repository mutation MUST reject with `InvalidStateError`, including
DAG authoring, merge, all ref/definition/tracking writes, GC, receipt pruning,
sidecar cleanup, sync prepare/push/fetch/pull/resume, and remote maintenance writes.
Remote inspection and offline state administration remain allowed. Compact copies
write a distinct destination and are allowed from read-only sources.

- `repo.stats()` returns a detached frozen `RepoStats` containing all
  [25 native statistics fields](repository.md#repository-statistics). Statistics are not an
  integrity audit or physical-space guarantee.
- `repo.check(*, include_unreachable=False)` returns frozen `IntegrityReport`
  with the [nine native counters](#integrity-results) and boolean `clean`.
  `unreachable` is `None` by default; with the boolean option enabled it is a sorted
  tuple of `(native_record_type: int, id: bytes)` pairs for intact unreachable
  objects. Damage is reported, not silently repaired.
- `repo.gc()` returns the integer removed-object count only after one atomic
  `txn_collect_garbage` write transaction commits. Integrity damage blocks collection.
- `repo.compact(destination)` creates a distinct validated copy and returns `None`.
  Nonempty/live destinations and the source itself reject; it never replaces
  storage, collects objects or copies sidecars/caller state.
- `repo.log(start, *, all_parents=False, limit=None)` and
  `commit.history(*, all_parents=False, limit=None)` return tuples of copied-ID
  `Commit` wrappers; they do not pin objects or write the repository. `start` is a
  same-Repository `Head`/`Commit` or exact 16-byte ID. Both wrappers use the
  [native history cursor](history.md), not a Python graph walker. Parent order,
  deduplication, cycle rejection, bounds and limited-validation scope follow that
  contract. `all_parents` MUST be boolean; `limit` is a nonnegative integer up to
  16,777,216, `None` or `UINT64_MAX` for unbounded traversal. Zero returns an empty
  tuple without dereferencing the root. Returned wrappers do not promise the
  objects remain stored after later GC.
- `repo.receipts` and `origin.receipts` expose `.list()` (sorted list of frozen
  `ReceiptInfo`), `.inspect(operation_id)`, `.prune(operation_id, expected=token)`
  and `.prune_older_than("7d")` (integer removed count). Inspections expose
  exactly `profile: "dml-push-receipt-v1"`, `operation_id`, `created_at`, `updates`,
  `updates_sha256`, `roots`, `stream_sha256`, `token`, on native and CAS endpoints.
  `updates` is a tuple of frozen descriptors with `kind,name,op,expected,target`;
  `roots` is a sorted unique tuple of non-null targets. No scalar/batch aliases
  remain. IDs/digests/tokens are lowercase hex strings. The token is the exact serialized receipt, **not** a
  SHA-256 scan token. Pruning relinquishes acknowledgement, not live refs or data;
  native and packed CAS receipts retain acknowledgement metadata, not objects.
  [Expiry semantics](incremental-sync.md#guarded-force-push-and-receipt-expiry)
  own age/TTL effects; automatic expiry remains default-off.
- `repo.staging` and `origin.staging` expose `.inspect()` (frozen `StagingReport`)
  and `.cleanup(expected=token, quiescent=True)` (frozen removal counts).
  Reports copy immutable piece/manifest counts, temporary paths and issues.
  Cleanup requires the exact path/identity/content scan token and an explicit
  operator assertion that **all users are stopped**. It never cleans caller state.
  CAS staging and SSH/repository servers without `staging_admin` raise
  `UnsupportedProfileError`; server grants remain default-off.

`origin.gc_inspect()` returns frozen `GcReport`. Native reports contain `clean`,
`report: IntegrityReport` and `stats: RepoStats`; CAS reports contain inventory
counts, metadata ETag, `collectible` and an exact scan `token`. Inapplicable optional
scalar/report fields are `None`; foreign-key tuples and truncation flags default
to empty/false. `origin.gc(*, expected=None, quiescent=False)` returns
`GcReport` removal counts. CAS collection requires its inspected token and
`quiescent=True`; native collection accepts neither CAS guard, uses one atomic
integrity-checked native transaction, and requires the server's explicit `native_gc`
grant. CAS partial/ambiguous sweeps and native staging partial deletion require
reinspection, never automatic retry. Maintenance retains the original pinned
remote definition and existing self-target/open-handle guards. See
[native maintenance](incremental-sync.md#remote-native-maintenance) and
[CAS GC](incremental-sync.md#explicit-cas-garbage-collection) for retention and
privilege boundaries.

### Offline tracking snapshots

`repo.refs.remotes[remote].heads[name]` and `.tags[name]` read only local tracking
state and return pinned immutable `Commit`s, never authoring `Head`s. Remote/name
strings use the native name profile. Namespace lookup is a validated offline
handle, including for a remote with no tracking rows; it does not resolve a named
remote definition, verify an endpoint, contact a network or refresh snapshots.
Iteration of `repo.refs.remotes` lists the sorted union of remote labels present
in either tracking kind, not saved remote definitions. Each child mapping lists
only its own kind; native malformed-namespace failures propagate.

Tracking mappings have no assignment/update operation. Native guarded advancement
is plumbing for explicitly confirmed synchronization, not an arbitrary public
porcelain setter. `del`/`pop` read and expected-delete within one write transaction;
`pop` returns an ordinary `Commit` and supports missing-key defaults as local refs
do. Its selected raw-ID read distinguishes a missing row from a dangling target;
explicit release can remove the latter without dereferencing it. Ordinary snapshot
lookup still validates the target. `delete_expected(name, snapshot)` instead compares with an explicitly supplied
same-Repository `Commit` (or pinned `Head` snapshot); it never refreshes that guard.
A stale ID rejects and rolls back. These are value guards, not generation/ABA
checks. No operation changes local heads or tags or implicitly collects objects.

Tracking snapshots have `tag_name=None`, even for a tracked tag or an ID also
named by a local tag. They can be explicitly adopted into a local head or local
tag. Only a subsequent local-tag lookup/pop supplies local tag origin. Snapshot
reads need an open repository and retained objects; wrappers themselves do not
pin objects against GC.

### Typed remote definitions and lazy selectors

`FilesystemRemote(repository)`, `SshRemote(*, host)`,
`S3Remote(*, bucket, prefix, region)` and `PluginRemote(backend, target)` are
immutable target descriptors exported by `daggerml`. They use the existing
[native canonical target rules](structured.md#remote-target-rules), including recursive reserved-field
rejection and size bounds. Filesystem paths must already be absolute strings:
construction does not resolve paths, test existence, open a target, discover an
adapter or negotiate capabilities. Plugin backends cannot alias a built-in kind.
`descriptor.backend` is a string; `descriptor.target` returns an independent JSON
object. Representations omit target data and runtime options.

`repo.remotes` is a mapping of saved definition names, separate from local
`repo.refs.remotes` tracking observations. Assignment accepts only a typed descriptor
and is create-only, including identical reassignment. Lookup returns an immutable
`Remote` pinned to this Repository wrapper, name, backend and canonical target
bytes. `Remote` and `RemoteRef` are returned handle types, not supported direct
constructors; callers must obtain them through repository lookup/ref selection.
Iteration is sorted; missing lookup raises `NotFoundError`, and `get`,
membership and defaulted `pop` follow that status. `del`/`pop` select and delete in
one native write transaction, prune nothing and reject any tracking row. `pop`
returns the removed pinned handle.

`remote.delete(*, expected_tracking=(), expected_tracking_tags=())` and
`remote.retarget(descriptor, *, expected_tracking=(), expected_tracking_tags=())`
compare the handle's original definition, without refreshing it. Each pruning
argument is an iterable of unique `(name_string, same_repository_Head_or_Commit)`
pairs for its own kind. Names may coincide across kinds. Pruning, exact-definition
delete and optional create share **one** writer; stale/unlisted/malformed tracking,
a stale definition or any later failure preserves the entire batch. Retarget
returns a new pinned handle with empty options, so credentials are never carried
implicitly to a different endpoint; the old handle and its options are unchanged.
Adjacent remote labels are unaffected. Lookup-based deletion uses the definition selected by that call;
handle mutations use the older pinned definition. Missing or changed pinned
definitions raise `ConflictError`. Guards compare values, not generations: identical
delete/recreate (ABA) is indistinguishable, and endpoint identity is not authenticated.

`remote.refs.heads[name]` and `.tags[name]` return immutable `RemoteRef` selectors
with `remote`, `kind` (`"head"`/`"tag"`) and `name`. These namespaces support only
explicit name selection, not enumeration or inferred existence. They perform no
endpoint IO, target open, adapter launch or tracking lookup. Equal names in both
kinds remain distinct. Selectors have no current `id`, `value`, `dag`, authoring or
remote mutation methods. They are not the offline pinned `Commit`s returned by
`repo.refs.remotes[remote_name].heads/.tags`. Descriptor values and pinned handle
identity remain inspectable after close; selection, option cloning and mutations
require the original open Repository and obey native thread/transaction lifetime.

`remote.with_options(**options)` returns another handle with the same definition
pin, never a refreshed endpoint. Allowed keys are `timeout`, `ssh_config`,
`pack_cache`, `piece_budget`, `runtime_options`. Old manifest-cache aliases are
not accepted. Options are in-memory only,
defensively copied on input and on `.options` access, and omitted from repr;
metadata stores only the canonical descriptor. No defaults are materialized.
Each supplied key replaces its previous value; `runtime_options` replaces the
whole object, not a recursive merge. `None` removes an option. Timeout is an exact
int/float, finite and in `(0, 86400]`; piece budget is a nonnegative exact int.
Configuration/cache paths are nonempty NUL-free strings or string-valued PathLike
inputs, without resolution or filesystem access. Runtime options are a strict JSON
object (exact JSON scalar/container types, finite numbers, valid NUL-free Unicode),
encoded within 4096 bytes. They may contain credentials; callers must keep these
external values out of targets, persisted state and diagnostics. Plugin-specific
secret names cannot be inferred by the library. Invalid descriptors/options raise
`InvalidArgumentError`; malformed saved canonical targets raise `IntegrityError`.
Construction, definition lookup and lazy selection create no sync state and do
not perform IO. Synchronization is explicit through the following methods.

### Guarded synchronization porcelain

`Remote.prepare(source, *, state=None, operation_id=None, force=False, **options)` captures a
push and returns `SyncOperation`; `Remote.push` has the same operands and prepares
then explicitly resumes it, returning a same-Repository `Commit`. Source must be
a same-Repository `Head` (pinned name and ID) or a `Commit` with observed local
`tag_name`. Ordinary historical and tracking snapshots have no push name and
reject; names are never inferred from equal IDs. Moving/deleting/recreating the
source ref does not refresh the selected snapshot. Head expectation is solely the
observed same-name local tracking head ID or absence; no manual override exists.
Tags always require remote absence, even for a fresh same-tip operation. Exact
historical typed receipt recovery is the only exception.

Executable (`s3`/plugin) head/tag prepare first negotiates capabilities to choose
repository versus CAS-store payload mode; packed mode requires `get_range`.
This one capabilities-only child makes zero remote metadata/payload HTTP calls,
never writes a pack cache and reserves no remote guard. S3 capabilities perform
local validation/model inspection only. Resume independently uses a second child.
Filesystem/SSH head preparation remains fully offline.

`force` requires an exact boolean and is heads-only. With `force=True`, an
existing local tracking head is the sole exact lease; absent tracking rejects
before capture. It relaxes ancestry only, not structural validation or CAS, and
requires negotiated `force_push` support before capture and again on execution.

`Remote.prepare([head1, head2, tag], ...)` captures one atomic batch and returns a
`SyncOperation`; `Remote.push` accepts the same list/tuple and returns
`{"heads": {name: Commit}, "tags": {name: Commit}}`. Scalar push is unchanged.
Batch `force=True` puts every supplied source under an exact head lease; a tag
rejects. Mixed operations use
`Remote.update(*, push=(), force=(), delete=(), state=None, operation_id=None, **options)`.
Push/force operands are named same-Repository head/tag snapshots as above;
delete operands MUST be typed selectors from that same pinned Remote.
Lists/tuples contain at most 256 unique typed destinations in total; duplicate
kind/name pairs, missing delete/force leases and tag force reject before capture.
All expectations come solely from one local tracking snapshot; no guard override
or remote-tip substitution exists. `atomic_batch` is negotiated before capture.

One batch has one resumable operation/receipt. Only after clean confirmed ACK does
the shared native-driver host interpreter invoke the native atomic
definition/tracking plan in one local writer to check the original definition
and **all** non-delete tracking guards, advancing those refs
together or none. Delete descriptors preserve their
local tracking observations, including delete-only batches; the definition is
still checked. Return maps omit deleted refs. A stale final tracking guard leaves
every earlier tracking advance rolled back while `remote_acknowledged` remains
true. Remote atomicity does not make remote publication and local tracking one
distributed transaction. See [atomic transport](incremental-sync.md#atomic-typed-batches).

`repo.receipts` and `origin.receipts` expose copied `.list()` / `.inspect(id)`
records, `.prune(id, expected=token)` and `.prune_older_than(duration)` (strict
positive `<N>s|m|h|d`, inclusive wall-clock age cutoff). Inspection includes
`created_at` and, for scalar receipts, `force`; batch summaries instead include
count and descriptor/stream digests. Exact tokens include the timestamp, retry intent does
not. Pruning relinquishes historical acknowledgement, never cancels a push.
Remote administration uses the pinned definition and configured endpoint options.
See [receipt expiry](incremental-sync.md#guarded-force-push-and-receipt-expiry).

`RemoteRef.fetch(commit=None, *, state=None, operation_id=None, **options)` returns
a pinned tracking `Commit`. `commit` is `None` to observe the current typed tip,
exact 16-byte ID, or a same-Repository `Head`/`Commit` snapshot. The named typed
source must still match that selected ID. Only the matching tracking kind/name
changes, never local heads/tags. The final native receive compares the original
canonical remote definition and original tracking guard in the same writer as
complete closure import and tracking publication. Missing/retargeted definitions,
stale tracking and native errors leave the entire receive unchanged.

`Remote.fetch(*, state=None, operation_id=None, **options)` enumerates all heads
and tags once and selects that exact typed set, bounded to 256 refs, for one
atomic tracking receive. It returns `{"heads": {name: Commit}, "tags": {name: Commit}}`.
The original definition and **all** tracking expectations are compared in the
same writer as shared object import/publication, only after clean source close.
Selection, closure, definition or any tracking conflict leaves the entire receive
unchanged. Empty fetch still checks the definition. This is not a cross-endpoint
network transaction: selection can reject if the inventory moves before capture.
`repo.remotes.fetch(**options)` remains sequential **between remotes**, returning
`{remote_name: result}`; a later remote failure preserves earlier remote results
and exposes `remote_name`. An atomic batch error does not identify an arbitrarily
chosen `remote_ref`; `operation` exists only after its sealed checkpoint.
Missing remote refs do not prune tracking and no fetched ref is adopted locally.
Fresh CAS selection obtains the complete selected closures and constructs their
union before the saved FETCH phase can reuse local native records. Its full-body
reads are separate from missing-piece transfer; see
[native selection and fetch ordering](sync.md#ordering-and-publication).

`Remote.pull(head, *, ff_only=True, strict=False, state=None, operation_id=None, **options)`
requires a same-Repository local `Head`; `ff_only` and `strict` require exact
`bool`s, validated before fetching. It fetches the same-name remote head to
tracking, then forwards both flags to [Head.merge](#guarded-local-merge) with
that exact snapshot. Fast-forward-only remains the default. With
`ff_only=False`, divergence uses the default `-X ours` policy unless
`strict=True` is supplied. A stale local head or merge rejection leaves fetched
tracking intact and the local Head unchanged. `del remote.refs.heads[name]` and
`del remote.refs.tags[name]` require an existing same-kind local tracking snapshot
as the sole remote expected-ID guard. Names and kinds are never inferred from an
equal ID. Both check the pinned named remote definition before endpoint IO;
a missing or retargeted definition rejects without contacting its replacement.
Deletion preserves all local heads, tags and tracking observations, other remote
refs of both kinds, historical receipts, immutable objects and staging. Missing
`tag_delete` support on SSH/repository adapters rejects before mutation. The
[remote deletion contract](incremental-sync.md#guarded-remote-tag-deletion) owns
exact-ID status, original-ETag and ambiguous-outcome rules. There is no force,
automatic retry or guard override.

New synchronization and attachment reject an already changed local repository
path identity before using its borrowed handle. Stable, trusted path entries remain
a precondition, not protection against hostile replacement during IO. A weak live
Repository registry defensively rejects second wrapper opens and already-open
filesystem targets, including physical aliases; it neither owns/rebinds handles nor
discovers raw `core.repo_open` consumers. Raw-core callers retain the explicit
one-physical-repository restriction.

Remote actions and bound resume first check the original definition pin in a short
local transaction and always use the original target. Metadata-only unbound lookup
uses the sealed original target without accessing a local definition or source. This is not an IO reservation:
in-flight original IO can finish after a retarget/delete. Confirmed push ACK is
recorded separately from a later local failure. Only after clean acknowledged
completion does the native driver's `LOCAL_READY` action authorize one local
writer comparing the original definition and every non-delete tracking
expectation through `txn_remote_apply_expected`. The interpreter sends
`INTEGRATED` only after successful commit; porcelain does not independently
mark attempts, acknowledge publication, complete operations, or run a second
local writer. Repository and CAS endpoints use the same driver; CAS staging and
original-ETag publication remain native services, not a Python CAS planner.
Unknown/paused/failed source or transport never advance tracking. A failed local
CAS is not suppressed even if a rival selected the same pushed ID. No local
transaction spans network, process IO or user Python. Value ABA remains invisible.

The original Repository stays open: capture, local materialization and receiving
import borrow its live native handle without reopening or closing it. Filesystem
self-sync, including physical `data.mdb` aliases, rejects before capture/endpoint
open; it is an explicit limit, not implicit handle substitution. The native
one-handle/one-active-transaction and thread restrictions still apply.

Call options are exactly the five keys accepted by `with_options`; supplied call
values replace in-memory values, `runtime_options` replaces the whole object, and
`None` clears an inherited option. Defaults are applied only afterward (timeout
120 seconds, no budget/cache/config, empty runtime object). Options are defensively
copied, external to all sealed state and omitted from repr/diagnostics.

### SyncOperation state and recovery

Every stateful single-ref or batch path has a public unique `operation_id`: an explicit
native-name string or an auto-generated UUID, including fetch (whose ID is not a
remote receipt). `operation.state_path` exposes the state directory.
`SyncOperation.load(state, *, repository=None, **options)` validates the single
[native saved-operation v1 intent and seal](operation.md) **offline**, without
opening a repository/endpoint, requiring captured payload or persisting options.
Its `local` member binds the exact original named definition, typed selection,
original tracking expectations, local repository physical identity and state
ownership. There are no separate porcelain files or scalar/batch envelope
versions; the intent is not a credential store or new LMDB entity.

`operation.lookup(**options)` returns the historical 16-byte push ID for a scalar
operation, or kind/name-to-ID maps for an explicitly prepared batch, after exact
receipt lookup and clean close. Lookup needs no local/source repository or
payload, never publishes tracking and does not infer failure from `not_found`.
Because saved identity has no presentation flag, `SyncOperation.load` selects
scalar presentation for one non-delete update and maps for multiple updates or
deletion, even if the one-row state originally came from a batch call. The same
rule selects `Commit` versus maps of `Commit` for loaded `resume`.
`operation.resume(*, repository=None, **options)` requires its still-open original
Repository or explicit attachment of a newly opened Repository for the same
saved platform-tagged native opened-handle identity. Ordinary repository aliases
resolve through the repository attachment before native identity comparison;
saved-state paths themselves reject symlinks/reparse points. A different
canonical repository path is not silently rebound,
even if its data file is hardlinked. It never silently replaces/reopens the user's handle. A loaded
operation can be inspected/loaded offline before binding; attachment verifies local
identity and the original definition, never a current replacement target. Explicit
resume reuses the original sealed target/kind/name/ID/operation ID/guard; no automatic
unknown-outcome resubmission, ID regeneration, new selection or guard refresh occurs.
A repeat after an earlier successful local publication may conflict with its
original guard; no idempotent guard widening or rollback of newer tracking occurs.

Default state is an owned temporary directory. Private host adapters resolve only
newly created system-temporary roots before passing their descendants to native
no-follow services; they do not resolve caller-owned state, staging or input paths.
Definite complete success or proven
never-attempted pre-external failure removes only that owned directory. A durable
intent-bound attempt/unknown marker precedes the first possible remote
publication write, not capability checks, transfer or a budget pause. For fetch,
the local attempt/unknown marker is written only after clean source close,
immediately before the receiving native mutation. An independent ACK marker
follows clean push acknowledgement and precedes local publication; only the
native driver's post-commit `INTEGRATED` event records completion. Offline load
validates/restores both markers. Later failed prechecks cannot discard an earlier
attempt's unknown/paused state. Lookup itself remains state-read-only. Unknown/paused outcomes
and any post-ACK local failure retain recovery state. Ownership survives load at
the original temporary directory: `local.owned_directory` binds canonical path
and the native platform-tagged directory identity, or is null for explicit state.
The native-private `identity.json` independently binds every checkpoint to its
original directory, including caller-owned state; the seal binds its intent. Copied, moved,
replaced or incomplete state rejects untouched rather than rebinding or falling
back to a fresh operation. Cleanup requires the exact path and physical directory
identity; explicit caller-owned `state=` is never silently deleted. Errors expose
`error.operation`; confirmed remote ACK remains separately observable as
`operation.remote_acknowledged` even if later local publication fails. Such a
local failure retains its own error type/status and is not relabeled unknown,
rolled back remotely, or reported as discarded recovery state.

### Caller-state inspection and cleanup

`dml.inspect_state(path)` performs offline no-follow inspection of one saved state
or a parent containing saved-state directories. It returns frozen `StateReport`
with `profile`, absolute `path`, immutable `entries`, exact scan `token`, and
`cleanup_allowed`. Each entry exposes `path`, `classification`, optional `action`,
operation `profile`, `operation_id`, and immutable path/reason `issues`. Unknown files
and directories are opaque; links, reparse points, hardlinks, malformed data,
invalid intents, seals or lifecycle markers are `corrupt_or_foreign`. Unified
typed operation intents and canonical DMLM v1 data are validated. Any foreign or
corrupt entry blocks the **entire** cleanup and suppresses the token.

The installed native administration service owns the exact
[classification rules](admin.md#caller-state-classification), using the public
saved-operation codec and classifier plus mandatory `identity.json` attachment.
Python converts copied reports to dataclasses; it has no traversal, token-minting
or deletion policy. Remote ACK awaiting local integration is reported as paused.

A durable unknown marker precedes final publication/import. Crashes do not imply
failure. A prior unknown remains unknown on a later failed precheck; only explicit
successful retry resolves it. Inspection/cleanup MUST NOT contact an endpoint,
perform receipt lookup, retry publication, or modify LMDB, remote data or receipts.

`dml.cleanup_state(path, *, expected=token, include_unresolved=False)` reinspects
and requires the exact path/identity/full-content token. By default every entry
must be `completed` or `pre_mutation_failed`; `paused`/`outcome_unknown` require the
explicit boolean acknowledgement `include_unresolved=True`. This deliberately
relinquishes recovery evidence, **not** cancellation or proof of remote failure.
`operation.discard(*, allow_unresolved=False)` validates its sealed operation and
uses the same guarded cleanup, including for caller-owned state. Cleanup returns
`StateReport` with `removed_states`, `removed_files`, and `removed_bytes`; successful
single-state cleanup removes that directory, parent cleanup leaves the empty parent.

The operator MUST stop all state users and keep entries stable during cleanup.
This is not a lock or hostile-filesystem security boundary. No recursive deletion
of unknown entries is allowed. An OS failure may leave a subset; the old token
MUST NOT be retried. Reinspect first. If partial deletion destroyed envelope evidence,
inspection classifies it corrupt and automatic cleanup remains blocked; manual
operator investigation is required. Native errors retain the primary diagnostic,
secondary cleanup diagnostics, `cleanup_result` with exact confirmed counts
and `reinspection_required`, and `cleanup_paths` identifying the confirmed removed
file/directory paths from the copied native plan. No migration of old pre-1.0 state is provided.

The direct binding exposes `core.admin_inspect(path, kind)` returning copied
canonical report bytes and `core.admin_cleanup(path, kind, expected, quiescent,
include_unresolved)` returning `(original_report_bytes, removal_bytes)`.
`kind` is `core.ADMIN_STAGING` or `core.ADMIN_CALLER_STATE`; acknowledgements are
strict booleans. Private removal bytes encode four little-endian unsigned 64-bit
counts (states, files, directories, bytes) and one boolean. Return storage and a
fallback error carrying the exact native diagnostic and copied deletion plan are
allocated before mutation; partial native failures retain removal bytes and
canonical `cleanup_plan` bytes on `core.Error`. Counts select exact leading
prefixes of its file/directory arrays.
The porcelain only projects these into immutable results or error attributes.

### Tag snapshot origin

`Commit.tag_name` is read-only: the observed local tag name (`str`) for
`repo.refs.tags[name]` and `repo.refs.tags.pop(name)`, otherwise `None`. It is
copied from the selected name, never reverse-inferred from the commit ID. Several
tags can target the same commit; each returned wrapper retains its own origin
even though those snapshots compare equal and have equal hashes. Do not deduplicate
wrappers by commit equality when retaining selected tag names.

Origin is observational metadata, not a live ref, object pin or authoring
capability. Deleting/recreating the tag, advancing a source Head or closing the
repository does not change a previously returned ID/name. Reads still require
an open repository and objects still present; detached snapshots can become
unreadable after GC. Ordinary `Commit(repo, id)`, Head snapshots and parent
wrappers have `tag_name=None`. Branching or fast-forwarding a Head from a tag
produces an ordinary Head snapshot without inheriting its origin. This explicit
identity supplies tag push selection; remote tracking never inherits local-tag
origin.

### Literal DAG authoring

`dag = head.dag(name)` constructs an immediately active, single-use `DagBuilder`
mapping over named bindings; `with head.dag(name) as dag:` is optional. Construction
captures `base = head.commit` through the native captured-authoring service,
creates a unique chronological/random ASCII `dag.index_name` (read-only), and
atomically creates its initial `refs/index/<index_name>` WIP Commit. Both capture
and start check the original head expectation; a stale Head cannot start a new
builder. No native transaction spans user Python.
Names use the native name profile.

#### Write-through snapshots

- `dag.put(value)` and `dag[name] = value` validate/freeze input, then persist
  datums and complete nodes in one short write transaction.
  Every returned Node immediately has a native 16-byte ID. Direct Node input
  preserves the Python object and exact literal ID, or writes a `NODE_SUBDAG`
  edge to its complete selected DAG boundary. Inputs must belong to the same
  `Repository`; already-persisted nodes from other active or aborted builders
  are reusable while still retained. WIP-root Nodes are rejected.
- Each ordinary write compares the head with the original captured base and the
  index ref with the builder's last WIP ID, then updates the index atomically with
  the objects. A deleted/moved head or index raises `ConflictError` without
  changing the builder's bindings or durable snapshot. Guards are never refreshed
  or retried. This does not change the separate stale-exit error-retention path
  below, which deliberately guards only its index. Reassignment
  replaces only the current binding; iteration yields sorted binding names.
- Every WIP Commit, including the initial snapshot and a retained stale-exit
  error snapshot, has exactly one parent, `base.id`, never an earlier WIP Commit.
  Its Tree is the full captured base Tree with only `name` added or replaced by
  `wip_dag`; every other entry keeps its exact DAG ID. Later head changes do not
  enter these snapshots. `wip_dag` exposes exactly the current user bindings,
  without copying bindings from a replaced DAG; no user name is reserved.
  Its root is a `NODE_SUBDAG` edge to an ordinary porcelain envelope DAG with
  `role = "dml-porcelain-wip-v1"`, `value` equal to that envelope's root (a NULL literal
  normally, `NODE_ERROR` after a retained stale exit), and contiguous `pin.i`
  bindings. Those internal pins retain all nodes written by this builder,
  including anonymous values and overwritten bindings. The envelope is an
  application convention, not a new native record type.
- `wip = repo.refs.index[dag.index_name]` is a live lookup, returning a pinned
  snapshot. `wip[other_name]` exposes unchanged sibling entries through the
  ordinary Node API, with its usual unfinished/failed-root guards.
  `wip[name].dag` exposes completed bindings normally. On its unfinished root,
  `.value`, `.error`, indexing, iteration, length, `keys()`, `items()` and builder
  adoption raise `InvalidStateError` ("DAG is still in progress"). A
  completed binding can be read or reused independently. Native plumbing can
  inspect the private envelope, including an error retained after a stale exit.
- GC retains the latest indexed snapshot, all pins and base history, both during
  the run and after a hard crash. Superseded WIP wrappers are collectible because
  snapshots are flat. A crash leaves the index ref durable until explicit
  `del repo.refs.index[run_id]` or `pop`. Node wrappers alone are not GC roots.

#### Terminal operations

- `dag.commit(result)` rejects a root resolving to `NODE_ERROR` with
  `DagExecutionError`; a literal `Error` datum remains a successful result.
- `dag.fail(error)` accepts `BaseException`, exact `Error`, or exact `str`.
  Exceptions use `Error.from_exception`; a string becomes
  `Error("builtins.RuntimeError", message)`. It publishes a `NODE_ERROR` root.
- Both operations atomically compare the head to `base.id` and the index to its
  expected WIP ID, write the final DAG with only current bindings and the chosen
  root (no WIP envelope), preserve other entries in the full base Tree, create a
  one-parent child Commit on `base.id`, advance the head and delete the index.
  Only successful storage commit advances the Head handle and seals the builder. Ordinary failures roll back all writes
  and leave it active for retry or abort. A moved/deleted head raises
  `ConflictError`, including another operation on the same Head handle.
- `dag.abort()` expected-deletes only its index ref and seals the builder; it
  neither requires a current head nor changes it. Stored nodes remain readable
  until GC sweeps them. Sealing does not invalidate persisted Node views.

#### Context exit

- Entering a sealed or previously entered builder raises `InvalidStateError`.
  Exit always restores the active-builder context.
- An unsealed builder exits on any uncaught `BaseException`, including
  `KeyboardInterrupt` and `SystemExit`, by calling `fail(exc)` and allowing the
  original exception to propagate.
- Clean unsealed exit calls `fail(InvalidStateError(...))`, then raises that
  `InvalidStateError` instead of silently aborting. Use `abort()` for an explicit
  discard.
- If automatic error publication fails, exit seals the builder, retains the
  durable index and propagates the publication failure with the original error
  in its Python exception context. On stale-head `ConflictError`, it attempts a
  separate expected-index update retaining the error in the WIP envelope if
  storage remains writable. It never recreates an externally deleted index or
  overwrites a moved one. Other storage failures leave the last completed WIP.
- Once sealed by `commit`, `fail` or `abort`, later exceptions cause no exit
  write. Reentry, mapping access and terminal/mutation calls after sealing raise
  `InvalidStateError`.

`del head[name]` writes a one-parent child Commit omitting only that Tree entry,
with the same head comparison. A missing entry raises `NotFoundError` without
publishing. The Head advances only after success.

Collections containing Nodes preserve their exact native member edges as
[ordinary sub-DAGs](#collection-and-projection-provenance), rather than flattening
`.value`. The installed native modules remain separately available.

### Guarded local merge

The porcelain and CLI [`merge`/`pull`](cli.md#guarded-merge-and-pull) share the
native [`merge.h`](../../include/dml/merge.h) plan/apply service. Python only
converts options, owned results and errors; it has no ancestry or Tree policy.

`head.merge(other, *, ff_only=False, strict=False)` accepts only a `Head` or
`Commit` from the identical `Repository` wrapper; `ff_only` and `strict` require
exact `bool`s. The destination `head` is **ours** (parent 0), and `other` is
**theirs** (parent 1). Both inputs are pinned snapshots. Moving or deleting the source Head's ref does not refresh
its selected Commit or prevent its use while the objects still exist.

The [native merge contract](merge.md) owns guard ordering, ancestry/LCA
validation, exact default `-X ours` and strict policies, publication, resource
ceilings and native error categories. Both flags are forwarded unchanged.
Every porcelain path, including a no-op, analyzes and applies once in one native
write transaction, without retrying. Only successful transaction commit advances
the destination Head; every exception aborts writes and leaves that pinned handle
unchanged. No-op retains the current Commit wrapper; other successes create an
untagged Commit wrapper. The source wrapper never advances.

The porcelain maps stale guards to `ConflictError`, rejected fast-forward/strict
policy to `MergeConflictError`, and damaged history to `IntegrityError`, retaining
native cause/status, code and detail. Explicit traversal/output ceilings map to
`InvalidArgumentError` (`status: invalid_bounds`), not `IntegrityError`; ordinary
storage/resource failures retain their typed errors.

The direct binding exposes `core.merge_plan(tx, kind, name, expected, theirs,
ff_only, strict)`, `core.merge_plan_info(plan)`, `core.merge_apply(writer, plan)`
and idempotent `core.merge_plan_close(plan)`. Analysis accepts a read snapshot
or unpoisoned writer, requires a present HEAD/INDEX guard, and retains neither
transaction nor repository. Plans are thread-affine at the Python boundary and
can outlive their creating snapshot/repository. Info/apply return copied dicts
with `outcome`, `old`, `new`, ordered `parents` and sorted `bases`; base IDs are
empty for no-op/fast-forward. The binding prepares Python result allocations
from fixed plan metadata before calling native apply; an allocation failure
therefore cannot leave an unreported mutation that a caller might commit.
This preparation copies metadata only, not repository observations. Apply never
commits or retries. Its successful result is provisional until caller commit;
native apply failure poisons the writer. Service errors carry their separate
service code, exact `cause`,
`stage` and secondary cleanup diagnostics. The porcelain maps `conflict` to
`ConflictError` and `unsupported_profile` at `merge.policy` to `MergeConflictError`.

### Exact literal datum input

Input uses exact Python types, with no subclass or numeric coercion:

| Python input | Native datum | Decoded Python value |
| --- | --- | --- |
| `None` | NULL | `None` |
| `bool` | BOOL | `bool` |
| signed 64-bit `int` | I64 | `int` |
| `float` | F64 | `float` |
| `bytes` | BYTES | `bytes` |
| `str` | STRING | NFC-normalized `str` |
| frozen standalone `Uri(text)` | URI | `Uri` |
| frozen standalone `Error(type, message, traceback="", cause=None, context=None)` | ERROR | `Error` |
| `list`, `tuple` | LIST | fresh `list` |
| `set`, `frozenset`, `Set(items)` | SET | fresh `set` |
| `Multiset(items)` | MULTISET | fresh `Multiset` with canonical member order and repetitions |
| `dict`, `Map(pairs)` | MAP | fresh `dict` |

Scalar canonicalization uses the native encoder: negative zero becomes positive
zero, all NaNs share one encoding, and strings normalize to NFC. URI construction
canonicalizes through `core.uri_canonicalize`; a Uri is distinct from a string.
Invalid UTF-8 text, integer overflow, unsupported types and cyclic collections
raise `InvalidArgumentError` before any storage write. Deep conversion is
iterative. Canonical duplicate SET members/MAP keys also reject immediately,
including NFC-equivalent strings, canonical NaNs and equivalent nested unordered
collections. Python equality across distinct datum kinds is not a canonical
duplicate (for example BOOL `True`, I64 `1` and F64 `1.0`). Node members/keys
participate by canonical datum identity, not wrapper identity; two distinct Nodes
with the same datum are duplicate SET members/MAP keys.

`Map(pairs)` snapshots an iterable of two-item pairs; `Set(items)` snapshots an
iterable of members. These frozen wrappers allow unhashable or Python-colliding
keys/members; their nested input values are frozen when put/assigned, not at
wrapper construction. They do not change native ordering or IDs. Such data can
be authored even when its `.value` projection refuses a lossy Python container.

`Multiset(items)` snapshots an iterable into a frozen, unhashable wrapper. Its
`.items` tuple, iteration and length retain every occurrence, including unhashable
members and Python-equal distinct types. Nested inputs are frozen at authoring,
not wrapper construction. Equality compares canonical native datum identity,
independent of input order and preserving typed multiplicities. Mixed and nested
Node operands resolve their stored datums read-only, including failed Nodes as
ERROR data; equality neither authors Nodes nor collapses Python-equal types.
Missing or closed Node references raise the normal lookup/lifetime errors. Decoding always
returns a fresh `Multiset`, never a Python set or frequency map; normal nested
SET/MAP decoding restrictions still apply.

`Error` is distinct from a dict and has exact string `type`, `message` and
`traceback` fields; `cause` and `context` accept only exact `Error` or `None`.
There is no coercion. The [native Error contract](author.md#canonical-porcelain-error)
owns payload construction and canonical/noncanonical classification; Python does
not repeat its field-map schema. Equality and hashing use canonical
native datum structure, including NFC normalization; Error values participate in
canonical SET/MAP duplicate checks. `.payload` returns a fresh decoded payload.

`Error.from_exception(exc)` accepts a `BaseException`, records its qualified
`module.qualname`, `str(exc)` and formatted traceback, and copies explicit causes
and unsuppressed contexts distinct from the cause. Tracebacks describe each
exception separately; nested Error fields carry chaining. Cycle back edges are
omitted, and deep chains are traversed iteratively.

An ERROR authored through native plumbing can wrap any datum. If its payload is
not exactly the canonical field map, decoding preserves the raw payload and
exposes `type=None`, `message=None`, `traceback=""`, `cause=None`, `context=None`.
Unrepresentable raw SET/MAP payloads use lossless `Set`/`Map` wrappers; republishing
preserves their datum identity. Errors with unhashable raw payloads, including
nested ones, cannot project to Python SET members or MAP keys: the containing
`.value` raises `ValueError`, while Node traversal remains lossless.

### Read-only graph values

`head[name]` and `commit[name]` return a value-bearing `Node` representing the
complete native DAG selected by that Tree entry. `node.value` follows nested
sub-DAG roots to their literal or error datum. `node.error` returns the decoded
`Error` for a resolved `NODE_ERROR`, otherwise `None`, including a literal ERROR
datum. On `NODE_ERROR`, `.value`, indexing, length, iteration, `keys()` and
`items()` raise `DagExecutionError` carrying that Error. `node.dag` is the selected
native `Dag` for a user sub-DAG node, or `None` for a
literal, direct error or recognized porcelain collection/projection node. A Tree-selected Node
always retains its whole selected DAG boundary, even if its shape matches an
operation profile. `Dag` is a read-only `Mapping[str, Node]` over canonical named
bindings; `Dag.value` does not exist. Nodes compare and hash by Python object identity,
never by raw value. Inspection (`.value`, `.error`, `.dag`, `len`, and named DAG
binding lookup) does not write objects or pin them against native GC. For example,
`x.value[0]` indexes a decoded Python list without authoring a DML projection.

A Node retains only its repository and stored identity (and the selected DAG
identity for a Tree boundary), not a Python expression graph, datum, provenance,
plan or predicted identity. Every dereference looks up the stored object again.
If GC collects a detached Node, dereferencing it raises `NotFoundError` even when
its result datum or original container survives. The handle never reconstructs
the missing Node or serves a cached value.

Native NULL, BOOL, I64, F64, BYTES and STRING decode to `None`, `bool`, `int`,
`float`, `bytes` and `str`. URI decodes to frozen standalone `Uri(text)`, not a
`str` subclass; constructing this value type canonicalizes via
`core.uri_canonicalize`. ERROR decodes to standalone `Error`, not a dict.
LIST, SET and MAP decode to fresh `list`, `set` and
`dict` containers; MULTISET decodes to a fresh `Multiset`. A SET/MAP projection raises `ValueError` for unhashable
members/keys or cardinality loss from Python equality (for example native
`True`, `1` and `1.0`). Datum and nested root reads are iterative and detect
cycles within the [native profile resource bounds](profile.md#integrity-errors-and-bounds).
Reads after repository close raise `InvalidStateError`; a missing initial object
raises `NotFoundError`, while a missing required dependency raises `IntegrityError`.

### Intrinsic collection calls

A Node whose resolved datum is one of these exact `Uri` values is callable.
Calls accept positional arguments only; the URI prefix in this table is
`dml://builtin/`.

| URI suffix | Operands | Result |
| --- | --- | --- |
| `list` | Zero or more members | LIST expression in argument order |
| `set` | Zero or more members | SET expression with canonical duplicate rejection |
| `multiset` | Zero or more members | Unordered MULTISET expression retaining every occurrence |
| `map` | Zero or more key/value pairs | MAP expression with canonical duplicate-key rejection |
| `list/get` | LIST container, I64 index | Selected element projection; negative indices accepted |
| `set/get` | SET container, member key | Exact member projection |
| `map/get` | MAP container, key | Mapped value projection |
| `map/key` | MAP container, key | Stored key projection, not the supplied selector's association |
| `map/empty` | None | Empty MAP expression, identical to a zero-argument `map` call |
| `map/insert` | MAP container, new key, item | New MAP expression; input unchanged, existing key rejects |

Each `map` pair is an exact two-item Python list/tuple or an eligible two-item
LIST Node. Pair Nodes contribute projections retaining their complete source
boundary. `Map(pairs)`, `Set(items)` and `Multiset(items)` remain literal input
wrappers, not callable factories. Raw operands and same-Repository Node operands may be mixed
at any depth. Canonical identity, not Python equality or hashability, governs
SET members and MAP keys; unhashable and Python-equal distinct keys remain
available through lossless Node traversal.

Informative example:

```python
with head.dag("example") as dag:
    listfy = dag.put(Uri("dml://builtin/list"))
    mapfy = dag.put(Uri("dml://builtin/map"))
    insert = dag.put(Uri("dml://builtin/map/insert"))
    n = dag.put(1)
    expression = insert(mapfy(("items", listfy(n, 2, 3))), "count", 3)
    assert expression.value == {"items": [1, 2, 3], "count": 3}
    dag.commit(expression)
```

The URI is ordinary stored data: the callable Node may be recovered from a DAG
binding, a collection projection or a reopened repository. Dispatch matches the
exact canonical URI datum, not STRING/BYTES text, a URI prefix or a dynamic
function registry. Other Nodes raise `TypeError` on calls; failed Nodes retain
their normal `DagExecutionError`. Wrong arity, malformed pairs, wrong container
kinds and non-I64 LIST selectors raise `TypeError`. Out-of-range LIST indices
raise `IndexError`; missing SET members/MAP keys raise `NotFoundError`.
Canonical duplicate members/keys, including insertion of an existing key, raise
`InvalidArgumentError` before writes. There is no overwrite or deduplication.

A call snapshots raw arguments using the same exact literal conversion and
Node provenance rules as `dag.put`. It synchronously stores or reuses the fully
realized expression before returning a Node with its real native ID, including
for zero arguments or only raw arguments. Calls require a writable Repository;
read-only repositories reject without deferred execution or a fallback.

An entered, active same-Repository builder appends the result through its guarded
WIP transaction, retaining it in the index. The top entered context controls this
choice; a suspended outer builder is not used. Without such a builder, a call
allocates immediately in one transaction but creates no retention root or ref.
A Python handle is not a GC root. Temporary conversion buffers and native plans
are scoped to this one operation and are discarded after it. Subsequent `put`,
assignment or `commit` reuses the stored Node rather than promoting a Python
expression. Construction and selection use the ordinary
[collection/projection profiles](#collection-and-projection-provenance), even for
empty or raw-only calls. `listfy(n, 2, 3)` has the same native Node ID and member
edges as `dag.put([n, 2, 3])`; SET/MAP constructors and selectors likewise use
their existing profile identities. `multiset(a, b)` and
`dag.put(Multiset([a, b]))` share expression identity when a Node operand is
present. Native MULTISET datum and expression identities follow the independent
[datum/source ordering rules](profile.md#exact-v1-roles). The callable URI is not an additional edge.

Insertion uses the exact
[native map-insert profile](profile.md#exact-v1-roles), retaining the complete
input container, key and item associations. Existing pair projections follow
the original container; the inserted pair follows the supplied key/item Nodes.
Even an empty input MAP retains its whole source DAG. Failed key/item Nodes embed
ERROR data while projections preserve their failure; a failed container rejects.
This is distinct from flattening the result into a new MAP collection profile.

MULTISET adds a native datum kind, not a record type, storage schema or persisted
execution registry. Pure literal collection `dag.put`/assignment inputs remain
`NODE_LITERAL` constants, not intrinsic expressions. These calls do not invoke
`Recorder`, native builtin evaluation, Python callbacks or implementation
closures; their existing APIs and stricter builtin argument profiles are unchanged.

### Collection and projection provenance

Node traversal is lossless even when `.value` raises:

- `node[index]` selects a LIST element by exact `int` or same-Repository I64
  Node; negative indices follow Python indexing. BOOL, slices and non-I64 Nodes
  reject. MAP lookup accepts a literal or eligible Node key and compares canonical
  datum identity, including unhashable or Python-equal distinct keys.
- `iter(node)` yields element Nodes for LIST/SET/MULTISET and key Nodes for MAP;
  `node.keys()` yields MAP keys, and `node.items()` yields `(key Node, value Node)`
  pairs. LIST order is preserved; SET/MAP traversal follows native member/key
  ID order, including literal and mixed collections. Repository reopen does not
  change this order.
  Native packed membership determines wrapper order without reordering or
  rebinding the operation's original source edges. `len(node)` counts native
  members, never a decoded Python projection.
- Every traversal projection stores or reuses its complete source/selector
  provenance before returning. `node[index]` uses one short writer. Unpacking
  (`[*node]`), iteration, `keys()` and `items()` eagerly author their projections
  as one native batch, not one write transaction per member. Empty traversal
  authors no objects, but still requires a writable Repository.
- Allocation and retention follow the same active-builder rules as calls.
  Outside a builder, keeping the original container reachable does not retain
  its projections: each projection points to its container, not the reverse.
  Persisted same-Repository sources and selectors may be reused across builders;
  foreign Repository Nodes reject.

The private projection path uses native provenance metadata for the exact source
association and terminal node kind. Batch traversal resolves all members in one
checked native closure, then validates the authored forest with shared
operation-local native indices. These buffers are not Python cross-operation
caches, retention roots or lifetime proofs. The authoring writer rechecks stored
sources, so GC between read/planning and writing cannot publish broken edges.

Pure literal `put`/assignment inputs, including literal-only collections, use
`NODE_LITERAL`; explicit [intrinsic collection calls](#intrinsic-collection-calls)
remain expressions even without Node arguments. Every collection containing a
Node at any depth uses ordinary `NODE_SUBDAG`
records where needed to retain each immediate member Node (including nested
collection operations). There is no sixteen-member cap. The operation DAG root
is a literal Node for the exact result datum. A projection selecting a failed
member instead has a `NODE_ERROR` root; projecting a literal Error remains a
successful literal. Named binding `value` is that same root and `role` is a
literal STRING Node. The [native profile contract](profile.md#exact-v1-roles)
owns the exact v1 role strings, binding sets and value-consistency rules.

MULTISET iteration produces one projection per occurrence, using the private
[native occurrence selector](profile.md#exact-v1-roles). There is no public
MULTISET indexing, negative indexing, value lookup or `multiset/get` intrinsic.
Tied values preserve their exact stored source Node: canonical occurrence order
uses datum ID first and full source Node ID second, with repetitions. There is
no speculative identity preview or Python occurrence cache. Literal-only
MULTISET members have no source association.

SET member projection uses a member key, not a storage-order ordinal. All member,
source and selector bindings are real native edges; Tree-selected sources retain
all original bindings. Thus a destination can retain a source DAG after the source
branch is deleted, without adding that source commit as a history parent.
Native GC/integrity need no porcelain-specific storage behavior.

Failed Nodes may be assigned or put directly without value access. In a mixed
collection, their ERROR datum is embedded as data, while the exact member edge
retains the failed sub-DAG and its bindings. Thus `[ok_node, failed_node]` decodes
to `[ok_value, Error(...)]`, but projecting the failed member returns a Node whose
value access raises `DagExecutionError`. This also applies to SET/MULTISET members and MAP
keys/items, including nested projections. `node.dag` still
exposes failed user sub-DAGs for inspection.

Recognition hides `.dag` only for complete, value-consistent
[native profiles](profile.md#exact-v1-roles). Near matches remain ordinary user
DAGs; structural damage still propagates. The private Python adapters delegate
persisted recognition, root/operation lookup, datum closure reads and source
provenance to the native service. Host freezing and wrapper assembly remain
Python responsibilities. Frozen host selectors and authored values use native
indexed datum plans for recursive encoding, canonical duplicate checks and Error
schema handling. Inspection is read-only; provenance-recording selection is
immediate authoring. Collection,
projection, map-key and WIP envelopes are constructed by the native author service,
not by a second Python profile schema. Native immutable captures and staged-node
plans own base guards, dependency writes, pin retention, WIP append and explicit
[terminal persistence operations](author.md#finalization-promotion-abort-and-failure-retention).
Python freezes host values and topology, selects finalization/promotion, abort or
explicit failure retention, opens/commits the short caller writer, and adopts
returned captures and real stored wrapper IDs only after commit. Context and exception plumbing
remain Python-owned; publication and retention records do not.

### Direct native author binding

`core.author_plan(rows, root)` accepts an exact tuple of frozen operand tuples and
returns a thread-affine, owning native plan capsule. Row tags are
`AUTHOR_SCALAR` (packed scalar bytes), `AUTHOR_ID` (16-byte datum ID),
`AUTHOR_LIST`/`AUTHOR_SET`/`AUTHOR_MULTISET`/`AUTHOR_MAP` (tuple of child indices),
`AUTHOR_RAW_ERROR` (one child index), and `AUTHOR_ERROR` (UTF-8 diagnostic bytes
for type/message/traceback and optional cause/context indices, with `None` for
absence). MAP operands alternate key/value. Indices are exact nonnegative ints.
`core.author_plan_info(plan)` returns `(inputs, graph)`, each a tuple of copied
`(id, packed)` rows; inputs follow operand order, graph is native-deduplicated and
dependency-first. External-only input IDs have empty packed bytes.
`core.author_plan_write(writer, plan)` returns the copied root ID and never
commits. All Python result allocations precede native mutation.

`core.author_roles()` returns native role names in enum order.
`core.author_source_names(role, count)` returns copied native source labels.
`core.author_profile(writer, role, node_kind, datum_id, sources)` accepts an exact
source-ID tuple and returns copied `node_id`/`dag_id` entries. Its result storage
is allocated before mutation. `core.author_error(graph, error_id)` returns
`None` for a valid noncanonical payload, or `(type, message, traceback, cause,
context)` with owned UTF-8 diagnostic bytes and optional copied IDs. The graph
is an exact tuple of `(id, packed)` rows. Plans retain no repository or writer;
release them by dropping the capsule. Write failures preserve the native
[poisoned rollback contract](author.md#ownership-failures-and-bounds).

`core.author_nodes_plan(rows, root, datums)` copies one operation's frozen
topology and datum-plan capsules. `root` is an exact nonnegative int or a nonempty
exact tuple of root indices for an explicit forest; the first root is the primary
result and every row must be reachable from the selected roots. No synthetic
aggregate Node is stored. Each exact row is `(kind, target_id, node_kind, role,
sources)`, with `AUTHOR_NODE_STORED`, `AUTHOR_NODE_DAG`, `AUTHOR_NODE_DATUM` or
`AUTHOR_NODE_PROFILE`; source indices and numeric tags are exact ints.
`core.author_nodes_write(writer, plan)` returns copied IDs in input-row order,
following the [native authoring contract](author.md#frozen-staged-node-plans).

`core.author_capture(snapshot, head_name, base_id, dag_name, index_name)` returns
an owning, thread-affine capture bound to the originating repository instance,
not its transaction. Names are bytes. `core.author_capture_info(capture)` returns
`(base_id, wip_id_or_None, bindings, pins)`, with copied `(name, node_id)` binding
rows and copied pin IDs. `core.author_wip_start(writer, capture)` returns
`(successor, wip_id)`; `core.author_wip_append(writer, capture, nodes, binding)`
returns `(successor, wip_id, node_ids)`, with `binding` a byte name or `None` for
an anonymous append. All Python return storage is allocated before native
mutation. Adopt a successor only after caller commit. These operations follow
the [captured WIP contract](author.md#captured-wip-append-and-retention), never
refresh expectations, and leave the original capture unchanged on every result.

`core.author_finalize(writer, capture, nodes)` and
`core.author_retain_error(writer, capture, nodes)` return
`(terminal_successor, outcome, node_ids)`; IDs follow input-row order.
`core.author_promote(writer, capture, stored_node_id)` and
`core.author_abort(writer, capture)` return `(terminal_successor, outcome)`.
`outcome` contains copied 16-byte `commit`, `dag` and `index` IDs (all-zero for
absent outcomes), Boolean `head_updated` and `index_present`, and copied byte
names `head_name` and `index_name`. Every Python return allocation precedes native
mutation. `core.author_capture_terminal(capture)` reports terminal state without
changing the existing capture-info tuple. Returned captures remain provisional
until caller commit; the input capture is immutable. All operations enforce the
[native terminal contract](author.md#finalization-promotion-abort-and-failure-retention):
publication checks both original guards, while abort and explicit failure
retention check only the index. No wrapper retries or refreshes expectations.

### Typed errors

`DagExecutionError(DmlError)` has status `dag_execution_error` and carries the
recorded `Error` in `.error`; it distinguishes failed graph control flow from a
successful literal Error datum. It is not a native storage failure.

`DmlError(RuntimeError)` exposes `status`, `native_code` and `detail`. Native
failures retain those diagnostics. Focused subclasses are `NotFoundError`,
`InvalidArgumentError` (also `ValueError`), `InvalidStateError`, `IntegrityError`,
`MapFullError` and `StorageError`; other native statuses use `DmlError`.
`ConflictError(InvalidStateError)` marks a stale head publication/deletion or
missing/changed pinned remote definition.
`MergeConflictError(ConflictError)` marks divergent fast-forward-only merge or,
with `strict=True`, conflicting Tree edits, unrelated history or multiple lowest
common ancestors.
`OutcomeUnknownError(DmlError)` and `PausedError(DmlError)` have statuses
`outcome_unknown` and `paused`; they expose the preserved `operation`. Other sync
failures use the existing hierarchy and retain native status/code/detail when
available. Runtime credentials/options are not interpolated into sync diagnostics.

## Handles and errors

- Repository, transaction, and object view handles are opaque and not
  interchangeable. Repositories and transactions MUST be used and explicitly
  ended on their creating thread before it exits. Do not reuse live handles after
  a fork or open the same physical repository more than once in one process.
- A repository handle permits one active transaction. The binding rejects a
  second begin with `RuntimeError` before calling C; a close with a live
  transaction is rejected by the core without consuming the repository.
  Bundle export, import, local apply, and compaction require a handle without a
  live transaction; they do not consume the handle. A read-only repository handle
  rejects `TXN_WRITE` with `core.Error('invalid_state', ...)`.
- A live transaction keeps its repository alive. `txn_commit` consumes the
  transaction on C success or failure, including when a read or poisoned
  transaction cannot commit. `txn_abort` consumes the transaction and is safe
  on an already consumed handle from the same thread. Neither call implicitly
  closes an independently retained repository handle.
- Finalizing a live transaction on its owner thread aborts it, never commits
  it. If the last reference to a live transaction is dropped on a foreign
  thread, abort is deferred until the owner next calls `txn_begin` or
  `repo_close` on that repository, or finalizes it on that thread. Finalizing
  both handles on a foreign thread is unsupported: the binding reports an
  unraisable error and leaves the native resources open rather than aborting
  on the wrong thread. Use explicit cleanup, not finalization, for lifetime
  control.
- Packed records, IDs, names, and string datum inputs use immutable `bytes`.
  IDs are exactly 16 bytes, not hexadecimal strings. Returned bytes are owned
  by Python. An object view keeps its packed data alive independently of any
  repository or transaction. Decoding a `bytes` subclass copies the bytes
  without retaining the subclass instance.
- A failed C operation raises `daggerml.core.Error` (a `RuntimeError`) with
  `args == (status_name, native_code, detail)`, where status and detail are
  strings and the native code is an integer. The status is the machine-readable
  discriminator. Python conversion and handle misuse raise ordinary Python
  exceptions. If rejected before calling C, an argument does not poison a
  storage transaction; [C write failures](repository.md#transactions) still do.

## Public functions

`core.VERSION` is the runtime C library's version string from `dml_version()`.

Arguments are positional. Functions without a listed result return `None`.

| Function | Argument notes or result |
| --- | --- |
| `repo_open(path, create[, map_size])` | Path is `str`, `bytes`, or `os.PathLike`, converted using Python's filesystem encoding before calling C; `create` is `bool`. Returns a repository handle. Omitted or zero `map_size` uses the C default. |
| `repo_open_readonly(path)` | Opens existing storage without creating a schema, resizing `data.mdb`, or configuring map capacity. Same path types and handle lifetime as `repo_open`; normal LMDB reader locking still applies. |
| `repo_close(repo)` | Consumes the repository handle on success. |
| `repo_schema(repo)` | Repository schema version as an `int`; does not begin a transaction. |
| `repo_compact(repo, destination)` | Creates a separately validated [compact copy](repository.md#explicit-compaction) in a new or empty directory. Same path types as `repo_open`; returns `None`, preserves the source and never performs GC or replacement. Requires no active transaction. |
| `repo_import_file(repo, path, scratch_path)` | Atomic [DMLL import](transfer.md#repository-behavior) without changing refs; returns the selected root ID. |
| `repo_import_file_staged(repo, path, scratch_path, name)` | [Atomically imports and creates](transfer.md#atomic-staging) the named head; rejects any existing head, including same-tip. Returns the root ID. |
| `repo_import_file_expected(repo, path, scratch_path, name, expected)` | Atomic DMLL guarded head receive; returns the root ID. |
| `repo_import_file_tracking(repo, path, scratch_path, remote, name, expected)` | Atomic DMLL tracking-head-only receive; permits rewind/divergence, never changes a local head. |
| `repo_import_file_tracking_tag(repo, path, scratch_path, remote, name, expected)` | Atomic complete DMLL receive into only the guarded tracking-tag kind; never creates local tags/heads. |
| `repo_import_file_tracking_remote_expected(repo, path, scratch_path, remote, name, expected, expected_backend, expected_target)`, `repo_import_file_tracking_tag_remote_expected(...)` | Head/tag receive additionally compares the exact named remote definition inside the receiving writer before insertion; backend/target are bytes. Legacy importers remain unchanged. |
| `repo_import_incremental_file_tag_receipt(repo, path, scratch_path, name, operation_id, now_epoch_s, receipt_ttl_s)` | Atomic create-only tag receive with DMLP v1 receipt; no expected argument, fresh operations require absence even at the same tip. |
| `repo_lookup_incremental_file_tag_push_receipt(repo, operation_id, name, root, stream_sha256)` | Metadata-only exact tag receipt lookup; digest is exactly 32 raw SHA-256 bytes, result is the historical root. |
| `repo_import_incremental_file_expected_receipt(repo, path, scratch_path, name, expected, operation_id, force, now_epoch_s, receipt_ttl_s)` | Complete atomic DMLL guarded head receive, with an isolated native [DMLP v1 receipt](transfer.md#native-incremental-inventory-and-receipt-isolation); returns the selected root ID. |
| `repo_lookup_incremental_file_push_receipt(repo, operation_id, name, expected, root, stream_sha256, force)` | [Read-only exact DMLP v1 lookup](transfer.md#read-only-push-receipt-lookup). Digest is exactly 32 raw whole-stream SHA-256 bytes. Returns the historical root, not the current head. |
| `repo_apply_batch_file_receipt(repo, path, scratch_path, updates, operation_id, now_epoch_s[, receipt_ttl_s])` | Atomic mixed-ref DMLL publication and one v1 receipt; optional TTL defaults to `0`. Returns `None`. |
| `repo_lookup_batch_push_receipt(repo, operation_id, updates, stream_sha256)` | Metadata-only exact v1 descriptor-array lookup; digest is 32 raw SHA-256 bytes. Returns `None` on a match, `not_found` for absence and `invalid_state` for an operation-ID collision. |
| `repo_import_file_tracking_batch_remote_expected(repo, path, scratch_path, remote, updates, expected_backend, expected_target)` | Atomic definition-guarded multi-ref tracking receive; remote/backend/opaque target are `bytes`. Returns `None`. Requires 1–256 updates and their nonempty canonical DMLL v1 union. Empty inventory fetch uses a separate definition-only plan, not a transfer stream. |
| `repo_apply_tracking(repo, remote, tracking_name, expected_tracking, head_name, expected_head)` | [Guarded local apply](transfer.md#guarded-local-apply). `expected_tracking` is the inspected commit ID; `expected_head` is the current head ID or `None` to require absence. Returns `None` on success. |
| `txn_begin(repo, mode)` | `TXN_READ` or `TXN_WRITE`; returns a transaction handle. |
| `txn_commit(txn)`, `txn_abort(txn)` | End a storage transaction. |
| `txn_collect_garbage(txn)` | Number of objects removed by [collection](repository.md#explicit-garbage-collection) in the caller's write transaction. The caller still needs to commit. |
| `txn_stats(txn)` | Owned `dict[str, int]` containing exactly the 25 [repository statistics fields](repository.md#repository-statistics). Accepts a live read or write transaction, including uncommitted writes; does not end, mutate, or poison it. Key counts do not validate values or graph integrity. |
| `txn_check_integrity(txn[, include_unreachable])` | [Integrity findings](#integrity-results) in a live read transaction; omitted `include_unreachable` defaults to `False` and otherwise MUST be a `bool`. |
| `txn_ref_read_raw(txn, kind, remote, name)` | Selected raw ID or `None` for absence, with no target dereference or full-list allocation. `kind` is `REF_HEAD`, `REF_TAG` or `REF_INDEX`; `remote=None` selects local refs, otherwise tracking heads/tags. See [guarded refs](repository.md#selected-raw-reads-and-guarded-updates). |
| `txn_ref_check_expected(txn, kind, remote, name, expected)` | Nonmutating raw presence/ID guard; `expected=None` requires absence. Native failure does not poison the writer. |
| `txn_ref_update_expected(txn, kind, name, target, expected)` | Guards-first create/replace/delete of a local head/index; `target=None` deletes, `expected=None` requires absence. Returns `None`; native failures poison the writer. |
| `txn_remote_apply_expected(txn, name, expected, action, replacement, updates)` | One [atomic definition/tracking plan](repository.md#atomic-definition-and-tracking-plans); returns `None`. Definitions are `None` for absence or `(backend_bytes, target_bytes)` tuples. `action` is `REMOTE_KEEP`, `REMOTE_REPLACE` or `REMOTE_DELETE`. Updates are a list/tuple of at most `TRACKING_UPDATE_MAX` (256) five-item tuples `(kind, name_bytes, expected_id_or_None, action, target_id_or_None)`, with `TRACKING_KEEP`, `TRACKING_PUT` or `TRACKING_DELETE`; only put accepts a non-`None` target. Bytes stay owned for the call, guard IDs are copied, and no callback view escapes. |
| `txn_ref_create(txn, name, target)`, `txn_ref_update(txn, name, target)`, `txn_ref_delete_expected(txn, name, expected)` | Mutate a ref under the [C ref contract](repository.md#refs). |
| `txn_index_create(txn, name, target)`, `txn_index_update(txn, name, target)`, `txn_index_delete_expected(txn, name, expected)` | Local staging refs under the [index-ref contract](repository.md#index-refs), independent of heads/tags/tracking; the porcelain [index mapping](#repository-and-snapshots) exposes inspection and guarded deletion. |
| `txn_index_get(txn, name)` | Validated local index commit ID. |
| `txn_index_list(txn)` | Owned list of `(name, target_id)` tuples for local index refs only, in key order. |
| `txn_tag_create(txn, name, target)`, `txn_tag_delete_expected(txn, name, expected)` | Create-only local tag or guarded raw-ID deletion under the [local tag contract](repository.md#local-tags). |
| `txn_tag_get(txn, name)` | Local tag commit ID, with target validation. |
| `txn_tag_list(txn)` | Owned list of `(name, target_id)` tuples for local tags only, in repository key order. |
| `txn_ref_get(txn, name)` | Local head commit ID. |
| `txn_ref_list(txn)` | List of `(name, target_id)` tuples in repository key order. |
| `txn_tracking_ref_get(txn, remote, name)` | Local [tracking head tip](repository.md#tracking-refs) commit ID; existing API remains head-only. |
| `txn_tracking_tag_get(txn, remote, name)` | Local tracking tag commit ID, with target validation. |
| `txn_tracking_ref_advance_expected(txn, remote, name, target, expected)`, `txn_tracking_tag_advance_expected(txn, remote, name, target, expected)` | Guarded advance of only that tracking kind to an already-local commit; `expected=None` requires absence, otherwise exact ID match. No network/ack inference. |
| `txn_tracking_ref_list(txn[, remote])`, `txn_tracking_tag_list(txn[, remote])` | Owned list of `(remote, name, target_id)` tuples for only tracking heads or tags respectively, in repository key order; omitted `remote` or `None` selects all remotes, and `bytes` selects exactly one label. Both kinds' selected namespace is validated. |
| `txn_tracking_ref_delete_expected(txn, remote, name, expected)`, `txn_tracking_tag_delete_expected(txn, remote, name, expected)` | Guarded deletion of only that tracking kind; `expected` MUST be a 16-byte ID, not `None`. See [tracking refs](repository.md#tracking-refs). |
| `txn_remote_create(txn, name, backend, target)` | Create a [named remote](repository.md#named-remotes); all three operands use `bytes`. |
| `txn_remote_get(txn, name)` | Owned `(backend_bytes, target_bytes)` tuple. |
| `txn_remote_list(txn)` | Owned list of `(name_bytes, backend_bytes, target_bytes)` tuples in storage-key order. |
| `txn_remote_delete_expected(txn, name, backend, target)` | Compare/delete the saved definition; any tracking namespace row blocks deletion. |
| `txn_push_receipt_get(txn, operation_id)` | Owned exact validated DMLP v1 receipt `bytes`; metadata only. |
| `txn_push_receipt_list(txn)` | Owned list of `(operation_id_bytes, receipt_bytes)` tuples in storage-key order; bounded before copying excessive raw rows. |
| `push_receipt_inspect(operation_id, receipt_bytes)` | Validates immutable DMLP v1 caller bytes and copies the complete unified inspection dictionary through a native view/cursor; no transaction or target reads. |
| `ref_updates_inspect(updates)` | Native publication validation and normalization; returns canonical `updates`, `updates_sha256` and sorted unique `roots`. |
| `ref_updates_digest(updates)` | Native canonical descriptor digest as 32 raw bytes; also permits empty/tracking sets. |
| `txn_push_receipt_delete_expected(txn, operation_id, expected)` | Guarded metadata deletion in the caller's write transaction. Both operands are immutable `bytes`; `expected` is the complete previously inspected DMLP value. Caller still needs to commit. |
| `txn_put_datum(txn, packed)`, `txn_put_object(txn, type, packed)` | The stored object's ID. |
| `txn_get_datum(txn, id)`, `txn_get_object(txn, type, id)` | The packed record. |
| `txn_push_receipt_prune_older_than(txn, cutoff_epoch_s)` | Removes receipts with `created_at <= cutoff`, returning a count; caller commits. Malformed receipt aborts with integrity error. |
| `repo_import_file_expected_force(repo, path, scratch_path, name, expected)` | Heads-only exact-lease non-fast-forward receive, retaining old-tip structural checks. |
| `txn_export_file(txn, path, scratch_parent, roots, selections, reachable_only)` | Export a complete [bounded native snapshot](transfer.md#native-bounded-snapshot-export) from the caller's read transaction; return copied `roots` tuple, `record_count`, `total_bytes` and raw 32-byte `sha256`. |
| `manifest_open(path[, expected_sha256])`, `manifest_info(handle)`, `manifest_next(handle)`, `manifest_close(handle)` | Owning native DMLM file handle, copied metadata/typed rows and idempotent close; see [native manifests](manifest.md#native-api-and-ownership). |
| `manifest_split(path, directory, manifest_path, scratch_parent)`, `manifest_assemble(handle, directory, path, scratch_parent)` | Native typed complete-stream split/build and independent assembly validation; fresh outputs only. Split returns copied metadata; assembly returns `None`. |
| `manifest_capture(txn, directory, scratch_parent, roots, selections, reachable_only, per_root)` | One native read-snapshot capture; copied `{"union": info, "per_root": tuple_of_info}` without disposable-repository import/recapture. |
| `manifest_union(paths, directory, manifest_path, scratch_parent)` | Native deterministic union of a frozen tuple of at most 256 manifest paths; copied metadata, no repository. |
| `manifest_inventory(txn, handle, directory, scratch_parent)` | Native typed record-local inventory under the caller's read snapshot; `None`. |
| `manifest_validate_reader(reader)`, `manifest_validate_piece_reader(reader)`, `manifest_check_piece(path, kind, id, sha256, size)` | Native streaming DMLM validation and exact typed-piece check; reader `read(n)` returns bytes and receives at most 64 KiB per call. |
| `txn_export_record_file(txn, type, id, path)` | Exclusively writes one [bounded canonical typed frame](transfer.md#native-incremental-inventory-and-receipt-isolation) from a caller-owned read transaction. `type` supports `REC_DATUM` through `REC_COMMIT`. Returns `None`; validates only that record, not its dependencies or closure. |
| `txn_import_frames_file(txn, path)` | Import [DMLF v1](transfer.md#caller-transaction-dmlf-import) into the caller's live write transaction; return `None`. Does not end the transaction or change refs/receipts. Native failures poison the writer; caller aborts. |
| `txn_lookup_node(txn, dag, name)` | Node ID from the named binding in `dag`. |
| `name_validate(name)` | Validate name-profile `bytes` through `dml_name_validate`; return `None`. |
| `datum_id(packed)` | Validate/hash packed datum bytes; return a copied 16-byte native datum ID without storage. |
| `profile_recognize(txn, dag)` | Return a copied exact-profile observation for one DAG. |
| `profile_resolve(txn, type, id)` / `profile_operation(txn, type, id)` | Resolve a NODE/DAG root or find its first exact nested operation. |
| `profile_select(container, selector, map_key)` | Pure packed-datum selection; return `(datum_id, member_index)`. |
| `profile_provenance(txn, type, id, selector, map_key)` | Copy the exact selected source association and its resolved value. |
| `profile_members(txn, type, id)` | Copy all `(source_node_id, terminal_node_kind)` pairs in canonical member order, MAP flattened key/item; zero ID/kind means no exact provenance. One checked collection closure, no writes. |
| `profile_datums(txn, id)` | Return dependency-first copied `(id, packed)` datum rows. |
| `builtin_supports(func_uri, source_uri)` | Check the [fixed builtin func/source pair](builtin.md#services); return `None`. |
| `builtin_inspect(txn, dag, seen=(), limits=None)` | Strictly inspect/recompute without writes; return copied `root`, `profiles` and `reached`. |
| `builtin_evaluate(writer, func_uri, binding, arguments, limits=None)` | Store the fixed result datum/literal and return copied `packed`, `datum`, `node`, `node_kind`. |
| `builtin_recompute(writer, dag, limits=None)` | Strictly inspect a value profile and store its terminal datum/literal; return the same copied value fields. |
| `calls_new(limits=None)` / `calls_poison(recorder)` / `calls_finish(recorder)` / `calls_close(recorder)` | Create, poison, finish or idempotently destroy a [native recorder](calls.md); no transaction is retained or committed. |
| `calls_load(recorder, txn, dag)` / `calls_literal(recorder, writer, packed)` / `calls_source(recorder, writer, source_dag, name)` | Return `(native_node_capsule, copied_packed_datum)` with exact native associations. |
| `calls_arguments(recorder, writer, entries)` | Frozen tuple of `(STRING_bytes, native_node_capsule)` pairs; return the same copied node result. |
| `calls_call(recorder, writer, func_uri, binding, arguments_node)` / `calls_returned(recorder, writer, returned_node, inputs_node)` | Append exact operation/return evidence; return copied node results. |
| `calls_supports(recorder, txn, func_uri, binding)` | Validate and charge an exact supported binding without appending a position; return `None`. |
| `calls_trace(recorder, writer)` / `calls_dag(recorder, txn, node)` | Return a copied exact DAG ID. |
| `calls_binding_put(writer, source_uri, limits=None)` | Author a structural binding; return its DAG ID. |
| `calls_closure_put(writer, intent, implementation, captures, limits=None)` | Frozen tuple of `(name_bytes, DAG_ID)` captures; return the closure DAG ID. |
| `calls_closure_inspect(txn, dag, names, limits=None)` | Frozen tuple of expected capture names; return copied `(dag, intent_URI, implementation_URI, sorted_captures)`. |
| `record_dependencies(packed)` | Fully validate immutable packed-record `bytes`, then return a tuple of copied `(record_type: int, id: bytes)` dependencies in [native semantic order](objects.md#checked-typed-dependency-enumeration), preserving repeats. |
| `datum_encode(kind, value)` | Packed datum. Inputs: `DATUM_NULL` (`None`), `DATUM_BOOL` (`bool`), `DATUM_I64` (signed 64-bit integer), `DATUM_F64` (`float`), `DATUM_BYTES` (arbitrary bytes), `DATUM_STRING` (UTF-8 bytes), `DATUM_URI` (already canonical URI bytes), `DATUM_LIST`, `DATUM_SET` or `DATUM_MULTISET` (list or tuple of datum IDs), `DATUM_MAP` (list or tuple of `(key_id, value_id)` tuples), or `DATUM_ERROR` (one 16-byte target datum ID). |
| `uri_canonicalize(value)` | Canonical absolute URI `bytes` from URI input `bytes`; no repository required. |
| `datum_decode(packed)` | `(payload_bytes, kind)`; payload is canonical [packed bytes](records.md#packed-representation), not a converted Python value. |
| `datum_members(packed)` | Tuple of copied member IDs in LIST order or native SET/MULTISET ID order (with MULTISET repetitions), `(key_id, value_id)` pairs in native MAP key order, or `(target_id,)` for ERROR. Other datum kinds raise `ValueError`; malformed packed bytes raise `core.Error`. |
| `object_encode(type, ...)` | Packed object; see operand shapes below. |
| `object_decode(packed)` | `(view, reference_id, count)`; reference and count follow [`dml_object_view`](../../include/dml/object.h). |
| `object_view_entry(view, index)` | `(dag_id, name)` for a tree; index is zero-based. |
| `object_view_binding(view, index)` | `(node_id, name)` for a DAG binding in canonical name order; index is zero-based. |
| `object_view_info(view)` | `(record_type, node_kind)` integers; `node_kind` is zero for non-node views. |
| `object_view_parent(view, index)` | Parent commit ID for a commit; index is zero-based. |

Calls limits are an exact six-integer tuple `(profiles, map_entries, arguments,
positions, visits, captures)` or `None` for native defaults. Recorder/node capsules
are creating-thread handles and retain no repository or transaction. A node
capsule owns its native copied bytes independently of the recorder. Operands are
frozen before native dispatch; after a valid recorder and transaction are found,
failed recorder operand conversion or result allocation poisons the recorder and
any caller writer. Invalid arity/handle failures occur before dispatch. The
installed `builtin.Recorder(txn)` preserves caller-owned whole-transaction rollback
and delegates all profile/trace/provenance policy to these native calls. Python
`calls.Scope` still owns callback, target-token, thread and exception orchestration.

Disk-transfer paths accept `str`, `bytes` or `os.PathLike`, using the same
filesystem conversion as `repo_open`. The scratch path must not exist and is
removed on normal return. Scalar names, operation IDs and raw IDs use `bytes`;
`expected=None` requires absence. Repository-level file operations require no
active repository transaction; scalar imports reserve their Python result bytes
before calling mutating C operations. `txn_export_record_file` instead requires a live
read transaction and does not end it; it accepts the same filesystem path types
but no scratch path. The [native limits and resource qualifications](transfer.md#dmll-v1-format-and-limits)
apply; these functions do not add Python network or resume semantics. The removed
M1 whole-stream exporters and buffer-based DMLB transfer APIs remain absent.

`txn_import_frames_file(txn, path)` accepts the same `str`, `bytes` and
`os.PathLike` filesystem conversion, including rejection of embedded NULs, and
requires no scratch-path argument. Argument/handle/thread/path-conversion errors
before C entry do not poison a writer. Once C establishes a usable writer, every
native failure poisons it; committing then rejects and rolls back all writes.
A read, closed or already poisoned native transaction returns `invalid_state`.
No implicit transaction, commit, ref update, network I/O or Python framing policy
is added. The [native DMLF contract](transfer.md#caller-transaction-dmlf-import)
owns validation, duplicate reuse, status mapping, spilling and resource limits.

`txn_export_file` requires exact frozen tuples for `roots` and `selections`,
16-byte immutable root IDs, and an exact `bool` for `reachable_only`. Each
selection is an exact `(kind, name_bytes, expected_id_or_None)` tuple; kind is a
non-boolean `REF_HEAD` or `REF_TAG` integer. Both arrays are bounded to 256 before
native work. `scratch_parent` is an existing trusted directory (or `None` for
system temporary storage), not a fresh scratch path. Path conversion precedes
native handle/operand revalidation. Output is exclusive; failure removes only
service-owned output, including binding result-copy failure; successful copied results need
no close operation and survive their transaction. Native errors retain service
category plus `.cause`, `.stage` and secondary cleanup attributes. Private sync
plumbing maps conflict/core/resource categories back to their underlying core
status for its existing CLI/protocol surface, without duplicating native policy.

Manifest metadata dictionaries contain `roots` (copied raw-ID tuple),
`record_count`, `total_bytes`, `manifest_bytes`, `stream_sha256` and
`manifest_sha256` (raw 32-byte digests). `manifest_next` returns a copied
`(kind, id, sha256, size)` tuple, or `None` at repeatable EOF. Native assembly and
inventory preserve iterator position. Result-copy allocation failure does not
skip a row. Handles own their file without borrowing a transaction and reject
use after close. Reader callbacks do not run under a native transaction;
callback exceptions propagate without creating temporary files. Capture uses the same
strict frozen roots/selections and boolean policy flags as `txn_export_file`.
All PathLike callbacks finish before manifest/transaction handle revalidation.
Private synchronization adapters preserve historical raw core status diagnostics,
including `invalid_payload` for incomplete/misordered incoming closures, without
repeating validation policy. Native repository closure damage remains an
integrity failure even when assembly rejects before import. No Python
implementation of the production DMLM codec remains.

### Native CAS snapshots, publication, administration, repack and GC

`cas_snapshot_open(metadata, etag, target)` accepts bytes, with `None` for both
metadata and ETag only when metadata is absent. Target is JSON bytes with an
explicit backend. The owning capsule delegates metadata, receipt identity and
bounds to the [native CAS service](cas.md). `cas_snapshot_info(handle)` returns
detached `metadata`/`target` bytes, original `etag` bytes or `None`, and a
SHA-ordered `packs` tuple. Every pack-info mapping has exactly
`sha256,index_sha256,size,index_offset,records,chunks`: lowercase hex64 digests
and exact non-Boolean ints. Snapshot rows have `chunks=0` until footer validation.
`cas_snapshot_close(handle)` is idempotent;
use after close raises `RuntimeError`.

`cas_source_validate(txn, roots, scratch_parent=None)` accepts a caller-owned
READ transaction and exact tuple of 0..256 unique 16-byte commit IDs. It returns
None after native bounded selected all-parent validation, never committing,
mutating, capturing a stream or ending the transaction. Prepare shares this
READ snapshot with tips, definition and all local tracking guards.

`cas_snapshot_validate(handle, deep, fetch, scratch_parent, import_map_size)`
returns `None` after index/root validation or independent deep body+closure
validation. Depth is an exact bool. `fetch(sha256_hex,size,ranged,start,end,
destination)` writes/closes the fresh file and returns `None` on success or
exact `False` for definite transport absence. Other values, including `0` and
`True`, reject. Native code classifies absence of a catalogued index/body as
integrity damage; ordinary receipt lookup absence is unchanged. Size is always
whole-pack size, full requests have ranged=false/start=end=0, ranges are inclusive.
Arbitrary callback exceptions propagate unchanged;
callbacks cannot close or reenter a busy snapshot. All callback I/O runs without
a native transaction, and native cleanup owns partial destination files.
Scratch-parent PathLike conversion precedes handle revalidation. Map size is an
exact non-boolean integer; it is separate from the fixed native index ceiling.
`CAS_METADATA_MAX_SIZE` is 1 MiB. Snapshot calls perform no publication or sweep.

`cas_publication_open(snapshot, intent_bytes, repository, directory, pack_cache,
scratch_parent, import_map_size, now_epoch_s)` creates an owning thread-bound
capsule, borrowing repository or accepting None. It copies other options; the
snapshot may close immediately. Historical receipt match precedes directory,
cache or source work and permits None paths/repository. Time/map size are exact
non-Boolean integers.
`cas_publication_prepare(handle, fetch)` performs native guards/index/delta
planning, not retained-closure preflight.
`cas_publication_pack_count(handle)` and `cas_publication_pack(handle,index)`
return an integer and `(pack_info,path_bytes)` in SHA order; path has no trailing
NUL and no host plan.json reconstruction is needed.
`cas_publication_stage(handle,pack_info,path,available,attempt,put)` accepts only
native-planned unchanged pairs. `available(tuple_of_pack_info)` returns an exact
tuple of bools. `attempt()` returns None; `put(pack_info,path)` returns exact
bool created. Created=true needs no GET/HEAD; false causes one native HEAD check.

`cas_publication_publish(handle, attempt, metadata_cas, now_epoch_s)` builds one
native refs+receipt+TTL candidate only after all planned packs are staged. The sole
`metadata_cas(original_etag_bytes_or_None, canonical_metadata_bytes)` callback
returns a bool; false is terminal conflict without refresh or retry.
`cas_publication_info(handle)` returns bools `prepared`, `historical`, `attempted`,
`published`, `unknown` and `terminal`. `cas_publication_close(handle)` is
idempotent. Callbacks cannot reenter/close a busy plan; callback exceptions
propagate unchanged and post-write failure is terminal unknown. Native output
allocation or caller-shape failure does not authorize another write. Transport
clean-close confirmation remains separate. These calls share the
[native publication contract](cas.md#publication-lifetime-and-ordering), not a
Python publication policy. Metadata-only administration uses the separate native
service below; explicit GC uses a separate native plan.

`cas_receipt_inspect(snapshot, operation_id_bytes)`,
`cas_receipt_list(snapshot)`, `cas_receipt_lookup(snapshot, intent_bytes)` and
`cas_receipt_inspect_value(operation_id_bytes, stored_receipt_bytes)` return owned
canonical JSON bytes for the complete receipt projection or sorted list.
`cas_receipt_lookup_validate(intent_bytes, target_bytes)` validates complete local
lookup identity before transport I/O. Read calls do not expire rows or read
current refs/payloads. The [native administration contract](cas.md#metadata-only-receipt-and-ref-administration)
owns token, collision and list bounds.

`cas_admin_validate(target_bytes, kind, name, token, ref_kind, expected, value,
enabled)` validates local mutation operands before I/O.
`cas_admin_open(snapshot, kind, name, token, ref_kind, expected, value, enabled)`
copies a one-shot mutation plan. Both use exact integer `kind` values 0 (exact
receipt prune), 1 (inclusive age prune), 2 (TTL configuration), or 3 (typed-ref
deletion). `name` and lowercase-hex `token` are bytes or `None`; `ref_kind` is
integer 0 (head) or 1 (tag). Deletion requires an explicit 16-byte `expected` ID;
other operations use `None`. `value` is an exact non-Boolean uint64 cutoff or
TTL; `enabled` is a bool. Unused fields must be zero/`None`.

`cas_admin_apply(plan, attempt, metadata_cas)` invokes the same callback shapes as
publication, without any immutable-object I/O. Callback exceptions propagate
unchanged at this low-level boundary; `cas_admin_info(plan)` copies bool flags
`changed`, `attempted`, `published`, `unknown`, `terminal`, `closed`, and integer
`removed` (planned removals, not proof of publication).
`cas_admin_finish(plan, clean_close_bool)` records the host's final transport
verdict; failed close after an attempted write overrides success/rejection as
sticky unknown. `cas_admin_recheck(plan, latest_snapshot)` permits one
classification-only reread after a definite rejected CAS and clean close; it
never retries or adopts a new guard. `cas_admin_close(plan)` is idempotent.

`cas_repack_open(snapshot,pack_cache,scratch_parent,map_size)` copies a snapshot
and filesystem paths into an owning thread-affine capsule; snapshot may close
immediately. Paths accept str, bytes or PathLike without NUL; None cache is
session-only, and exact non-Boolean integer map size is zero (64-MiB default) or
at least 1 MiB. Conversion failures leave the native plan unchanged.
`cas_repack_apply(plan,fetch,available,attempt,put,metadata_cas)` delegates all
[native repack policy](cas.md#online-repack), using the publication callback
shapes above. There is no delete callback or quiescence argument.
`cas_repack_info(plan)` returns detached uint64 `kept_packs,replaced_packs,new_packs`
and bool `attempted,published,unknown,terminal,closed` fields.
`cas_repack_finish(plan,clean_close)` requires exact bool final transport evidence;
failed close after any attempted mutation (immutable PUT or metadata CAS) is
sticky unknown, not successful counts.
`cas_repack_close(plan)` is idempotent; closed, cross-thread and callback-reentrant
calls reject. Arbitrary callback exceptions propagate with native cleanup evidence.

`origin.repack(*,pack_cache=None,timeout=120.0,runtime_options=None)` returns that
copied mapping **after clean adapter close and native finish**. It validates the
pinned named definition before I/O, defaults cache to `<repo>/.dml-pack-cache`,
and never mutates the source repository. Runtime overrides remain external to
remote definitions and saved state. Repository endpoints reject
`unsupported_profile`; inherited piece budgets reject. No saved operation or
automatic retry is created.

`cas_gc_open(snapshot, deep, scratch_parent, import_map_size)` copies an initialized
snapshot and exact bool depth into an owning thread-affine GC plan.
`cas_gc_inspect(plan,list_page,fetch,available,read_metadata)` returns canonical
JSON report bytes. `list_page(cursor,
limit)` receives a string or `None` and returns bounded JSON **bytes**;
`read_metadata()` returns `(metadata_bytes_or_None, etag_bytes_or_None)`.
`fetch` uses the snapshot validation callback shape but must read uncached remote
bytes. Default mode validates all indexes, roots, exact HEAD size/SHA and stable
complete listing; deep independently validates every body and head/tag closure.
Receipts retain zero packs. Depth belongs to the exact token; see
[native GC](cas.md#guarded-pack-gc).

`cas_gc_validate(token_bytes, quiescent_bool)` checks local execution operands.
`cas_gc_collect(plan, token_bytes, quiescent_bool, now, list_page, fetch,
available, read_metadata, attempt, metadata_cas, delete_object)` returns canonical success
JSON bytes; `delete_object(key_string)` returns `None` after one acknowledged
delete. Callback exceptions remain unchanged. `cas_gc_info(plan)` copies numeric
`removed`, `removed_bytes` and bool `attempted`, `unknown`, `terminal`, `closed`.
`cas_gc_report(plan)` copies the last complete inspection; on failure,
`cas_gc_removed_key(plan, index)` copies one exact acknowledged key as bytes.
`cas_gc_finish(plan, clean_close_bool)` records final closure, and
`cas_gc_close(plan)` is idempotent. A failed collect cannot be retried through
that plan. The thin object-store bridge attaches numeric partial evidence as
`gc_report` on its primary exception and releases owned scratch. Public remote-GC
report conversion preserves that evidence across error translation and final
session-close failure, projecting the shared session's final unknown verdict.
Evidence flags are copied plan observations, not proof of final process closure.
Public frozen `GcReport` includes copied `target` and `deep` for packed
inspection; `remote.gc_inspect(deep=False)` and `remote.gc(...,deep=False)` expose
the depth. Native repository/local GC rejects deep.

Plans are independently owning and thread-bound; callbacks cannot reenter or
close a busy plan. Repository-backed CAS/sync handles retain a service borrow:
explicit repo_close rejects until service close, active/cross-thread transactions
reject native entry, and the repository owner is busy throughout each native
call including callbacks. Callback txn_begin or owner reuse therefore rejects;
LOCAL_READY integration between calls remains allowed. Every exit balances
borrow/busy ownership. Pre-C conversion errors leave native state unchanged.
Original callback exceptions retain native cleanup diagnostics. For metadata administration, in-process endpoint wrappers
project an uncertain native plan as `outcome_unknown`, preserving the original
callback failure as its cause.
Subprocess wrappers instead preserve framed rejection evidence for the session
reducer, which finalizes rejection versus uncertainty after clean EOF/exit before
the public operation returns. No routine administration call requires CAS list/delete-object
permissions.

`name_validate` and `record_dependencies` reject non-`bytes` inputs with `TypeError`;
invalid native inputs raise `core.Error` with the unchanged native status. The
dependency call accepts datum, node, DAG, tree and commit records, not metadata or
refs. It validates the complete record before converting any dependency, retains
the immutable argument until conversion finishes and closes its native cursor on
success or failure. Results own their IDs and survive input/transaction release.
Conversion uses memory proportional to the enumerated dependencies, bounded by
the validated input size; no dependency dereference or repository access occurs.
Profile observations are plain copied dictionaries with `classification`
(`ordinary`, `incomplete`, `valid`, `failed`), `role` (empty when unrecognized),
`node_kind`, 16-byte `node_id`/`datum_id`/`dag_id`, packed `datum` bytes and a
`bindings` dictionary mapping ASCII strings to copied Node IDs. Incomplete
observations have empty datum bytes; provenance without an exact source has zero
IDs and empty data/bindings. All transaction profile methods require a read
transaction. `PROFILE_MAX_DEPTH`, `PROFILE_MAX_VISITS` and `PROFILE_MAX_BYTES`
expose the [native query ceilings](profile.md#integrity-errors-and-bounds).

Porcelain, remotes, sync and CLI native-profile names use `name_validate` while
retaining their host types and error classes; distinct ID, digest, URI, SSH-host
and S3 bucket/region rules remain separate.

For the three batch primitives, `updates` is a list/tuple of exact descriptor
`dict`s with exactly `kind`, `name`, `op`, `expected` and `target`. Descriptor
kind/name/op are `str`; expected/target are 32-lowercase-hex `str` or `None`,
not raw ID bytes. `kind` is `head` or `tag`; `op` is `put`, `force_put` or
`delete`. Publication/lookup require 1–256 unique typed destinations; tracking
permits 0–256 put-only descriptors and allows tag rewind guards. The
[native batch contract](transfer.md) owns guard, root-set, closure, damage and
rollback rules. Both filesystem conversions occur before borrowing descriptor
strings; path callbacks cannot invalidate those pointers or bypass final handle
validation. These calls return `None`, not an invented single batch root.

Single-ref receipt `force` accepts only a Python `bool` (`TypeError` otherwise).
Receipt timestamps, cutoffs and TTL seconds accept non-boolean Python integers
in `0..2**64-1`: wrong types raise `TypeError`, negative/overflow values
`OverflowError`. Zero TTL disables expiry; these thin primitives never read the
wall clock themselves.

DMLL source capture and [manifest split/assembly](manifest.md) are native.
All native receipt APIs use only DMLP v1,
normalizing single and batch publication to complete descriptors. Other formats,
including v5/v6, reject; there is no fallback. The binding copies native validated
view/cursor results before releasing bytes; inspections survive transaction and
repository closure. Python does not decode receipt offsets or reconstruct their
descriptor digest. CAS inspection validates the native
[receipt-intent envelope](operation.md#cas-receipt-identity) and uses native
descriptor validation/digest/roots; its token is canonical stored JSON,
not a synthetic native envelope. These thin native calls themselves perform
no network IO; the explicit porcelain composes them as described above.

Ref lists work in live read or write transactions and contain copied `bytes`.
They inspect ref names and raw target widths, not target objects or closure;
a dangling 16-byte target remains visible. A malformed selected row rejects the
whole Python result, with no partial list returned. Listing errors do not poison
write transactions. See [ref enumeration](repository.md#ref-enumeration).

Remote get/list accept live read or write transactions, see uncommitted changes,
and return copied `bytes` independent of handle lifetime. A malformed selected row
rejects the complete Python list, not a partial result. Native read failures do not
poison write transactions. `REMOTE_TARGET_MAX_SIZE` is the integer constant 4096.
These low-level remote calls do not parse target JSON or enforce endpoint
schemas; the [repository contract](repository.md#named-remotes) owns opaque-byte
validity and atomic guards. Separate structured calls below provide JSON semantics.

Receipt get/list accept live read or write transactions, see uncommitted changes,
and return copied bytes independent of handle lifetime. Malformed selected
metadata rejects the complete Python result, not a partial list. Read failures
do not poison writes; a native delete failure does. Pruning changes no graph
objects and relinquishes historical acknowledgment, not an in-flight operation.
Never reuse operation IDs. See the owning
[receipt administration contract](repository.md#push-receipt-inspection-and-guarded-pruning).

BOOL accepts only `True` or `False`, not integers or general truthy objects.
F64 accepts Python floats, not integer or general numeric coercions; native
canonicalization maps negative zero to positive zero and all NaNs to one encoding.
LIST/SET/MULTISET members, both MAP IDs in each pair and the ERROR target MUST be
16-byte `bytes`. `DATUM_ERROR = 11` is a native unary composite; decoding returns
`(target_id, DATUM_ERROR)`, not a porcelain error object. The
[C encoder](records.md#datum-model) preserves LIST order, sorts SET/MULTISET IDs
and MAP keys, retains MULTISET repetitions (`DATUM_MULTISET = 12`), and rejects
duplicate SET members or MAP key IDs. `datum_encode`, `datum_decode`, and `datum_members`
need no repository; `txn_put_datum` checks that each member ID resolves to a
datum. For URI canonical-form rules, see [records](records.md#text-numbers-and-uris).

`object_encode` accepts these operands after the record type:

- `REC_NODE`: `target` for a literal, or `kind, target` for explicit
  `NODE_LITERAL`, `NODE_SUBDAG` or `NODE_ERROR` (`3`). ERROR nodes require an
  ERROR datum target on repository reads/writes and complete closure validation;
  the standalone codec does not resolve the target ID.
- `REC_DAG`: `root`, followed by zero or more `name, node_id` pairs.
- `REC_TREE`: zero or more `name, dag_id` pairs.
- `REC_COMMIT`: `tree`, followed by zero or more parent commit IDs.

## Integrity results

`txn_check_integrity(txn)` returns a dict with these nine keys and integer counts:
`refs`, `broken_refs`, `invalid_entries`, `invalid_objects`, `reachable_objects`,
`broken_reachable_edges`, `broken_unreachable_edges`, `intact_unreachable_objects`,
and `broken_unreachable_objects`. A completed scan returns findings even when
there is damage; it is not a Boolean cleanliness check.

`txn_check_integrity(txn, True)` returns `(report_dict, unreachable_list)` instead.
Each list item is `(record_type, id)` for one intact unreachable object, with an
integer type tag and copied 16-byte ID; list order is unspecified. No Python
callback is accepted. The result owns all its data independently of the handles.
The scan does not write or end the transaction and requires read mode, including
when the caller omits unreachable objects. See the [native integrity
contract](repository.md#snapshot-integrity-and-reachability) for counter meanings
and snapshot qualifications.

## Structured-data binding

`core.structured_canonicalize(data, require_canonical=False,
maximum=core.STRUCTURED_MAX_SIZE)` accepts JSON `bytes` and returns owned canonical
ASCII `bytes`. `require_canonical` is an exact bool; `maximum` is an exact int
in `1..STRUCTURED_MAX_SIZE`, applying to both input and output. `STRUCTURED_MAX_SIZE`
is 16 MiB; `STRUCTURED_MAX_DEPTH` is 64.

`core.structured_encode(value, maximum=core.STRUCTURED_MAX_SIZE)` converts host
values and calls the same native canonicalizer. Supported values are `None`,
exact bool/int/float, Unicode strings, exact list/tuple, and exact dict with
string keys. No numeric/key coercion or user serialization callback runs.
Arbitrary integers use chunked decimal host conversion without changing CPython's
process-global integer-string digit limit. Native JSON float semantics differ
from datum F64 canonicalization: JSON preserves `-0.0` and rejects nonfinite values.

`core.structured_target(backend, data, require_canonical=False)` accepts backend
and JSON `bytes`, returning canonical target bytes under the fixed 4096-byte
[native target rules](structured.md#remote-target-rules). All three calls perform
no IO or transaction and retain no borrowed input. Service failures raise
`core.Error` with the existing service diagnostics; host-conversion failures use
`TypeError`, `ValueError`, `UnicodeError`, `OverflowError` or `MemoryError`.

Shared `_sync_files.encoded` delegates host conversion/canonicalization to C;
`decoded` validates strictly in C before converting canonical bytes into Python
values with stdlib JSON. `decoded(..., require_canonical=False)` explicitly permits
raw caller JSON. Saved-file reads are strict by default and classify malformed/noncanonical
stored JSON as `SyncError("integrity_error")`; user-supplied CLI batch plans and
option JSON use raw canonicalization. Other native semantic failures map to
`SyncError`, without changing saved-operation or CAS metadata shapes.

## Named remote helpers

`daggerml.remotes` is installed with zero third-party dependencies. It owns one
transaction per helper call and MUST be given a repository with no active
transaction. Names and backends are native name-profile `bytes`. Target inputs
are a `dict`, JSON `str`, or JSON `bytes`; results contain independent decoded
`dict` objects. `canonical_target(backend, target)` converts raw JSON or host
values, then delegates canonical bytes, recursive reserved-field rejection,
4096-byte input/output bounds and built-in/plugin schemas to the
[native structured target service](structured.md#remote-target-rules). Backend
remains a separate stored selector. No helper contacts an endpoint; plugin
negotiation belongs to [remote adapters](remote-adapters.md). Incremental sync
uses the same native target validation before sealing intents or opening an adapter.

| Helper | Result / behavior |
| --- | --- |
| `add_remote(repo, name, backend, target)` | Create a definition; returns `None`. |
| `get_remote(repo, name)` | `(backend_bytes, target_dict)` |
| `list_remotes(repo)` | `[(name_bytes, backend_bytes, target_dict), ...]` in key order |
| `remove_remote(repo, name, expected_backend, expected_target, *, expected_tracking=(), expected_tracking_tags=())` | Atomically prune selected tracking heads/tags and delete the expected definition; returns `None`. |
| `retarget_remote(repo, name, expected_backend, expected_target, backend, target, *, expected_tracking=(), expected_tracking_tags=())` | Atomically prune both explicit lists, delete the expected definition, and create its replacement; returns `None`. |

The combined explicit head/tag prune plan is bounded to 256 rows. The helper
converts inputs and invokes one native definition/tracking plan; it does not
implement guard comparison or prune ordering in Python.

`expected_tracking` remains an iterable of unique head
`(tracking_name_bytes, expected_id_bytes)` pairs; `expected_tracking_tags` is a
separate iterable with the same shape for tracking tags. Names can coincide
across kinds. Each ID is exactly 16 bytes; both defaults prune nothing. Every listed row
is deleted by guarded raw-ID comparison in the **same write transaction** as the
definition change; the native strict namespace guard then rejects any remaining
row. Stale tips, an intervening fetch, omitted refs, a mismatched old definition,
or another write failure leave both definition and tracking rows unchanged.
There is no automatic namespace pruning or retry. Adjacent remote names are not
affected. The comparison is value-based, not a generation/ABA guard.

Expected targets are canonicalized before bytewise comparison. Reads reject a
stored target that is noncanonical JSON or violates the helper schema with
`_sync_files.SyncError` status `integrity_error`, even though the native opaque-byte
API may accept it. Helper input errors raise `SyncError` with `invalid_argument`
or `invalid_bounds`; native failures propagate `core.Error`. Validation before
beginning a transaction does not alter the repository.

Informative example (the empty tracking namespace is checked natively):

```python
from daggerml import remotes

remotes.add_remote(repo, b"origin", b"ssh", {"host": "example.org"})
remotes.retarget_remote(repo, b"origin", b"ssh", {"host": "example.org"},
                        b"ssh", {"host": "other.example.org"})
```

## Informative example

Read the commit ID under `main` from an existing repository:

```python
from daggerml import core

repo = core.repo_open("./repo", False)
try:
    txn = core.txn_begin(repo, core.TXN_READ)
    try:
        print(core.txn_ref_get(txn, b"main").hex())
    finally:
        core.txn_abort(txn)
finally:
    core.repo_close(repo)
```

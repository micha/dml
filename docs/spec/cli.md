# Unified `dml` command

Status: implemented; installed console script and `python -m daggerml`.

## Authority boundary

This document owns the unified CLI's command syntax, selection, output and exit
contract. [Repositories](repository.md), [Python](python.md),
[incremental sync](incremental-sync.md) and [remote adapters](remote-adapters.md)
own native invariants, decoders, saved-state/transport semantics and executable
protocols. `dml` (also `python -m daggerml`) is the sole sync CLI, including
restricted `serve`. Underscored modules are private; `_incremental_sync` has no
client argument parser and rejects direct module execution. See the [compatibility policy](README.md#transfer-entry-points-and-compatibility)
for removed entry points.

Normative sections describe implemented behavior. Examples are informative.

## Global options and failures

Global options MUST precede the first subcommand:

```text
dml [-R PATH|--repo PATH] [--map-size BYTES] [--json]
    [--ssh-config FILE] [--timeout SECONDS] [--piece-budget N]
    [--pack-cache PATH] [--runtime-option KEY=JSON ...] COMMAND ...
```

- `--repo` defaults to `.` and selects that exact path. The command MUST NOT search
  parent directories or select an implicit head or remote.
- `--map-size` is explicit LMDB capacity in bytes, default 67108864 (64 MiB),
  minimum 1048576. No command grows a map or automatically retries a transaction.
  This also configures local sync/scratch opens; remote server capacity is its
  own configuration. `stats` and `compact` instead open their source read-only
  with its persisted capacity; this option does not resize or reconfigure them.
  Coordinate capacities across concurrent writable openers.
- Names use the native ASCII name profile. IDs accept exactly 32 hexadecimal
  digits and are emitted lowercase. `absent` is permitted only where stated.
- `--timeout` is finite positive seconds (default 120). Piece budgets are
  nonnegative integers; zero pauses before the first missing transfer. Exhaustion
  reports `paused`, exits 1 and retains resumable state.
- SSH configuration, deadline, piece budget and native CAS index-tail pack cache
  and repeatable unique `KEY=JSON` adapter options are ephemeral. They MUST NOT be
  stored in LMDB remote definitions or sealed `intent.json`. Options MAY change
  on explicit resume without changing the sealed endpoint or guards. Runtime JSON
  rejects duplicate members and non-finite numbers. Credentials stay external.
- Pack cache applies only to CAS-store adapters; filesystem, SSH, repository
  adapters and serve reject it. Default is `<repo>/.dml-pack-cache`; this option
  is a runtime override. Every tail is natively verified; read-only tip/list/
  lookup/receipt calls do not consult or create it. No manifest-cache alias exists.
- Piece budgets count actually transferred missing packs on packed sessions,
  missing pieces on repository sessions; index I/O and existing resumed packs
  do not consume them.
- Option abbreviations and ambiguous command variants are rejected.

Exit status is **0** on success, **1** on repository, sync, transport or integrity
failure, and **2** on usage error. A completed damaged `check` is failure even
though the native scan itself succeeded. Native errors print
`repository: STATUS` to stderr; sync/adapter errors print `sync: STATUS`, retaining
such discriminators as `invalid_state`, `integrity_error`, `paused`,
`transport_error` and `outcome_unknown`. Filesystem failures use `not_found` or
`storage_error`; interruption uses `interrupted`. Usage diagnostics contain
`invalid_argument`. No failed command emits a success result; damaged `check`
emits its report and `repository: integrity_error`.

Read-only commands MUST NOT start a write transaction or change repository
contents. Opening LMDB still uses its ordinary lock file and is not a
filesystem-read-only environment. `staging` and `state` are exceptions: their
filesystem administration does not open LMDB or touch its data/lock files at all. Remote `tip` and `ls-remote` do not stage or
publish. Lookup is read-only for saved state and receiver metadata. `serve` is a
binary protocol endpoint, not ordinary JSON/text CLI output, and rejects `--json`.
`completion` emits shell source rather than ordinary output and also rejects
`--json`.

## Static shell completion

```text
completion bash
```

`dml completion bash` emits a standalone, sourceable Bash script and exits 0.
Generation derives commands, nested subcommands, options, option arities and fixed
choices from the same argparse tree as command execution. Path arguments carry
explicit file/directory completion metadata in that tree. There is no separately
maintained command list. Bash is the only accepted shell; missing/unknown shells,
extra operands and global `--json` are usage errors (exit 2, no stdout).

Generation does not open a repository or contact an endpoint. As with help,
syntactically accepted global options do not trigger ordinary semantic validation
or runtime behavior. For example, a nonexistent `--repo` or unused runtime JSON
cannot cause generation to access that path or decode that JSON.

The script registers completion for `dml`. Full completion, including shell-safe
paths, requires Bash 4.3 or newer with the `compopt` builtin enabled. Older Bash
(including macOS's system Bash 3.2), or Bash without `compopt`, still completes
commands, options and fixed choices, but silently omits path matches. Informative usage:

```bash
source <(dml completion bash)
# Alternatively, generate once and source the saved script in later shells:
dml completion bash > ~/.dml-completion.bash
source ~/.dml-completion.bash
```

On Tab, the script uses only Bash builtins and local filename expansion. It MUST
NOT run `dml`, Python, external commands, repository/remote/ref discovery or
network lookups, or evaluate words from the command line as shell code. It offers
nested commands, context-specific options, fixed choices and annotated local
file/directory paths. Global options are offered only before the first command;
option values, including `-R`/`--repo` paths and multiword options, are consumed
before recognizing subsequent commands. Attached `--option=value` and `-Rpath`
forms are supported. Simple safe path words remain unquoted; other paths receive
shell escaping or quoting. Repeated Tabs on ambiguous paths do not accumulate
quoting and can list candidates. Home-relative paths keep `~/` only at the unquoted
start of a separate word; otherwise completions use shell-safe absolute paths so
Bash passes the intended path. `--` stops option suggestions in the current command.
Repository names, refs, IDs, remote labels, backend names and other unconstrained
values are not discovered or guessed. Completion is assistance, not semantic
validation of mutually exclusive modes or publication guards. Regenerate a saved
script after upgrading to refresh its static grammar.

## Local administration

```text
version
init PATH
schema
stats
check [--unreachable]
gc
compact DEST
staging inspect
staging cleanup --expected TOKEN --quiescent
state inspect PATH
state cleanup PATH --expected TOKEN [--include-unresolved]
heads
ref get NAME
ref create NAME COMMIT_ID
ref update NAME COMMIT_ID --expected ID
ref delete NAME [--ref-kind head|tag] --expected ID
tracking list [REMOTE]
tracking get REMOTE NAME
tracking delete REMOTE NAME --expected ID
apply REMOTE TRACKING_REF --inspected COMMIT_ID HEAD --expected ID|absent
```

`version` reports library and package versions without opening a repository.
`init` calls `repo_open(PATH, True)`; it is not recursive and never replaces an
unrelated directory. `schema` reports `repo_schema`.

`check` uses one read transaction and reports all nine native counters. With
`--unreachable` it also emits each intact unreachable object's type and ID,
sorted by textual type then ID. Nonzero `broken_refs`, `invalid_entries`,
`invalid_objects`, `broken_reachable_edges`, `broken_unreachable_edges` or
`broken_unreachable_objects` means exit 1. Intact unreachable objects alone are
not damage. `gc` explicitly collects and commits in one write transaction; its
removed count is emitted only after successful commit. It never compacts LMDB
or deletes external files.

`heads` and `tracking list` enumerate raw tips in lexicographic storage-key order,
including correctly sized dangling targets. `get` validates its selected target.
Ref create never overwrites. Update checks the raw current target against
`--expected` and updates in the **same write transaction**; mismatch returns
`invalid_state` with rollback. An explicitly guarded dangling head can be
repaired. Deletes use native expected-ID deletion, including for dangling tips.
The CLI's `tracking` commands and `--tracking` selections remain **head-only**;
there is no tracking create/update CLI. Default guarded fetch receives tracking
heads; explicit `fetch --ref-kind tag` receives only tracking tags.
Offline tracking tags are inspected/pruned through the native/Python APIs, not
silently treated as heads. `tracking` always requires an explicit unambiguous subcommand.

`apply` delegates to `repo_apply_tracking`: the inspected tracking ID and expected
local head are checked together with all-parent fast-forward validation. Fetch
and inspection never implicitly apply. Explicit merging uses the separate commands
below. `prepare` and one-shot `push` accept `--force` for heads only, requiring
an exact non-absent `--expected` lease. This relaxes ancestry only and negotiates
`force_push` before capture; it never bypasses structural validation or CAS.
Saved-state execution cannot override force mode. Neither operation automatically retries.

## Guarded merge and pull

```text
merge HEAD (SOURCE_HEAD | --tag NAME | --tracking REMOTE NAME | --commit ID)
      [--ff-only | --strict] [--expected ID]
pull REMOTE REF [--into HEAD] [--ff-only | --merge] [--strict]
     [--expected ID] [--state DIR]
```

`merge` selects one existing destination head and one pinned local source snapshot.
Source selectors are mutually exclusive; tags and tracking heads are not inferred
from IDs. No endpoint is contacted. It uses the same native plan/apply service as
[Head.merge](python.md#guarded-local-merge): bounded iterative all-parent validation,
genuine LCAs, default all-LCAs-consensus `-X ours`, strict fail-closed three-way
merging, and ordered `(ours, theirs)` parents on divergent success. `--ff-only`
rejects divergence; `--strict` selects strict merging and cannot be combined with
`--ff-only`.

The destination guard is the supplied `--expected` commit ID, or the head inspected
before merging. Every path, including an equal/ancestor no-op, compares that exact
ID before analysis history access and rechecks the original guard during apply,
within the same native write transaction as publication. A changed or deleted
head rejects with `invalid_state`; merge-policy rejection also uses `invalid_state`.
Neither failure writes objects or changes the destination. No lock-free progress,
generation guard or automatic retry is promised.

`pull` pins the destination before IO, fetches the selected remote **head** into
its same-name tracking head, then invokes that shared guarded merge. `--into`
defaults to `REF` and must name an existing local head. Fast-forward-only is the
default; `--merge` permits default `-X ours` divergence, while `--strict` permits
strict divergence. `--ff-only --strict` is a usage error. Fetch uses the pinned
named remote definition and original tracking expectation. On stale local head or
merge conflict, the successfully fetched tracking head remains updated, the local
head remains unchanged, and the command exits 1 without success stdout.

`--state` retains the fetch's sealed operation state; omitted state uses the
porcelain's owned temporary directory. A paused/unknown fetch is never merged;
its retained state path is printed to stderr. Explicit `resume` validates the
saved physical repository and original named-definition pin and completes only
that saved fetch, not the later merge. A removed/retargeted definition rejects;
there is no downgrade to an unguarded tracking receive. After inspection use
`merge HEAD --tracking REMOTE REF` to apply its pinned snapshot.
No native transaction spans endpoint IO. Successful JSON for either command is
exactly `{"head":<name>,"outcome":<noop|fast_forward|merged>,"old":<ID>,"new":<ID>,"parents":[<ordered IDs>]}`;
`parents` describes the resulting commit, including on no-op and fast-forward.

## Atomic multi-ref synchronization

```text
push-batch REMOTE (--plan JSON_FILE | --update JSON_DESCRIPTOR [...])
           --operation-id OP --state DIR
fetch REMOTE --all --state DIR
```

`push-batch` accepts a JSON array from `--plan` or repeatable explicit JSON
`--update` descriptors, never both. Each descriptor has exactly
`{"kind":"head"|"tag","name":NAME,"op":"put"|"force_put"|"delete","expected":ID|null,"target":ID|null}`.
The [atomic batch contract](incremental-sync.md#atomic-typed-batches) owns guards,
1–256 unique typed destinations, create-only tags, exact-lease head force,
DMLL v1 union capture and one receipt. Local plan validation precedes endpoint IO;
invalid plans are usage errors. `atomic_batch` is negotiated before fresh state
or capture. Explicit plan IDs are lowercase; null is absence, not a blind guard.

One remote transaction/CAS publishes every update or none. `push-batch` is an
explicit low-level plan: it does not advance local tracking. `fetch --all` instead
pins the named definition and all local tracking expectations, selects all remote
heads/tags (at most 256), and receives them in one native writer after clean source
close. It never moves local heads/tags or prunes missing tracking. Its empty case
still validates the definition. `--all` rejects per-ref selectors/IDs/guards.

Both return `{"heads":{NAME:ID},"tags":{NAME:ID}}`, omitting delete descriptors.
Caller state is retained; `lookup` and explicit `resume` accept batch state and
return the same shape. Bound all-fetch/porcelain resume checks its saved local
physical identity and original remote definition rather than downgrading to a
raw receive. One failed close or ambiguous write reports `outcome_unknown`, with
no success stdout or automatic retry. Historical batch lookup does not require
source/payload access. Remote publication and local tracking remain separate
atomic boundaries, not one distributed transaction.

Installed single/batch `push`, `fetch`, `pull`'s fetch, and saved `resume` share
one native synchronization action interpreter, including native CAS publication.
Only native `LOCAL_READY` authorizes receiving mutation or guarded local
integration; only post-commit `INTEGRATED` records local completion. Explicit
low-level push plans retain their no-local-tracking behavior.

## Repository statistics and compact copies

`stats` uses one read transaction and emits the 25 numeric
[repository statistics fields](repository.md#repository-statistics). Tree and
key-family counters describe that transaction; environment capacity, high-water
and reader-slot observations have the separately documented scope. Counts are
not an integrity verdict or a prediction of reclaimable bytes. Use `check` for
integrity and reachability.

`compact DEST` delegates to [explicit native compaction](repository.md#explicit-compaction)
without starting a caller transaction. It creates a separate validated compact
copy in a new or empty local directory and emits its absolute `path` only after
success. It preserves intact unreachable objects and repository metadata; it
never runs `gc`, replaces the source, grows a map, copies external sync state,
or contacts a remote. It is not a migration of receiver identity or resumable
operation state. Occupied paths, source aliases and incremental-sync
sidecar paths are rejected. No in-place, force, automatic cleanup, or replacement
option exists. Filesystem path entries must remain trusted and stable as
specified by the native contract; ordinary concurrent source commits are allowed,
so the copy need not be the latest state when the command returns. Replacement
is a separate offline operator procedure after closing every process's handles.

Both commands open source `data.mdb` read-only, including on Windows; normal
LMDB reader locking can still create or update `lock.mdb`. `compact` writes only
its explicit destination. Neither command initializes a missing repository.

## Caller-state inspection and cleanup

```text
dml --json state inspect PATH
dml --json state cleanup PATH --expected TOKEN [--include-unresolved]
```

These commands operate offline on one saved `--state` directory or a parent of
saved-state directories. They do not open the selected `--repo`, contact a remote,
look up receipts, or retry an operation. Transport runtime options, piece budgets
and pack caches reject as usage errors. State and sidecar cleanup are separate;
see the [owning classification and safety contract](python.md#caller-state-inspection-and-cleanup).

`inspect` exits **0** even when entries are corrupt or foreign. JSON contains
`profile: "dml-caller-state-admin-v1"`, absolute `path`, `entries`, `token`,
`cleanup_allowed` and zero `removed_states`/`removed_files`/`removed_bytes`.
Each entry contains `path`, `classification`, optional `action`, wire `profile`,
`operation_id`, and path/reason `issues`. Classifications are `completed`,
`pre_mutation_failed`, `paused`, `outcome_unknown`, or `corrupt_or_foreign`.
Unknown files/directories and links remain untouched; any corrupt/foreign entry
makes `token` null and blocks the whole cleanup.

`cleanup` requires the exact lowercase 64-hex inspection token and rescans full
identity/content before deletion. Default cleanup requires every entry completed
or proven pre-mutation-failed. A paused or unknown operation requires explicit
`--include-unresolved`, which relinquishes recovery evidence, not cancellation or
proof of failure. Missing/malformed tokens are usage exit **2**; stale tokens,
unacknowledged unresolved states, and any corrupt/foreign entry return
`sync: invalid_state`, exit **1**, without deleting anything. Success emits the
same inspected report with removal counts (zero for an empty parent), removing a single state or
leaving an emptied parent. **Stop all state users first.** Partial OS failure may
leave a subset; reinspect, never retry the old token. Missing envelope evidence
after partial deletion blocks automatic cleanup and requires operator investigation.

## External staging inspection and cleanup

```text
dml -R REPO --json staging inspect [--remote REMOTE]
dml -R REPO --json staging cleanup [--remote REMOTE] --expected TOKEN --quiescent
```

These commands select the exact local repository's sidecar, or with `--remote`
the named native endpoint's `.dml-incremental-sync-v1`, never caller `--state`.
The sidecar operation does not open LMDB; resolving a named remote and negotiating
its identity may do so. Remote SSH/repository adapters require `staging_admin`;
missing grants and CAS stores return `unsupported_profile`. Filesystem self-targets
reject. `--pack-cache` and `--piece-budget` are usage errors; `--ssh-config`
and adapter runtime options are allowed only for remote staging. There is no
force, age-based or automatic cleanup form. See the authoritative
[staging scope, closed temporary grammar and containment contract](incremental-sync.md#external-staging-administration).

**Stop all sidecar users before cleanup**, including restricted-SSH service
sessions and adapter processes. The required `--quiescent` flag asserts that
this is done and paths will remain trusted/stable; it does not enforce a lock or
detect active processes. Local filesystem fetches can reconstruct absent staging
from the exact retained native selection; SSH/repository adapters require
[reachable-only recovery](incremental-sync.md#reachable-only-wire-fetch-recovery)
for every saved single/batch root. Unreachable selections reject; a fresh fetch
recaptures the current head. Paused filesystem/SSH pushes keep their own
caller capture and can retransmit. Mid-flight interruption can reject safely;
no partial ref publication is authorized.

`inspect` emits exactly these members (example values are informative):

```json
{"cleanup_allowed":true,"issues":[],"manifests":{"bytes":1663,"count":1},"path":"/repo/.dml-incremental-sync-v1","pieces":{"bytes":1052,"count":15},"present":true,"profile":"dml-external-staging-admin-v1","temporary":{"bytes":0,"directories":0,"files":0,"paths":[]},"token":"<64 lowercase hex digits>"}
```

`pieces` and `manifests` count only digest/header/grammar-valid completed files,
not native retained records. `temporary.paths` lists recognized top-level temporary
directories and incoming files, sorted by relative path; file/directory counters
include their recognized descendants. Logical byte counters include files only.
`issues` is sorted by relative `path` then `reason`, where `.` denotes the sidecar
root and separators are `/`. Reasons are `unexpected`, `malformed`, `hardlink`,
`symlink`, `reparse` or `unreadable`. Unsafe directories are opaque. A complete
inspection with issues still exits **0**, but `cleanup_allowed` is false and
`token` is JSON null. This is an inventory finding, not an integrity verdict.
An unstable scan or inaccessible directory can instead fail without stdout.
Absent staging reports `present:false`, zero counters, empty arrays and a token;
inspection never creates the sidecar.

`cleanup` requires the exact safe inspection token, a lowercase 64-hex digest,
and a new full inspection scan. A stale or mismatched token, or unsafe current
inventory, returns `sync: invalid_state` (exit **1**) before any deletion. Missing
`--expected`, missing `--quiescent`, malformed token or extra selectors are usage
exit **2**. After successful removal, it emits exactly:

```json
{"path":"/repo/.dml-incremental-sync-v1","removed_bytes":2715,"removed_directories":0,"removed_files":16}
```

Only recognized files and empty temporary directories are removed; permanent
sidecar directories remain. Counts describe this completed invocation, not a
guarantee of allocated disk space reclaimed. An unchanged empty/absent sidecar
can succeed with zero removals. Filesystem errors return `repository: storage_error`
(or `not_found`); observed path changes use `sync: invalid_state`; interruption
uses `sync: interrupted`, all exit **1** with no success stdout. These failures
may follow **partial deletion**, with no rollback/retry: inspect again and supply
the new token. Windows open handles are not forcibly closed or bypassed.

Neither command changes receipt history or requires source/payload access for
subsequent ambiguous-outcome `lookup`. Keep the sealed caller state until its
outcome is resolved. The separate [receipt prune](#push-receipt-inspection-and-guarded-pruning)
command deliberately relinquishes historical acknowledgement; staging cleanup
does not.

## Remote native garbage collection

```text
dml -R REPO --json gc --remote REMOTE --inspect
dml -R REPO --json gc --remote REMOTE --collect
```

`--inspect` dispatches by endpoint mode. Native filesystem/SSH/repository modes
return exactly `{report,stats,clean}`: all nine integrity counters and 25 native
statistics from one read transaction. Inspection reports damage without collecting.
`--collect` explicitly requests one integrity-checked native collection transaction
and returns `{removed:N}` only after commit. SSH/repository endpoints require
`native_gc`; missing privilege is `unsupported_profile`, never a CAS or local
fallback. Integrity damage blocks collection without partial changes. Native
receipts do not retain objects, including batch receipts.

Native collection rejects CAS `--expected` / `--quiescent` guards; CAS collection
rejects `--collect`. Bare remote `gc` is a usage error: choose inspection or the
mode's explicit execution form. Filesystem self-targets reject. Local bare `gc`
is unchanged. `--ssh-config`, runtime options and timeout are permitted for native
remotes; pack cache and piece budget are not. No remote command changes local
refs/tracking. Read/close failure is `transport_error`; from the first attempted
mutation write through clean close it is `outcome_unknown`, with no automatic
retry or success stdout. See the
[native maintenance contract](incremental-sync.md#remote-native-maintenance).

## Online remote CAS repack

```text
dml [-R REPO] [--pack-cache PATH] [--timeout SECONDS]
    [--runtime-option KEY=JSON ...] [--json] repack --remote NAME
```

The named endpoint must be packed CAS; repository endpoints reject
`unsupported_profile`. Repack delegates [native policy](cas.md#online-repack),
changes only the remote packs map through at most one original-ETag CAS and
never deletes physical objects. It needs no quiescence or DeleteObject grant;
old-metadata readers survive. A stale ETag fails without refreshing or retrying.
An unchanged catalog makes zero CAS calls. Default cache is the local repository's
`.dml-pack-cache`; explicit cache/deadline/adapter options are runtime-only.
`--piece-budget`, `--ssh-config`, saved-state operands and `--quiescent` are not
accepted. No local records or refs are changed. Success is reported only after
clean adapter close/native finish, not from counters or a provisional CAS reply.

JSON result has integer `kept_packs,replaced_packs,new_packs` and Boolean
`attempted,published,unknown,terminal,closed`, copied from native observations.
Kept/replaced count original catalog rows retained/removed; new counts final
rows absent from the original. No-op has attempted=false and published=false.

## Guarded remote CAS garbage collection

```text
dml -R REPO --json gc --remote REMOTE --inspect [--deep]
dml -R REPO --json gc --remote REMOTE --expected TOKEN --quiescent [--deep]
```

Bare `gc` remains local native collection. This form selects a named CAS-store
endpoint once; native endpoints use the separate explicit form above. Older CAS
adapters without both optional collection IO capabilities reject. Neither command changes local
heads/tracking/remote definitions or caller-owned state. Inspection never deletes,
initializes metadata or writes a durable pack cache.

`--inspect` is mutually exclusive with execution guards. Execution requires both
an exact lowercase 64-hex `--expected` token from a safe inspection and explicit
`--quiescent`; missing/malformed guards, mixed forms or remote-only flags without
`--remote` are usage exit **2** before endpoint access. `--pack-cache` and
`--piece-budget` are rejected for remote GC. Adapter runtime
options and the session `--timeout` remain available; `--map-size` bounds each
scratch native closure validation. There is no force, automatic, age-based,
unconditional or all-remotes form. Stop every namespace user as required by the
[retention/quiescence contract](incremental-sync.md#explicit-cas-garbage-collection).

Successful inspection has exactly these fields (values are informative):

```json
{"collectible":true,"deep":false,"foreign_count":0,"foreign_keys":[],"foreign_keys_truncated":false,"heads":1,"live":{"bytes":2000,"count":6},"metadata_etag":"\"opaque-etag\"","profile":"dml-cas-gc-v1","receipts":1,"tags":0,"target":{"backend":"plugin","label":"example"},"token":"<64 lowercase hex>","unreachable":{"bytes":100,"count":2}}
```

`live` and `unreachable` count distinct pack keys and logical bytes, excluding
metadata/foreign names. Every catalogued pack is live; receipts retain zero packs.
Default inspection validates indexes, roots, checksum/size HEAD and stable complete
listing, not complete closure. `--deep` independently checks every body and full
head/tag closure. Depth is part of the token and collection must match it.
Native repository/local GC rejects deep. `foreign_count` counts
all unrecognized/malformed key names; `foreign_keys` is the first at most **128**
in UTF-8 byte order, with `foreign_keys_truncated` indicating omitted findings.
A complete foreign-key inspection exits **0**, but `collectible:false` and
`token:null` prevent execution. The token binds target, metadata ETag/content and
the full ordered namespace including sizes and the requested depth, not only
the reported sample.
An initialized empty store has zero counters and a valid token; absent metadata
is `not_found` (exit **1**, no stdout), never an empty-store report. Invalid
metadata, catalogued packs/indexes or roots fail closed; deep also rejects
broken closure. A changing scan or malformed
pagination may instead reject without a report.

Execution repeats the entire scan and live validation before deleting anything.
Stale token, foreign keys or observed metadata ETag drift/disappearance yield
`invalid_state` (exit **1**); initial metadata absence is `not_found`. It never
adopts a newer guard. Successful completion and clean adapter close emit exactly:

```json
{"metadata_etag":"\"opaque-etag\"","removed":2,"removed_bytes":100}
```

`removed` counts acknowledged eligible one-key deletion calls; `removed_bytes`
sums their inspected logical lengths, not physical/billed storage reclaimed.
A validated empty sweep succeeds with zero removals. Service permission denial
can be `write_rejected`; ambiguous deletion/timeout/framing/close/exit after any
delete was attempted is `outcome_unknown`. Errors are exit **1** with **no success
stdout/counts**, even after partial deletion. There is no rollback or hidden
retry: reinspect while quiescent and supply the new exact token. The shared
[validation/IO contract](remote-adapters.md#shared-repository-authority) owns
integrity checks and the immutable-key deletion whitelist; `metadata.json` is
never a deletion operand.

## Guarded remote head deletion

```text
ref delete NAME [--remote REMOTE] [--ref-kind head|tag] --expected ID
```

`--ref-kind` defaults to `head` and selects only the named kind, locally or remotely.
Tag deletion never falls back to head deletion, including for equal names/IDs.
Local tag deletion uses `txn_tag_delete_expected` in one write transaction and
supports exact-ID deletion of dangling tags. No local tag create/update form is
added. The expected ID MUST be exactly 32 lowercase hexadecimal digits for both
kinds and both destinations; `absent`, uppercase, missing or malformed guards are
usage exit 2 before repository/endpoint access.

`--remote` is accepted only by `ref delete`. The named endpoint is resolved once
and negotiated, without changing any local head, tag, tracking ref or remote
definition. Filesystem targets aliasing the selected local `data.mdb` reject
with `invalid_argument` before endpoint access, rather than deleting local refs
through a self-remote.

Filesystem, restricted SSH and executable repository adapters advertising
`head_delete` (heads) or `tag_delete` (tags), and shared CAS stores support this
explicit operation. Missing optional capability is `unsupported_profile` before
deletion, never an unconditional or cross-kind fallback.
Successful head JSON is exactly `{"remote":<name>,"name":<head>,"id":<deleted ID>}`;
tag JSON additionally includes `"ref_kind":"tag"`. Both are canonically sorted
on stdout and emitted only after committed deletion and clean remote close.
Success is exit 0; missing selected ref is `not_found`, changed selected ref is
`invalid_state`, and a definite lost CAS can be `conflict` (exit 1, no stdout).
After the first attempted mutation, framing/timeout/close/exit failures are
`outcome_unknown`, also exit 1 with no stdout and no retry. Inspect explicitly,
never infer success or retry with a replacement guard.

Deletion does not collect objects, prune receipts, cancel publication or remove
local tracking. Receipt lookup remains historical acknowledgement, not a current
head query. For concurrency, exact-ID/ABA limits and native ownership see
[guarded remote head deletion](incremental-sync.md#guarded-remote-head-deletion);
for CAS pin preservation see [adapter authority](remote-adapters.md#guarded-head-deletion).

## Push receipt inspection and guarded pruning

```text
receipt list [--remote REMOTE]
receipt inspect OPERATION_ID [--remote REMOTE]
receipt prune OPERATION_ID [--remote REMOTE] --expected TOKEN
receipt prune [--remote REMOTE] --older-than DURATION
receipt ttl --remote REMOTE DURATION|off
```

Without `--remote`, these operate on the exact local repository. With it, the
named endpoint is resolved once and negotiated; filesystem, restricted SSH,
repository adapters advertising `push_receipts`, and CAS stores are supported.
Missing optional support returns `unsupported_profile`, never a fallback wipe.
List is sorted by operation ID. List/inspect read historical metadata only: they
neither stage payload nor certify current heads, graph integrity or retention.

Every native and CAS inspection has exactly `profile: "dml-push-receipt-v1"`,
`operation_id`, `created_at` (uint64 UTC epoch seconds), `updates`,
`updates_sha256`, `roots`, `stream_sha256`, `token`. Updates contain explicit
`kind,name,op,expected,target`, canonically sorted heads before tags and then by
ASCII name; absent IDs are JSON null. Roots are sorted unique non-null targets.
Single, batch, mixed and delete-only publications use this same schema, without
scalar or implicit-head aliases. Native code validates descriptors and their
digest; [receipt metadata](repository.md#push-receipt-metadata) owns the encoding.
The lowercase-hex token is the complete validated native DMLP v1 value or
canonical timestamped CAS stored JSON; it is not a root, hash or operation ID.
Treat it as endpoint-specific. Prune requires that exact inspected token and
compares/deletes atomically. It never changes heads, objects, immutable staging
or neighboring receipts. Complete list replies are bounded to 10 MiB and reject
rather than return partial success.
Tokens are bounded to 512 KiB of lowercase hexadecimal text. There is no force or
unconditional exact-row deletion form. `--older-than` instead explicitly removes
all receipts at or before `now - duration`; it cannot be mixed with an operation
ID or `--expected`. Durations are strictly positive `<N>s|m|h|d` values.
`receipt ttl` configures CAS `receipt_ttl_seconds` (or null for `off`); native
SSH administrators use `serve REPO_PATH --receipt-ttl DURATION`. TTL defaults off.
See [expiry semantics](incremental-sync.md#guarded-force-push-and-receipt-expiry). CAS deletion shrinks bounded
metadata but releases no pack/object retention; packed and native receipts
retain zero objects. Packed inspection has `stream_sha256:null` and the native
descriptor digest, never a manufactured stream hash.
Native ownership and statuses are defined in
[receipt metadata](repository.md#push-receipt-inspection-and-guarded-pruning).

**Pruning permanently relinquishes historical acknowledgement.** Recover and
quiesce ambiguous/in-flight pushes first. Prune does not cancel publication;
absence afterward is not proof that a push failed. Operation IDs MUST remain
permanently unique even after pruning. No tombstones or generation guards exist;
identical-byte delete/recreate is indistinguishable. Explicit retry after pruning
may fail under the original head guard, or recreate an acknowledgement if that
original publication is still admissible; it is not historical recovery.

Missing inspection/deletion returns `not_found`; a valid mismatched token returns
`invalid_state`; malformed stored metadata returns `integrity_error`. Malformed
CLI token syntax or an omitted guard is usage exit 2. Definite CAS conflict returns
`conflict` without hidden resubmission. Once remote prune might have been sent,
framing/timeout/failed-close errors return `outcome_unknown` (exit 1, no success
stdout). Inspect again explicitly: absence is not a second successful prune nor
proof which writer deleted it. Repeated completed prune returns `not_found`.

## History and object inspection

```text
log (HEAD | --tracking REMOTE NAME | --commit ID) [--all-parents] [--max-count N]
inspect {commit,tree,dag,node,datum} ID
inspect head NAME
inspect tracking REMOTE NAME
```

Log uses the [native history cursor](history.md) in one read snapshot, emits the selected commit first and walks first
parents by default. `--all-parents` uses depth-first preorder in stored parent
order, emitting shared ancestors once. Every item contains the ID, tree and
**all ordered parents**, including in first-parent mode. The default bound is
100 commits; `--max-count` accepts zero, a finite limit up to 16,777,216, or
18446744073709551615 for unbounded traversal. Zero does not read a literal root.
Traversal is iterative and detects back
edges encountered within the bound, rejecting damage rather than looping. The
bound does not promise to diagnose unvisited history; use `check` for a complete
scan. A selected missing/damaged record fails without partial stdout.

Inspect uses the public decoders, including view info, ordered parent, binding
and entry accessors and datum decode/members. It does not execute nodes, fetch
URIs or recursively expand composite datums. Head/tracking inspection resolves
the ref and emits that commit's fields, not a remote observation.

## Named remotes

```text
remote add NAME --backend BACKEND TARGET
remote list
remote show NAME
remote remove NAME [GUARDS]
remote retarget NAME --backend BACKEND TARGET [GUARDS]

TARGET = --repository PATH | --host ALIAS |
         --bucket B --prefix P --region R | --target-json JSON
GUARDS = [--prune-tracking REF=COMMIT_ID ...]
         [--expected-backend B --expected-target-json JSON]
```

Built-in target selectors MUST match the backend exactly; plugin targets require
`--target-json`. JSON is the target object **without backend**. Filesystem path
selectors become absolute without requiring the endpoint to exist; explicit JSON
must already satisfy its absolute-path schema. Targets are validated and sealed
by `daggerml.remotes`: canonical sorted-key JSON, no reserved runtime/credential
fields, no network access. See [target schemas](python.md#named-remote-helpers).

List reports definitions in name order. Show reports the definition and its local
tracking **heads** from one read snapshot, without contacting the endpoint.
Removing or retargeting MUST explicitly list every tracking head to prune with a
unique `REF=COMMIT_ID` guard. Any remaining tracking tag also blocks the operation;
explicitly prune tags through the [native/Python APIs](python.md#offline-tracking-snapshots)
first. There is no blind pruning or force option. Missing, stale, malformed or
omitted rows reject and leave definition and tracking namespace unchanged.

Expected backend and target MUST be supplied together or neither. Supplied guards
are canonicalized and byte-compared. If omitted, the current definition is read
**inside the same write transaction** that prunes and deletes it. Retarget
prunes, compare/deletes and creates the replacement atomically. This does not
contact or authenticate the new endpoint. Adjacent remote names are independent.

## Sync and saved state

```text
tip REMOTE REF
ls-remote REMOTE
prepare REMOTE REF --source-id ID --expected ID|absent --operation-id OP --state DIR
push --state DIR
push REMOTE REF --source-id ID --expected ID|absent --operation-id OP --state DIR
fetch REMOTE REF --source-id ID --expected ID|absent --state DIR
fetch REMOTE --all --state DIR
resume (--state DIR | DIR)
lookup (--state DIR | DIR)
serve REPO_PATH [--receipt-ttl DURATION] [--allow-gc] [--allow-staging-cleanup]
```

`tip`, `prepare`, one-shot `push` and `fetch` accept explicit
`--ref-kind head|tag` (default `head`). `ls-remote` additionally accepts `all`:
head/tag selection returns the existing name/ID array, while `all` adds `kind`
(`head` or `tag`) to each row, sorted by kind then name. Filesystem/restricted SSH,
explicitly typed executable repository adapters and the versioned shared CAS
orchestrator support tags. Unsupported adapters/layouts reject before state,
object capture or staging; executable capability negotiation necessarily launches
the trusted adapter. Tag pushes require `--expected absent`; a
non-absent guard is usage exit 2 before state creation. Saved-state push/resume
uses its sealed kind, never a CLI override or ID-to-name inference. Saved-state
`push --state` rejects an explicit `--ref-kind` selector as usage exit 2 before
endpoint access.

These are explicit low-level selectors, not synchronization porcelain or lazy
remote descriptors. Local `ref get/create/update`, `tracking`, `apply`,
`log --tracking` and default sync selections remain head-only. Explicit
`ref delete --ref-kind tag`
is separate from sync publication. There are no local-tag create/update commands
or tag apply.

A new operation resolves `REMOTE` from local `meta/remotes/<REMOTE>` and uses
that same name as fetch's tracking namespace. No command accepts an ad hoc sync
endpoint. `tip` observes one head, not a reservation. `ls-remote` requests
`list_heads` through filesystem, restricted SSH, repository or CAS adapters;
unsupported enumeration returns `unsupported_profile`, never guessed heads.
SSH and repository-adapter head-list replies have a 10-MiB wire bound; a server
whose complete list exceeds it reports `invalid_bounds` after clean completion.
CAS adapters retain their separate 1-MiB `metadata.json` bound. See the owning
[incremental SSH](incremental-sync.md#filesystem-and-restricted-ssh-layout) and
[adapter framing](remote-adapters.md#framing-and-lifecycle-normative) contracts.

Prepare captures the explicit immutable local source into a **new** state
directory and seals the endpoint, selection, destination guard and operation ID.
Filesystem/SSH head and tag preparation remain offline. Executable (`s3`/plugin)
head and tag prepare first negotiates capabilities to select repository versus
CAS-store mode; packed mode requires `get_range`. After local operand/target
validation, its capabilities-only child cleanly closes before source validation
or state/cache/staging creation. It makes zero metadata/payload HTTP requests;
S3 capabilities use local validation/model inspection, never S3 HTTP. No guard is
reserved. Fresh executable push uses one prepare child and one resume child.
See the [negotiation and revalidation contract](incremental-sync.md#explicit-native-tag-identity-and-compatibility).
Handshake failures are pre-mutation transport/unsupported errors, not publication
ambiguity. This is not a reservation or remote acknowledgement; push/resume
revalidates independently. No lazy-descriptor/ref lookup gains network IO.
Push consumes saved push state; the one-shot form prepares then pushes while
retaining that state. Both forms require explicit guards and never retry an
ambiguous publication automatically. Partial preparation may leave external state
for diagnosis; it is not silently overwritten or cleaned up.

Fetch checks that the explicitly selected remote kind/name still equals
`--source-id`, seals that selection and expected same-kind local tracking tip,
then receives only that guarded tracking ref. It never changes local heads/tags.
A concurrent tracking change rejects without adopting its new guard. See
[typed identity/compatibility](incremental-sync.md#explicit-native-tag-identity-and-compatibility).
Resume uses the sealed endpoint, selection, guards and receiver binding; removing
or retargeting a named remote cannot redirect an existing operation. Named fetch
state also binds the original local remote definition, which MUST still match
at guarded tracking publication. A definition change rejects without adopting
the new endpoint or weakening the local guard.

Lookup requires saved push state. It validates the intent seal and any existing
receiver binding without creating/changing binding files, loading local payload,
opening the source repository or publishing. It is useful after `outcome_unknown`
and remains possible after head advancement or payload removal. An absent receipt
is not proof that the original publication failed. Resume is a separate explicit
caller decision.

`serve --allow-gc` advertises `native_gc`; `--allow-staging-cleanup` advertises
`staging_admin`. Both default off and independently gate inspection and mutation;
unauthorized direct RPCs also reject. Routine sync always advertises
`reachable_recovery`, which grants only live-head/tag-reachable reconstruction.
These are administrator flags, never client-controlled remote paths or grants.

`serve` delegates directly to `_incremental_ssh.serve` for a fixed repository and
requires `SSH_ORIGINAL_COMMAND` to equal `dml-incremental-sync-v1` exactly. Deploy
with the [restricted OpenSSH controls](incremental-sync.md#restricted-openssh-deployment-informative),
for example `restrict,command="/opt/dml/bin/dml serve /srv/dml/project"`. There is
no shell command execution, repository selection or token downgrade in the protocol.
The external staging, native validation and zero-dependency adapter boundaries
are unchanged; no new LMDB storage family is introduced.

## JSON output schema

With global `--json`, each successful ordinary command emits exactly one ASCII
JSON value and newline (`completion` and `serve` reject this option): sorted
object keys, compact separators, no non-finite JSON
numbers. Arrays preserve the orders above. Diagnostics remain on stderr. The
following are the complete result shapes (angle names denote values, not literal
strings):

| Commands | Result |
| --- | --- |
| version | `{"library":<string>,"package":<string>}` |
| init | `{"path":<absolute string>,"schema":<integer>}` |
| schema | `{"schema":<integer>}` |
| stats | object of the 25 [native statistics fields](repository.md#repository-statistics), each an integer |
| compact | `{"path":<absolute destination string>}` |
| check | `{"report":<nine-counter object>}`; with flag also `"unreachable":[{"type":<type>,"id":<ID>},...]` |
| repack --remote | [native repack info mapping](#online-remote-cas-repack) |
| gc (local) | `{"removed":<integer>}` |
| gc --remote --inspect | [CAS GC inspection object](#guarded-remote-cas-garbage-collection) |
| gc --remote --expected --quiescent | `{"metadata_etag":<quoted opaque ETag>,"removed":<integer>,"removed_bytes":<integer>}` |
| receipt list | array of receipt inspection records (above) |
| receipt inspect | one receipt inspection record |
| receipt prune | `{"operation_id":<name>}` after guarded deletion; `{"removed":<count>}` for age pruning |
| receipt ttl | `{"receipt_ttl_seconds":<positive seconds or null>}` |
| state inspect / cleanup | caller-state report and removal counts [above](#caller-state-inspection-and-cleanup) |
| heads, ls-remote (head/tag) | `[{"name":<name>,"id":<ID>},...]` |
| ls-remote --ref-kind all | `[{"kind":<head or tag>,"name":<name>,"id":<ID>},...]` |
| ref get/create/update/delete (local head) | `{"name":<name>,"id":<ID>}` (deleted ID for delete) |
| ref delete --ref-kind tag (local) | `{"name":<name>,"id":<deleted ID>,"ref_kind":"tag"}` |
| ref delete --remote | `{"remote":<name>,"name":<name>,"id":<deleted ID>}`; tags additionally include `"ref_kind":"tag"` |
| tracking list | `[{"remote":<name>,"name":<name>,"id":<ID>},...]` |
| tracking get/delete | `{"remote":<name>,"name":<name>,"id":<ID>}` |
| apply | `{"head":<name>,"id":<inspected ID>}` |
| merge, pull | `{"head":<name>,"outcome":<noop or fast_forward or merged>,"old":<ID>,"new":<ID>,"parents":[<ordered IDs>]}` |
| log | array of commit inspection objects |
| remote list | array of definition objects |
| remote add/retarget | `{"name":<name>,"backend":<name>,"target":<object>}` |
| remote show | definition object plus `"tracking":` tracking-list array |
| remote remove | `{"name":<name>}` |
| tip/prepare/push/fetch/resume/lookup (single-ref) | `{"id":<ID>}` |
| push-batch, fetch --all, batch resume/lookup | `{"heads":{<name>:<ID>,...},"tags":{<name>:<ID>,...}}` |

The nine-counter object has exactly `refs`, `broken_refs`, `invalid_entries`,
`invalid_objects`, `reachable_objects`, `broken_reachable_edges`,
`broken_unreachable_edges`, `intact_unreachable_objects`,
`broken_unreachable_objects`, all nonnegative integers.

Inspection objects always have `id` and `type` (`commit`, `tree`, `dag`, `node`,
`datum`), plus:

| Type | Additional fields |
| --- | --- |
| commit | `tree`: ID; `parents`: ordered ID array |
| tree | `entries`: array of `{"name":<name>,"dag":<ID>}` |
| dag | `root`: node ID; `bindings`: array of `{"name":<name>,"node":<ID>}` |
| node | `kind`: `literal` or `error` with `datum`: ID, or `subdag` with `dag`: ID |
| datum | `kind`, `payload_hex` (canonical payload bytes), `value` as below |

Head inspection adds `name`; tracking inspection adds `remote` and `name`.
Datum kinds are lowercase `null`, `bool`, `i64`, `f64`, `bytes`, `string`, `uri`,
`list`, `set`, `map`, `error`, `multiset`. Values are JSON null/Boolean/integer/finite number/string as
applicable; nonfinite F64 values are strings `nan`, `infinity`, `-infinity`.
BYTES uses `{"hex":<lowercase hex>}`. LIST/SET/MULTISET use ID arrays in native
order, including MULTISET repetitions;
MAP uses arrays of `[key_ID,value_ID]` pairs in native key order; ERROR uses its
single target datum ID as a lowercase hex string. Arbitrary binary
bytes never depend on terminal encoding. Text mode is readable line-based output,
not a stable machine-parsing schema; use `--json` for automation.

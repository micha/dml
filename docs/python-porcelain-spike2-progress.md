# Python porcelain Spike 2 milestone progress

Status: M1 local tags and M2 typed tracking implementation, evidence and cumulative
continuation handoff. M3–M6 below remain direction, not implemented contracts or validation.

## Authority boundary

This document owns Spike 2 milestone scope, implementation seams, evidence and
continuation notes. [Local repository](spec/repository.md) and
[Python APIs](spec/python.md#local-python-porcelain) own implemented contracts.
The [API sketch](python-porcelain-sketch.md) is non-normative. Preserve the
[Spike 1 evidence](python-porcelain-spike1-progress.md) and its unmerged draft;
none of that evidence substitutes for fresh Spike 2 gates.

## Agreed sequential roadmap

Each milestone uses a fresh team, a separately reviewed and merged PR, and fresh
validation of its actual sources. Each team stops after its milestone; the next
team begins from verified merged interfaces, not inherited passing results.

1. **M1 — native local tags and Python mapping:** `refs/tags/<name>` create,
   get, list and expected-ID delete; full native retention/maintenance integration;
   thin installed binding primitives and immutable `repo.refs.tags` snapshots
   with explicit tag-origin identity.
2. **M2 — typed tracking:** distinct head/tag tracking namespaces, guarded
   tracking advancement for already-local commits, offline tracking porcelain and
   explicit pruning. Preserve head-only compatibility and fail-closed guards.
3. **M3 — filesystem/SSH tag transport:** typed tag push/fetch over native
   filesystem and restricted SSH paths, without silently treating tags as heads.
4. **M4 — executable/CAS tag synchronization:** adapter/CAS synchronization,
   tag retention and metadata integration with explicit safe publication guards.
5. **M5 — typed remote descriptors:** descriptor CRUD and lazy remote handles;
   runtime/credential options remain external, no implicit network IO on lookup.
6. **M6 — sync porcelain and audit:** guarded push/fetch/pull, `SyncOperation`
   lifecycle/recovery, complete sketch acceptance audit and an actual full-Spike-2
   smoke. Earlier milestone smokes must not claim that full acceptance.

Execution/`func`, closure/reuse and maintenance/history porcelain remain Spike 3,
not this roadmap's scope. Existing native maintenance remains available.

## M1 implementation seams

- Native `dml_txn_tag_create/get/list/delete_expected` address only local tags.
  Existing `dml_txn_ref_*` remains head-only. No update, force or implicit authoring
  operation is added. Names, status/output rules and transaction lifetime follow
  existing native refs. Tags are full history/object retention roots and have a
  separate `dml_repo_stats.tags` key-family count.
- Installed `core.txn_tag_create/get/list/delete_expected` are thin positional
  bindings. `repo.refs.tags` mirrors local-head mapping conventions but returns
  immutable `Commit`s, never authoring `Head`s. Assignment accepts same-Repository
  `Head`/`Commit` only, creates once, and rejects even an identical existing tip.
  `del`/`pop` read and expected-delete in one write transaction.
- `Commit.tag_name` is an observed local tag origin (`str`) on tag lookup/pop and
  `None` on ordinary snapshots, parent wrappers and head snapshots. It is not part
  of commit equality/hash and is never reverse-inferred from an ID. Two tags
  pointing to the same ID retain their own names. Deleting/recreating a tag does
  not refresh an earlier snapshot or origin. Head adoption clears origin. This
  supplies the future `origin.push(repo.refs.tags['v0'])` selection seam without
  installing push or making a snapshot a live tag capability.
- Tags use raw commit IDs under an additional key family, not a new immutable
  object kind, datum, record encoding or stream payload. Repository schema stays
  1 under the pre-1.0 ephemeral-state policy. Older binaries unaware of tags may
  open the repository but treat its rows as unknown and refuse safe GC/compaction;
  no migration or backward-safe maintenance promise is made. The native statistics
  struct gains an appended `tags` field, and Python/CLI statistics now have 24
  fields; rebuild C consumers against current headers and update strict-key readers.
- Mapping defaults/membership follow native `NotFoundError`, including a missing
  selected target, consistently with heads; a defaulted `pop` leaves a dangling
  row untouched. Raw native enumeration/expected-delete remains the repair seam.
- M1 does not add tag wire transport, tracking namespaces, CLI tag commands,
  remotes porcelain, retries, generation/ABA guards or hidden tag authoring.

## M1 evidence and delivery

### Design and independent review

Before native implementation, the [finite tag design](../spec/local_tags_design.qnt)
passed TLC safety: **145 generated states, 7 distinct, depth 2, empty queue**.
Three incorrect controls produced expected invariant violations: overwrite,
missing expected-delete guard and partial publication. Both teammates independently
inspected and reran safety and all controls. Bounds/assumptions and commands are
in the [test guide](../tests/README.md#spike-2-m1-local-tags); this is not a native,
crash, ABA, concurrent-reader or liveness proof.

Both teammates independently cross-reviewed native/runtime/binding, models/replay,
Python tests, installed consumers and owning docs. Each reran the other's focused
checks. Review strengthened damaged commit/direct-tree target validation and
precedence, installed enumeration callback counts and successful guarded release,
and explicit mapping-default behavior on native `not_found`. All substantive
changes were rechecked by the other teammate; no unresolved issue remained at
source freeze. The native [fault/maintenance check](../tests/local_tags.c) includes
real 1-MiB map exhaustion, stale deletes, rollback of earlier writes, damaged roots,
full tag-only history/data retention and validated compaction/ID-based transfer.
Fault state stays test-only. Current-source Valgrind passed **7,483 allocations
and frees, zero blocks at exit, zero errors** (`/tmp/tags-valgrind.log`).

### Fresh local gates

- `nix develop .#quint -c ./scripts/check.sh --quint` passed **75/75 Meson suites,
  zero failures**, including a **120-step** live one-call local-tag history, public Python boundary
  replay and all **85 porcelain cases** (78 preserved Spike 1 + 7 tag cases).
- Fresh packaging used a pip-enabled CPython 3.13 venv:
  `nix develop .#quint -c /tmp/dml-porcelain-tools.gXpies/bin/python -B
  tests/check_packaging.py --build-dir build/spike2-m1-packaging-check --log-dir
  build/spike2-m1-packaging-logs`. Both wheel audits passed; daggerml retains
  **zero runtime dependencies**. Its isolated core-only installation passed all
  **85 cases, five smokes**, and all **25 public binding histories**, including the
  four installed tag primitives. Prior full Spike 1 acceptance remains active;
  the new smoke is M1-only, not full Spike 2 acceptance. CLI/maintenance and adapter
  workflows passed; real-SDK S3 loopback passed **28/28 checks for each target
  arrangement**. No external AWS/IAM/TLS test ran. Existing opaque-fixture ancestry
  skips are not counted as passing tag/transport evidence.
- A fresh Meson installation into a temporary prefix supplied **only installed
  headers and `libdml.a`** to the strengthened C consumer; it passed tag
  create/get/list/delete, retention/accounting, validated-copy/read-only and
  source-preservation checks. Both teammates independently built/installed/compiled
  and ran that consumer. The installed-archive provenance process integration
  passed all **9 histories** and its synthetic rule controls.
- Both teammates reran all 85 focused Python cases and the local tag smoke;
  the liaison also reran all five smokes. Fresh head/tag/native/binding/integrity/
  maintenance/legacy-ref focused replay passed. Markdown checking accepted **668
  local inline links in 41 documents** with zero failures; independent changed-doc
  checking and `git diff --check` passed. Headless Chromium checked all nine diagram
  cards, eleven key families, visible tag namespace/create-only/retention/statistics
  rules, keyboard selection/reset, unchanged metadata layout and zero runtime
  errors. A screenshot was visually inspected after narrowing the ref-card label.

### Frozen identity, retries and limitations

The final full gate and packaging ran serially on frozen sources. The canonical
path-sorted per-file SHA-256 manifest covers **389 files**, excluding only this
progress/evidence document. Its SHA-256 is
`eb13e2229cc1776c87b8231587c74b5c4bc81ad6c503c11c36f1652e62c0a7ca`.
All original entries were unchanged after packaging. A set-level recheck noticed
only generated adapter `.egg-info` build metadata; those owned artifacts were
removed and the complete manifest matched again. Only this evidence text changes
afterward. Logs: `/tmp/spike2-m1-quint.log`, `/tmp/spike2-m1-packaging.log`,
`/tmp/spike2-m1-final-focused.log`, `/tmp/spike2-m1-peer-design.log`,
`/tmp/spike2-m1-installed-c.log`, `/tmp/spike2-m1-installed-c-recheck.log`,
`/tmp/tags-peer-installed-c.log`, `/tmp/spike2-m1-diagram.json`,
`build/core-check-quint/meson-logs/` and `build/spike2-m1-packaging-logs/`.
Build outputs and temporary local logs are disposable; this record and hosted
checks preserve the evidence summary, not those temporary paths.

The first development binding run preceded replay-op registration and failed
with `unknown operation`; after registration both reviewers reran it successfully.
A first direct replay invocation used a bare Quint name where an absolute path
was required and failed before replay; the corrected run passed. Initial diagram
checking referenced an unavailable old Chromium path; a fresh browser revealed
ref rules were not rendered, which was fixed and rechecked. A link-check helper
was initially called with unsupported `--help`; the corrected full check passed.
An incidental Nix evaluation-cache busy warning did not stop the focused run.
None of these setup/failed invocations is counted as passing evidence. Both final
frozen-source gates passed on their first invocation; no safeguard was bypassed.

Native repository/thread/one-active-transaction restrictions, explicit capacity,
non-pinning snapshot lifetime and value-based (not generation/ABA) guards remain.
This is finite Linux validation; hosted macOS/Windows jobs must be verified
separately, and no M2–M6 transport or full-Spike-2 acceptance claim follows.

### Delivery and preservation

Work began from clean `origin/master`
`e2d401ed0cf4614f7c9856557307b479d751688a` on
`feat/python-porcelain-spike2-m1`. Local `master` at that same SHA, all earlier
milestone branches and the unmerged full Spike 1 draft at
`faa82de085c83a5023b4b62f68e23d6f03cf9373` are preserved. Spike 1 evidence,
walkthrough lessons, existing full acceptance smoke and builtin/calls/remotes/CLI
runtime sources are unchanged. No prior draft was merged/cherry-picked or used as
passing evidence.

Implementation:
[`a7c94eb556e9d03c1696d7c7bae8d15e7aed802a`](https://github.com/micha/dml/commit/a7c94eb556e9d03c1696d7c7bae8d15e7aed802a).
Delivery PR: [#100](https://github.com/micha/dml/pull/100). Its delivery record owns
hosted job outcomes, supported rebase merge and actual merged SHA/tree after
verification; those outcomes are not inferred from local gates and are not a
self-referential source-SHA assertion. The handoff-only link commit changes no
frozen gate input.

## Explicit M2 continuation

Use a fresh team after verified M1 merge. Read the owning contracts and this
handoff; design head/tag tracking namespace separation and atomic expected-value
advancement/pruning before implementation. M1's local tag origin is deliberately
not a remote descriptor or tracking identity. Do not infer tag names from commit
IDs or revive tag origin on ordinary Head/parent wrappers. Recheck tag-only roots,
legacy heads/tracking compatibility, installed consumers and all earlier smokes.
Stop M2 before wire tag transport (M3), CAS transport (M4), remote descriptors (M5)
or synchronization porcelain (M6).

## M2 typed tracking implementation

### Interfaces and compatibility

- Tracking heads use `refs/remotes/<remote>/heads/<name>`; tracking tags use
  `refs/remotes/<remote>/tags/<name>`. Existing
  `dml_txn_tracking_ref_get/list/delete_expected`, native tracking import/apply,
  current filesystem/SSH/adapter workflows and CLI tracking selections stay
  **head-only**. Explicit `dml_txn_tracking_tag_get/list/delete_expected` select
  tags. Equal names across kinds remain independent.
- `dml_txn_tracking_ref_advance_expected` and
  `dml_txn_tracking_tag_advance_expected` take `(txn, remote, name, target,
  expected, error)`. Target is an already-local commit validated with its direct
  tree/parents before CAS; `NULL expected` requires absence, otherwise a present
  raw ID must match. Presence/value conflict is `invalid_state`, bad stored width
  is `integrity_error`. Correctly sized dangling old IDs can be repaired; same-tip
  success issues no put. Every write error poisons the whole transaction. These
  primitives do not perform network/transport IO, infer an acknowledgment, enforce ancestry or
  detect generation/ABA. M6 must establish confirmed success separately.
- **Repository schema 2** is a necessary incompatible layout boundary, not a
  migration or routine development-version accommodation. ALL schema-1 storage
  rejects ordinary/create/read-only open with `unsupported_schema`, including
  ref-less repositories. No old row is silently aliased, ignored, removed or
  migrated. Older binaries reject schema 2; do not edit the marker, mix versions
  or claim old binaries understand tags. Start fresh ephemeral development
  repositories without deleting unrelated data. Immutable object IDs/records,
  record-envelope version 1, DMLL and DMLP version 1 are unchanged. Rebuild installed
  C consumers against current headers. Statistics remain 24 fields, with
  `tracking` aggregating both kinds and local `tags` counted separately.
- Both kinds retain full history/data and participate in integrity, GC, statistics
  and validated compaction. Malformed/old-layout schema-2 tracking rows fail closed
  across selected remote namespaces, including the opposite kind. Named-remote
  add/remove guards still block every row under the exact prefix. The existing
  `daggerml.remotes` helpers preserve head-only `expected_tracking` pairs and add
  separate `expected_tracking_tags` pairs; stale/unlisted/malformed rows reject
  and roll back the entire prune/delete/recreate batch. Adjacent remotes survive.
- Thin installed CPython bindings expose all five new primitives. Offline
  `repo.refs.remotes[remote].heads/.tags` return pinned immutable `Commit`s, never
  authoring `Head`s. Namespace lookup is local, validated and permits an empty
  namespace; enumeration/membership reflects only observed tracking labels, not
  definitions. Child mappings have no assignment/update or hidden refresh;
  `del`/`pop` read and expected-delete in one writer, while
  `delete_expected(name, same_repository_snapshot)` uses its pinned ID directly.
  Tracking tags always have `tag_name=None`, even at a locally tagged ID. M1
  lookup/pop origin, parent/head-origin clearing and explicit local adoption remain.
- CLI tracking/show/prune operands remain head-only. Tracking tags deliberately
  block CLI removal/retarget until explicitly pruned through Python/native APIs.
  There are no tag wire commands, remote descriptors or synchronization porcelain.
  [Repository](spec/repository.md#tracking-refs) and
  [Python](spec/python.md#offline-tracking-snapshots) own the as-built contracts.

### Design, independent review and fresh local evidence

The pair agreed namespace/API/target/CAS/status/rollback/compatibility before native
edits. Both independently inspected and ran the
[finite design](../spec/typed_tracking_design.qnt): TLC safety **5,185 generated,
19 distinct, depth 2, empty queue**. Incorrect kind alias, lost guard and partial
publication controls produced invariant violations (329/5, 25/3 and 49/4
generated/distinct states). Bounds are one remote, equal head/tag names,
absence/two already-local IDs and a serialized transaction, not interleaved
concurrency, native/crash/ABA or liveness proof.

Both independently cross-reviewed native, binding, porcelain, named-remote helper,
core/workflow replay rules, installed consumers and docs/diagram. Review added
closed golden commit inventories and extra-row/wrong-target/duplicate-delta
controls; actual 1-MiB map exhaustion and prior-head rollback; damaged commit/tree
target precedence; maximum names, malformed prefixes, committed value ABA and
exact schema-1/legacy-row preservation on rejected opens. Each substantive change
was rechecked by the other reviewer. No unresolved review issue remained at freeze.

- Fresh `nix develop .#quint -c ./scripts/check.sh --quint`: **78/78 suites,
  zero failures**. Includes a **200-step live one-C-call-per-step** tracking
  history with exact inventories, all **94 porcelain cases** (85 preserved plus
  nine tracking cases), 27 public binding histories, native faults and separate
  named-remote workflows. Runners observe; Quint owns verdicts.
- Fresh serial packaging:
  `nix develop .#quint -c /tmp/dml-porcelain-tools.gXpies/bin/python -B
  tests/check_packaging.py --build-dir build/spike2-m2-packaging-check --log-dir
  build/spike2-m2-packaging-logs`. Both wheel audits passed; daggerml still has
  **zero runtime dependencies** and installs `daggerml._porcelain_tracking`.
  Isolated core-only wheel passed **94 cases, six smokes, 27 binding histories
  and 36 named-remote workflow modes**. The original full Spike 1 and local-tags
  smokes remain active; the new smoke is M2 offline-only. Installed CLI/maintenance/
  native/CAS workflows passed. Real-SDK S3 loopback passed **28/28 each** single/two
  target; no external AWS/IAM/TLS test ran. Existing opaque-stub ancestry skips
  are not counted as passing tag/transport evidence.
- Both teammates independently freshly installed the C library and compiled/ran
  the standalone consumer with **only installed headers/archive**. Schema 2,
  both kinds, callback counts, aggregate retention/accounting, compact-copy/
  read-only boundaries, guarded release and source preservation passed. Both
  independently compiled installed-archive provenance consumers and ran all
  **nine process histories plus synthetic controls**. Current-source Valgrind:
  **48,591 allocations/frees, 134,158,278 bytes allocated, zero exit blocks/errors**.
- Both independently reran all 94 focused cases and six smokes. Markdown checking
  accepted all local inline links in 41 documents; `git diff --check` passed.
  Offline Chromium checked nine cards/twelve key families, visible typed namespace,
  CAS/origin/schema-2 rules, unchanged remote metadata layout, keyboard selection/
  reset and zero runtime errors. A screenshot was visually inspected.

Final gates ran serially against a frozen path-sorted SHA-256 manifest of **396
files**, excluding only this cumulative evidence document. Manifest SHA-256:
`bed89afc02ac19376ce74489f3c5795ff900cdd6afb6171da17aa12097a72907`.
Both reviewers rechecked every original entry and the complete set after packaging;
only six generated adapter `.egg-info` files appeared and those owned artifacts
were removed. Logs: `/tmp/m2-quint.log`, `/tmp/m2-packaging.log`,
`/tmp/m2-final-focused.log`, `/tmp/m2-peer-final-focused.log`,
`/tmp/m2-peer-design.log`, `/tmp/m2-liaison-native-installed.log`,
`/tmp/m2-native-installed-valgrind.log`, `/tmp/m2-installed-handoff.log`,
`/tmp/m2-diagram.json`, `build/core-check-quint/meson-logs/` and
`build/spike2-m2-packaging-logs/`. Temporary logs/build outputs are disposable;
this record and the hosted delivery record preserve the evidence summary.

Development setup failures are not passing evidence: initial model parsing/Java
PATH, binding-history reserved name/string concatenation, an in-flight native
fixture member typo, deletion-only Mapping assignment exception expectations, a
bare unavailable Python executable for link checking, and a diagram check that
revealed hidden schema lifecycle rules. Each was corrected and independently
rechecked; both frozen-source gates passed on their first invocation without
relaxing any safeguard. Existing Windows watchdog/job-duration sensitivity remains
an investigation obligation, not permission to ignore failure or retry endlessly.

### M2 delivery and M3 continuation

Started from clean verified M1 PR [#100](https://github.com/micha/dml/pull/100)
merge `ac0b354ccee097974cd00f4dfac180befaccde22` on new
`feat/python-porcelain-spike2-m2`. Local master
`e2d401ed0cf4614f7c9856557307b479d751688a`, M1/earlier branches, unmerged full
Spike 1 draft, previous evidence and walkthrough lessons are preserved. No prior
unmerged draft was imported or used as passing evidence.

Implementation:
[`0885f98cd5ec56a390ea385416bf9909e1ff2dc1`](https://github.com/micha/dml/commit/0885f98cd5ec56a390ea385416bf9909e1ff2dc1).
Delivery PR: [#101](https://github.com/micha/dml/pull/101). Its delivery record owns
actual final-head hosted jobs, supported rebase merge and actual merged SHA/tree;
those are verified separately, not inferred from Linux local gates. This
handoff-only addition changes no frozen gate input.

**Stop after M2.** A fresh team must begin M3 from the verified merged interfaces:
filesystem/restricted-SSH typed tag transport, without treating tags as heads or
weakening expected-value guards. M4 adapter/CAS tags/metadata/retention/receipts,
M5 typed descriptors/options/lazy network handles and M6 push/fetch/pull/recovery/
full acceptance audit remain deferred. Tracking snapshots supply no local tag
origin or network identity. Retain M1 tags, head-only imports/apply, old-schema
fail-closed policy and full Spike 1 smokes. Value ABA, explicit map capacity,
non-pinning snapshots and native handle/thread/transaction restrictions remain;
no detached authoring, tag wire protocol or full-Spike2 smoke claim follows.

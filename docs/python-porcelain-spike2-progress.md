# Python porcelain Spike 2 milestone progress

Status: M1 local tags, M2 typed tracking, M3 native filesystem/SSH transport,
M4 explicitly typed executable/CAS synchronization/retention and M5 typed remote
descriptors/config CRUD/offline lazy selectors, and M6 guarded synchronization,
sealed recovery and full acceptance. Cumulative historical evidence is preserved;
the final M6 section owns current scope, audit, fresh evidence and continuation.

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

## M3 explicit filesystem/restricted-SSH tag transport

### Interfaces and compatibility

M3 adds only explicit low-level native filesystem/restricted-SSH tag push/fetch.
[Typed native identity](spec/incremental-sync.md#explicit-native-tag-identity-and-compatibility)
and [atomic native tag publication](spec/transfer.md#create-only-tag-publication)
own the contract. No M4 adapter/CAS tags, M5 descriptors or M6 sync porcelain,
implicit local adoption, tag-as-head fallback or full-Spike-2 smoke is installed.

- New thin C/Python APIs are `repo_import_incremental_file_tag_receipt`,
  `repo_lookup_incremental_file_tag_push_receipt` and
  `repo_import_file_tracking_tag` (C names have the `dml_` prefix). Fresh remote
  tag publication is absent-only even at the same ID; only exact historical
  receipt recovery bypasses current tags/objects. Import still validates a full
  complete DMLL stream before matching; metadata-only lookup is payload-free.
  Objects/tag/receipt or objects/tracking-tag publish atomically. Existing head
  imports/apply remain head-only. Expected tracking CAS preserves concurrent
  changes without refresh/retry; valid same-tip tracking issues no write.
- Native receipts retain unchanged DMLP v1 head bytes and add v4 absent-only tag
  bytes in the same operation-ID namespace. Kind distinguishes even otherwise
  identical intents. Versions 0/2/3 and other unsupported versions reject, never
  migrate. Receipt inspection/pruning supports both kinds; receipts still do not
  retain native objects. Schema **2 remains required**, with schema-1 opens rejected
  preserving bytes; no repository family, immutable record or DMLL format changed.
- Existing head-profile/DMLM2 states remain explicitly supported head-only.
  Explicit tag state requires `dml-incremental-tags-v1`, `ref_kind: "tag"` and a
  DMLM3 `tag` manifest. Mixed/missing/unknown kind and wrong manifests fail closed.
  Native/SSH tag clients require explicit `ref_kinds: ["head", "tag"]` capability
  before remote staging; base-only peers authorize heads only. The fixed restricted SSH
  command token/argument containment is unchanged; only allowlisted `tip_tag`,
  `select_tag`, `list_refs` are added. Typed listing exposes both maps, including
  equal names. Source selection pins the exact kind/name/ID in a read snapshot.
- CLI `tip/prepare/push/fetch --ref-kind tag` selects tags explicitly;
  `ls-remote --ref-kind all` adds kind-labelled rows. Defaults remain heads.
  Saved-state push rejects explicit kind overrides before endpoint access.
  Executable/CAS tag requests reject before state/capture/adapter launch or
  metadata changes. These are low-level selectors, not public porcelain stubs.
  Local tag-origin `Commit`s remain local-only; tracking tags carry no tag origin.
- Exact all-parent capture, source integrity, native inventory/missing-only
  deduplication, complete assembly, conservative unknown outcomes, receiver binding,
  explicit recovery and no network-held native writer apply unchanged. Sidecar
  inspection/guarded cleanup recognizes explicit DMLM3 tag manifests and paused
  filesystem/SSH tag pushes can retransmit afterward. No new historical-root SSH
  recovery privilege is added. Tags and tracking tags retain full closure after
  heads/source deletion and explicit GC.

### Design and independent review

Before implementation the pair agreed the additive kind/profile/manifest/receipt,
strict absent-only publication and atomic tracking-CAS design. Both independently
ran [finite TLC safety](../spec/tag_transport_design.qnt): **31,105 generated,
78 distinct, depth 2, empty queue**, plus six genuine invariant-violation controls
(kind alias, lost guard, partial publication, receipt alias, same-tip tag overwrite,
legacy tag downgrade). Bounds are one equal-named head/tag, absence/two IDs, one
operation ID, a serialized writer, exact receipt identity and a write fault.
Old-closure validity is abstracted; this is not a schema/codec/crash/ABA,
concurrent-reader or liveness proof. Concurrent checker starts briefly collided
on Apalache port 8822; those infrastructure failures were rerun serially and are
not counted as evidence.

Both cross-reviewed native/binding, runtime/SSH/CLI, core and separate workflow
rules, installed consumer and owning docs/diagram. Review added malformed-stream
retry rejection, kind-only same-operation collisions, real map exhaustion after
partial insertion for both new importers, deep damaged-history no-repair,
DMLM3 staging cleanup, mixed saved kinds/wrong manifests/head-only defaults and
saved-state selector rejection before any wrong-kind request. Clean framed SSH
batch rejections now retain their authoritative status. Diagram receipt rules
are now visible rather than stored-but-unrendered; receipt card text was shortened
after visual inspection. Substantive fixes were independently rechecked.

### Fresh validation and delivery

After the attributable macOS fixture correction described below, the final
relevant sources were frozen in a path-sorted SHA-256 manifest of **405 files**,
excluding only this cumulative evidence document. Corrected manifest digest:
`3a1b0dbf252746e8108eb9b56e3d885347a8b603b2e06afa4d9c6be9bfda9665`.
The complete gates were rerun **fresh and serially** on the corrected sources,
each passing its first invocation for that frozen identity:

- Fresh `nix develop .#quint -c ./scripts/check.sh --quint`: **81/81 suites,
  zero failures**, including one-C-call tag transport replay, native rollback/
  capacity/integrity boundaries, all **94 porcelain cases**, **28 public binding
  histories** (27 previous plus one history covering the three new APIs), and the separate actual
  **32 filesystem + 36 deterministic restricted-SSH** tag workflow cases.
- Fresh pip-enabled CPython 3.13 venv ran `python -B tests/check_packaging.py`
  under `nix develop .#quint`, with fresh `build/spike2-m3-corrected-packaging-check`
  and `build/spike2-m3-corrected-packaging-logs`. Both wheel audits passed; daggerml remains
  **zero runtime dependencies**, with only existing top-level installed modules.
  The isolated core-only wheel passed all **94 cases, six preserved smokes plus
  the M3-only filesystem transport smoke, 28 binding histories, 36 named-remote
  modes and all 68 tag workflow cases**. Installed CLI/native/CAS/maintenance
  workflows and real-SDK S3 HTTP loopback passed (**28/28 each**, single/two
  targets). Existing explicit opaque-stub ancestry skips are not tag evidence;
  no external AWS/IAM/TLS result is claimed.
- Both reviewers independently installed the C library and compiled/ran the
  strengthened consumer using **only installed public headers/archive**. It
  exercised all three new APIs, both-kind isolation, retention and historical
  recovery without republishing. The liaison independently compiled the installed
  provenance handoff consumers and passed all **nine histories plus controls**.
  Current-source Valgrind passed **8,672 allocations/frees, zero exit bytes and
  zero errors**; large scratch-map warnings are not memory faults.
- A separate fresh consumer installed the actual new wheel and ran
  `tests/smoke_tag_openssh.py`: **nine checks passed** through real local
  restricted OpenSSH, with an external test-only byte relay, no patched installed
  methods. First tag push sent **1,052 record-body bytes**; native-dedup tag push
  and payload-free historical lookup/resume sent **zero** record-body bytes.
  The second reviewer independently reran all nine installed-wheel checks.
  This is real local OpenSSH, not merely the deterministic portable wrapper,
  but not an external-host/authentication-deployment or cloud conformance claim.
- Both independently reran the focused new native/binding/workflow/smoke checks.
  Markdown checking accepted **695 local inline links in 41 documents**;
  whitespace checks passed. Both independently checked the offline diagram's
  nine cards/twelve families, typed ref rules, version-4 receipt layout and visible
  boundaries, unchanged schema/remote layout, keyboard selection/reset and zero
  browser runtime errors. A screenshot was visually inspected.

All original manifest entries remained unchanged after packaging. The complete
set check identified only six generated adapter `.egg-info` files; these owned
build artifacts were removed and the full set rechecked. Temporary paths include
`/tmp/m3-corrected-final-quint.log`, `/tmp/m3-corrected-final-packaging.log`,
`/tmp/m3-workflow-final-focused.log`, `/tmp/m3-liaison-native-focused.log`,
`/tmp/m3-liaison-installed-c.log`, `/tmp/dml-m3-valgrind.log`,
`/tmp/m3-real-openssh.log`/`.json`, `/tmp/m3-diagram.json`,
`build/core-check-quint/meson-logs/` and `build/spike2-m3-corrected-packaging-logs/`.
Build outputs/temp logs are disposable; this summary and hosted delivery preserve
results, not those temporary paths.

Development/setup failures are not passing evidence: concurrent Apalache-port
collisions; initial fixture tracking-before-definition rejection; exclusive saved
state resealing setup; unsafe quoted Quint evidence encoding; stale copied staging
parser; initial diagram checks exposing hidden receipt rules; a link helper called
without its root argument; and a wrong Valgrind Meson test name. Each was corrected
and the substantive fix independently rechecked. An independent all-Meson
experiment hit its tool's 240-second outer timeout after 62 passing suites, with
no observed test failure; it is not counted as a full gate. The official complete
81-suite run and packaging above passed without skipped safeguards or exceptions.

### Hosted failure investigation and correction

Initial implementation commit `8d070d1894d3da360bc15dacf89b18a1399562f0`
(tree `b1a948773b4d4a96db438d3b72cb2050339bca60`) had independently checked
405-file manifest `ca43e5dc9791c6673dac0fa118abf1dfd789c2927f748d70646c026927abc85d`
and passed its fresh serial local 81-suite gate and packaging. Hosted
[attempt 1](https://github.com/micha/dml/actions/runs/48157535130) nevertheless
finished **six green, two failed**: both macOS jobs failed the new tag workflow's
`staging-inspect` with `invalid_state`; macOS core was **80/81**. Both Windows jobs
passed. This was a new attributable test-fixture defect, not an inherited failure,
waiver, permitted unchanged Windows retry or passing hosted result.

Both independently inspected the retained macOS artifacts and reproduced the
exact failure on Linux by setting `TMPDIR` to a fixture-owned directory symlink.
The new runner selected an unresolved temporary path; macOS `/var` aliases
`/private/var`, and the existing staging administrator intentionally refuses
symlinked ancestors. The correction resolves only the owned temporary root with
`Path(tmp).resolve()`, following the existing staging runners. **No runtime guard,
oracle, native behavior, timeout or budget was weakened.** Both independently
reran the identical symlink scenario: all **68 cases passed**, including guarded
staging cleanup and resume. Before/after controls and attempt-1 artifacts are
preserved in the delivery record and `/tmp/m3-temp-alias-before/after.*`,
`/tmp/dml-m3-peer-symlink-before/after.*`. The corrected-source fresh 81-suite gate
and complete isolated packaging were then rerun as reported above.

### Original M3 delivery attempt and M4 boundary

The following records the original M3 attempt, not a merged delivery. Its Windows
failure and canceled retry remained unresolved until the separate reliability
work described in the continuation below. All original local and hosted evidence
is historical and does not substitute for the continuation's fresh gates.

Started from clean verified M2 PR [#101](https://github.com/micha/dml/pull/101),
merged master `d426852e5c97b59aec67037745800c32edbee0dc`, with all eight hosted
checks verified green. Created new `feat/python-porcelain-spike2-m3` from
`origin/master`; the preceding M2 branch had the identical merged tree. Local
master `e2d401ed0cf4614f7c9856557307b479d751688a`, previous branches/drafts,
M1/M2 evidence, original full Spike 1 smokes and user work are preserved.
Delivery PR [#102](https://github.com/micha/dml/pull/102) retains the original
hosted attempts. At preserved head `57c7e5006f3f8ed376ff34e119ffc0f64c651327`,
it remained **OPEN / NOT MERGED**; no merge identity or all-green delivery follows
from the original local gates. The continuation below and PR delivery record own
any subsequently verified hosted outcomes and supported merge identity.

**Stop after M3.** M4 must use a fresh team from verified merged interfaces and
add executable/CAS typed tags, metadata, receipts and retention under their own
explicit publication/compatibility design and gates. It must not route tags through
head APIs or enable tag requests to unsupported adapters. M5 typed descriptors
and M6 synchronization porcelain/operation lifecycle/full acceptance remain
deferred. Preserve head-only APIs, schema-2 fail-closed opens, value-based/ABA
limitations, local-only tag origin, all-parent closure/integrity, explicit capacity,
non-pinning snapshots and native handle/thread/transaction restrictions.

## Fresh M3 continuation after Windows reliability

### Integration and preservation

A fresh pair independently reviewed the complete M3 implementation and integrated
verified merged reliability [PR #103](https://github.com/micha/dml/pull/103),
`12ad223a51e279a57d98553387f8b57b6bca82c4` (tree
`af3d70e25ed8aa19a8ffd70a149953a4c9ef03b5`), by a clean ordinary merge into the
**same** M3 branch and [PR #102](https://github.com/micha/dml/pull/102). No history
was rewritten or force-pushed. Before integration, the exact original M3 head
`57c7e5006f3f8ed376ff34e119ffc0f64c651327` (tree
`cbd800dad0818cc5a7a7690679896ff6d01e9131`) was preserved at local archive ref
`archive/python-porcelain-spike2-m3-pre-reliability-57c7e50`. The integration commit
is `c1953b282c5a13f884b8c02800b95fa2000fe736`, tree
`ee9e23f438ebcf027a02b9d7d40911a3ad6d7512`. Local master remains
`e2d401ed0cf4614f7c9856557307b479d751688a`; every prior branch/draft and the
original reliability checkout are preserved. Worktrees are outside `build/`.

The [reliability handoff](windows-ci-reliability-handoff.md) preserves the complete
investigation. Original M3 [run 48163262130](https://github.com/micha/dml/actions/runs/48163262130)
and its one authorized unchanged retry repeated the outer checker timeout and
20-minute Windows cancellation (78/80 and 75/80 reported); the other seven jobs
passed. Neither attempt was an all-green delivery. The earlier macOS failed
attempt, owned temporary-path correction and corrected local evidence above remain
intact. No historical failed/canceled attempt was deleted or relabeled passing.

Integration retains the bounded **30-second semantic-inactivity** watchdog,
maximum 256 finite validated completed-work checkpoints, private captures,
verified contained process-tree cleanup, all 18 original negative configurations
and exact diagnostics, 10-second Wire/session and 30-second worker limits, and
unchanged suite/job budgets. Windows has two strict disjoint inventory-audited
slices and the original protected aggregate status, with attempt-scoped artifacts.
The complete hosted matrix now has **10 checks**, not the original eight.
Native Windows signaled-handle/membership/PID-reuse/root-reference handling and
Darwin zombie-only handling are unchanged. No installed runtime helper or
fault-injection state was added.

### Independent review and fresh frozen-source gates

Both reviewers independently checked native APIs/status/output/lifetime, binding,
Python/SSH/CLI, profiles/manifests/receipts, staging, core replay, separate workflow
oracles, tests, contracts, installation and the reliability integration. No runtime
or model change was needed. Review clarified the owning receipt-pruning contract:
only **head** same-tip publication can create a fresh receipt; a fresh tag still
requires absence. Both checked this correction. Both independently reran pinned
Quint **0.33.1** TLC: **31,105 generated / 78 distinct states, depth 2, empty
queue**, and all six genuine invariant-violation controls. These finite design
results have the same bounds/exclusions above; they are not implementation proof.

Final gates ran **fresh and serially**, first invocation each, against a
path-sorted per-file SHA-256 manifest of **415 source files**, excluding only this
cumulative evidence document. Manifest digest:
`9aadf97b7898c3a7121184568da8018ba1259238ce2ef5245ebdae457dac0294`.
Both reviewers independently verified all bytes and the exact set. Packaging's
six newly generated adapter `.egg-info` files were removed; no gate input changed.

- `nix develop .#quint -c ./scripts/check.sh --quint`: **84/84 suites OK**, zero
  failures, with the full unsliced exact configured-inventory audit. This includes
  native/binding tag histories, real map exhaustion/rollback/damaged source and
  target boundaries, all **32 filesystem + 36 deterministic restricted-SSH** tag
  cases, every earlier porcelain and full Spike 1 check, 18 original negative
  controls, 16 portable watchdog configurations/Unix lifecycle controls, 13 native
  JSON controls, 14 actual-Windows-C-branch API-stub controls and inventory/aggregate
  controls. Stub execution on Linux is not Windows OS evidence.
- Fresh pip-enabled CPython **3.13** ran `python -B tests/check_packaging.py` under
  `nix develop .#quint`, using `build/m3-continuation-packaging-check` and
  `build/m3-continuation-packaging-logs`. Both wheel audits and isolated core-only /
  adapter-only installations passed: **94 porcelain cases, six preserved smokes
  plus the M3-only smoke, 28 public binding histories, 36 named-remote modes and
  all 68 tag workflow cases**, installed CLI/native/CAS/maintenance/staging/receipt
  workflows, and real-SDK S3 HTTP loopback **28/28 each** single/two-target. The
  daggerml wheel has **zero runtime dependencies**, only top-level installed
  modules and no test supervisor. Existing explicit opaque-fixture ancestry skips
  are not new passing evidence. No external AWS/IAM/TLS result is claimed.
- Both independently installed public headers and `libdml.a`, compiled and ran
  the strengthened C consumer using **only those installed inputs**, and compiled
  installed provenance consumers: all three new APIs, kind isolation, retention,
  historical recovery and **nine process histories plus synthetic controls**
  passed. Current-source transfer-fault Valgrind passed **8,672 allocations/frees,
  zero exit bytes and zero errors**; scratch-map warnings are not memory faults.
- Each independently installed the newly built actual wheel outside the checkout
  and passed **nine real local restricted OpenSSH checks**, using the external
  test-only byte relay and no patched installed methods. First tag push sent
  **1,052 record-body bytes**, native-dedup push **zero**, fetch **712**, and exact
  historical lookup/resume **zero** after source/payload deletion. Lost reply
  remained `outcome_unknown`, never duplicate publication. This is a **local
  server**, not an external-host/authentication-deployment conformance claim.
- The peer independently passed **21/21 focused suites** and rechecked all **94**
  installed porcelain cases plus seven smokes; both reran all **68**
  cases under fixture-owned symlink `TMPDIR` paths. The macOS `/var` fixture fix remains
  `Path(tmp).resolve()`; no containment guard was weakened. Offline Chromium
  checked nine cards/twelve families, typed refs/v4 receipts/schema/remote layout,
  keyboard selection/reset and zero runtime errors; its screenshot was visually
  reviewed. Markdown and whitespace checks passed.
- The actual local late-fault negative control took **38.036s**, with **100/256**
  checkpoints, **27 Wire children / 49 workers**, exact original rejection and
  verified cleanup (**0.00956s**). Case work excluding synthetic post-case delay
  was **6.037s**; maximum Wire/worker elapsed was **0.0514s / 0.1791s**. The mutation
  worker returned zero after reaping its adapter's intentional exit 7. This is
  fresh Linux timing, not a hosted Windows timing claim.

Continuation setup failures are disclosed, not counted passing: the peer's first
TLC attempt lacked Java on PATH and stopped before model checking; its first
symlink workflow command used `cli_ssh` instead of `cli-ssh` and stopped before
its SSH half. Corrected invocations passed. No source fix, retry of a failed final
gate, deadline change, skipped safeguard or acceptance exception was needed.
Temporary evidence includes `/tmp/dml-m3-continuation-final-quint.log`,
`/tmp/dml-m3-continuation-final-packaging.log`,
`/tmp/dml-m3-continuation-installed-c.log`,
`/tmp/dml-m3-continuation-openssh.log`/`.json`,
`/tmp/dml-m3-continuation-model.log`, `/tmp/dml-m3-continuation-symlink.log`,
`/tmp/dml-m3-peer-focused.log`,
`/tmp/dml-m3-peer-extra-focused.log`, `/tmp/dml-m3-peer-installed-porcelain.log`,
`/tmp/dml-m3-peer-valgrind.log` and
`/tmp/dml-m3-peer-continuation-openssh.log`/`.json`. These and `build/` are
disposable; this handoff and the PR record preserve the results, not temp files.

### Hosted delivery and explicit next task

The [PR #102 delivery record](https://github.com/micha/dml/pull/102) owns exact
final-head **10-check** outcomes, both Windows artifacts' complete inventory,
disjoint exact union/negative controls, and the supported guarded **rebase merge**
SHA/tree after verification. No local, old M3, reliability-only or disposable
integration assessment substitutes for those checks. This record avoids a
self-referential source commit after hosted green. All historical attempts remain
available there; an incomplete, failed or canceled check is not passing evidence.

**STOP after separately verified M3 delivery.** The next fresh team must start
**M4 only** from the actual merged interfaces, first designing executable/CAS
head/tag identity, create-only tag publication, compatibility and atomic metadata /
receipt / retention / GC behavior before implementation. Unsupported adapters
must continue to reject tags until their explicit capability and contracts exist;
never route tags through a head API. Revalidate native M1–M3, prior full Spike 1,
installed consumers and complete hosted checks on M4's own sources. M5 descriptor
CRUD/external runtime options/lazy handles and M6 guarded push/fetch/pull,
`SyncOperation` lifecycle/recovery/full acceptance audit remain deferred. There is
no full-Spike-2 claim or future API stub. Schema 2, complete all-parent validation,
no repair of damaged old roots, no automatic unknown-outcome resubmission, local-only tag
origin/tracking-origin separation, value-based ABA limits, explicit capacity,
non-pinning snapshots and native handle/thread/transaction restrictions remain.

## M4 explicitly typed executable/CAS synchronization and retention

### Interfaces and deliberate compatibility boundary

M4 adds only explicit low-level executable/CAS head/tag synchronization and full
CAS tag/receipt retention. [Typed identity and preparation](spec/incremental-sync.md#explicit-native-tag-identity-and-compatibility),
[CAS layout/integrity](spec/incremental-sync.md#cas-store-layout-and-integrity-boundary),
[adapter negotiation](spec/remote-adapters.md#repository-mode) and
[explicit CAS GC](spec/incremental-sync.md#explicit-cas-garbage-collection) own the
implemented contracts. M5 descriptor/config CRUD and lazy handles, and M6 guarded
sync porcelain/operation lifecycle/full acceptance remain deferred, without stubs.

- Executable native repository mode authorizes tags only with exact
  `ref_kinds: ["head","tag"]`; `tip_tag`, `select_tag` and separate-map `list_refs`
  never route a tag through a head API. Old capabilities remain head-only.
  The shared CAS orchestrator owns typing over unchanged kind-agnostic CAS IO.
- CAS metadata has exact profile `dml-cas-typed-refs-v1`, version **2**, separate
  `heads`, `tags`, `receipts`, and explicitly kind-bound pointers. All prior CAS
  v1/unknown/mixed layouts reject untouched: no migration, reset, automatic
  initialization of old state, repair or deletion of unrelated resources. Use a
  fresh authorized empty namespace. Existing head saved profiles/DMLM2 remain
  head-only; explicit tag states retain M3 TAG_PROFILE/ref_kind/DMLM3 identity.
- Fresh tags always require absence, even at the same tip. Complete all-parent
  native validation precedes one original-preflight-ETag metadata CAS publishing
  tag plus exact typed receipt. Concurrent roots/receipts survive a conflict;
  no hidden snapshot/guard adoption or publication retry exists. Only the exact
  historical kind-bound operation recovers metadata-only after source/payload
  deletion. Fetch uses the existing atomic native tracking-tag importer and
  never creates/adopts a local head/tag; concurrent tracking CAS stays guarded.
- Every live head/tag and every retained historical receipt contributes its full
  closure to CAS preflight and explicit GC. Typed identity survives manifest
  dedup/cache, receipt projection/tokens, listing and selection. Head deletion
  preserves tags/receipts/immutables. Tag deletion porcelain is not added.
  Routine sync still never invokes list/delete IO or automatic GC; the S3 SDK
  remains only in the optional separately installed adapter, with no core runtime
  dependencies or new installed modules.
- The assigner approved a **narrow new executable-tag prepare exception**:
  validated local operands/target/kind/name/absent guard precede read-only
  capability/bounded-metadata negotiation and verified clean close; only then may
  state/capture begin. Unsupported/malformed capabilities/layouts and failed close
  produce no capture/state/cache/staging/publication. Existing head and
  filesystem/SSH tag preparation remain offline; descriptor/ref lookup gains no
  IO. This handshake is neither reservation nor acknowledgement/ETag lifetime
  guarantee. Execute/resume independently revalidates and retains original guards.
- Native schema **2**, schema-1 rejection preserving bytes, immutable local
  `Commit.tag_name` origin and remote tracking `tag_name=None`, native APIs,
  storage/record/DMLL/DMLP formats and C sources are unchanged. The diagram only
  updates its displayed executable-tag boundary and external-CAS exclusion.

### Preimplementation design and independent review

Both independently inspected the owning contracts, full sketch, cumulative
M1–M3 continuation and Windows handoff, native APIs, adapter/CAS runtime and tests.
Before production changes both independently ran pinned Quint **0.33.1** TLC on
[the finite M4 design](../spec/cas_tags_design.qnt): **11,233 generated / 175 distinct
states, depth 2, empty queue**. All nine controls genuinely violated safety:
kind alias **362/15**, same-tip overwrite **1,490/29**, receipt alias **60/10**,
partial publication **75/13**, lost CAS **86/13**, legacy layout **2/2**, dropped
tag pin **113/9**, dropped receipt pin **49/5**, unguarded GC **2/2** (generated /
distinct). Bounds are one equal-name pair, absence/two IDs, exact typed receipt,
one rival metadata writer and three closures sharing a piece. Exact capabilities/
layout/clean close, complete all-parent validation, strong checksums/ETags and
truthful quiescence are abstract assumptions; this is not codec/native/crash/ABA,
unbounded-concurrency or liveness proof.

Both cross-review all production, workflow/oracle, black-box, installed and doc
changes. Review found an inherited preflight-to-publication fresh-snapshot
adoption seam: publication now retains the exact validated preflight ETag/state
rather than silently adopting a later writer's unvalidated roots. A real competing
publication regression checks original-ETag conflict and preservation. Other
review additions include typed manifest dedup identity, CAS receipt kind projection,
pre-launch invalid operands, old/malformed native capability and fetch rejection,
failed-close pre-capture behavior, concurrent tracking CAS and malformed retained
metadata. Substantive fixes are independently rechecked.

### Fresh validation and delivery

Final gates ran **fresh and serially**, first invocation each, against a path-sorted
SHA-256 manifest of **421 source files**, excluding only this cumulative evidence
document. Manifest digest:
`34e8a20cfe72115488fc6a25500436cefe284acddec72d547f4bcc7f643fde51`.
Both independently verified every byte and the exact path set before gates and
again afterward. Packaging generated six new owned adapter `.egg-info` files;
those build artifacts were removed and the exact 421-file set matched again.
No gate input changed.

- `nix develop .#quint -c ./scripts/check.sh --quint`: **87/87 suites OK**, zero
  failures, exact complete unsliced inventory audit. Includes all **71** real
  executable tag workflow cases, **31** shared CAS publication/retention cases,
  the **23-attempt M4-only smoke**, independent Quint controls, all **68** previous
  filesystem/restricted-SSH tag cases, native faults and every previous porcelain,
  binding and Spike 1 check. Reliability safeguards remain unchanged: all **18**
  original negative controls, **16** portable watchdog configurations, **13** strict
  native-JSON boundaries and **14** actual-Windows-C-branch API-stub controls pass.
  Stub execution on Linux is not Windows OS evidence.
- Fresh pip-enabled CPython **3.13** under `nix develop .#quint` ran
  `python -B tests/check_packaging.py --build-dir build/spike2-m4-packaging-check
  --log-dir build/spike2-m4-packaging-logs`. Both wheel audits and isolated
  core-only/adapter-only consumers passed. The core wheel still has **zero runtime
  dependencies**, only the existing top-level modules and no supervisor/fault
  helper. Installed checks include all **94 porcelain cases, eight smokes**
  (six preserved, M3-only and M4-only), **28 binding histories, 36 named-remote
  modes, 68 filesystem/SSH tag cases**, new **71 + 31** M4 workflow cases and all
  previous CLI/maintenance/staging/receipt/head-delete/CAS-GC workflows.
- The actual installed executable/SDK/SigV4 HTTP S3 loopback passed **29/29 checks
  each** single/two-target, including typed tags, exact receipts, source deletion,
  expected-delete of all remote/local heads, explicit CAS/native GC and independent
  readback of every record through both tag parents. Fault fixtures additionally
  check conflicts, unrelated winners, denied/lost acknowledgements, pagination,
  foreign keys and partial/ambiguous sweep reinspection. These are disposable
  local test prefixes, **not external AWS/IAM/TLS** evidence. Explicit opaque
  head-only fixture skips are not passing native/tag evidence.
- Both independently installed public C headers/archive and passed the unchanged
  standalone consumer, covering native tags/tracking/receipts/retention and schema
  2 using **only installed inputs**. No C/ABI or memory-critical path changed;
  this milestone does not claim a new native Valgrind run.
- A fresh isolated consumer of the actual new wheel passed **nine real local
  restricted OpenSSH checks**, using the external test-only byte relay and no
  patched installed methods: first tag push **1,052** record-body bytes, native
  dedup **zero**, fetch **712**, payload/source-free historical lookup/resume
  **zero**. This is local OpenSSH regression evidence, not remote-host deployment.
- Both independently rechecked focused workflows, model controls, owning contracts
  and substantive fixes. Fresh offline Chromium checks accepted nine cards/twelve
  key families, unchanged schema 2/native receipt and remote layouts, the displayed
  executable-tag/external-CAS boundary, keyboard reset and zero runtime errors;
  the screenshot was visually inspected. Markdown accepted **722 local inline
  links in 42 documents**; whitespace checks passed.

Development/setup failures are disclosed, not passing evidence: model reserved-name/
effect syntax and initial missing Java PATH; an initial CAS oracle's incorrect
`integrity_error` expectation for native missing-parent input (the native contract
is `invalid_payload`); a black-box fixture's tag fetch pre-seeding the unrelated
head-fetch receiver and eliminating its intended pause; and an initial Quint
workflow using unsupported escaped JSON quotes. Fixtures/oracles were corrected
without weakening runtime guards, then independently rechecked. Both frozen final
gates passed without source changes, blind retries, waived safeguards or acceptance
exceptions. Temporary logs include `/tmp/dml-m4-final-quint.log`,
`/tmp/dml-m4-final-packaging.log`, `/tmp/dml-m4-adapter-tags-71.log`,
`/tmp/dml-m4-cas-lifecycle-blackbox.log`, `/tmp/dml-m4-peer-prefreeze.log`,
`/tmp/dml-m4-installed-c.log`, `/tmp/dml-m4-peer-installed-c.log`,
`/tmp/dml-m4-installed-openssh.log`/`.json`, `/tmp/dml-m4-diagram.json`,
`/tmp/dml-m4-liaison-tlc/`, `build/core-check-quint/meson-logs/` and
`build/spike2-m4-packaging-logs/`. Temporary/build paths are disposable; this
record and hosted delivery preserve the evidence summary.

### Delivery and explicit M5 continuation

Started from verified merged M3 `origin/master`
`9ef79d762feae42a5674e40fd0a7b3f440e07f03` in fresh outside-build worktree
`/tmp/dml-m4`, branch `feat/python-porcelain-spike2-m4`. The original reliability
checkout stays clean at `9b1c08f`; `/tmp/dml-m3-continuation` at `4bc2eaf`, original
M3 archive `57c7e50`, local master `e2d401ed0cf4614f7c9856557307b479d751688a`,
all prior branches/drafts and user work are preserved. No stale checkout base,
master reset or unrelated history import was used.

The separate PR delivery record owns exact final-head **ten-check** hosted results,
downloaded Windows inventory/control artifacts and supported guarded rebase merge
SHA/tree after verification. Local Linux gates and earlier milestones do not
substitute for those outcomes.

**STOP after separately verified M4 merge.** A fresh M5 team must begin from the
actual merged interfaces and implement only typed remote descriptors/config CRUD
and lazy handles under their own design and fresh gates. Runtime/credential
options remain external; lookup must remain offline. Preserve the narrow new
executable-tag preparation exception without turning descriptor/ref lookup into
network IO. M6 guarded sync porcelain, `SyncOperation` lifecycle/recovery, complete
sketch acceptance audit and full-Spike-2 smoke remain deferred without stubs.
Preserve schema 2, create-only tags, exact typed recovery, original guards/ETags,
all-parent validation, full CAS head/tag/receipt retention, explicit quiescent GC,
no native damaged-root repair, no implicit local adoption and no unknown-outcome
resubmission. Value/ABA limits, trusted endpoint/quiescence assumptions, explicit
map capacity, non-pinning snapshots and native thread/transaction lifetime remain.

## M5 typed remote descriptors and offline lazy handles

### Implemented interfaces and ownership

[Typed remote definitions and lazy selectors](spec/python.md#typed-remote-definitions-and-lazy-selectors)
owns the implemented API; [native named remotes](spec/repository.md#named-remotes)
owns unchanged storage/atomic guards. Public `FilesystemRemote(repository)`,
`SshRemote(*, host)`, `S3Remote(*, bucket, prefix, region)` and
`PluginRemote(backend, target)` seal canonical targets using compatible
`daggerml.remotes` validation. Plugin descriptors cannot masquerade as built-ins.
The existing recursive external-field exclusion now also includes `piece_budget`.
Filesystem paths remain absolute strings, without resolution/existence checks.

`repo.remotes[name] = descriptor` creates once, never overwrites. Mapping lookup,
iteration, membership/defaults and explicit `del`/`pop` operate only on saved local
definitions. Returned immutable `Remote`s pin Repository wrapper, name, backend and
canonical bytes. `remote.delete(...)` / `.retarget(descriptor, ...)` use that pin;
explicit unique `(name, same_repository_Head_or_Commit)` pairs are accepted through
separate `expected_tracking` and `expected_tracking_tags` kwargs. All pruning,
exact compare/delete and replacement creation use **one native writer** via
`remotes._replace_in_transaction`; no enumerate-then-blind-recreate race exists.
Missing/changed pinned definitions raise `ConflictError`; native stale/unlisted/
malformed tracking rejects and preserves the full batch, including adjacent refs.
Lookup-based pop reads/deletes in one writer; a previously returned handle never
refreshes. Retarget returns a new handle with **empty** runtime options, preventing
implicit credential carry-over to another endpoint. The old handle is unchanged.

`origin.refs.heads[name]` / `.tags[name]` return immutable `RemoteRef` selectors
(`remote`, `kind`, `name`), not current-tip observations. Same-name kinds differ;
there is no enumeration, existence inference, current `id`/`value`/`dag`, detached
authoring or remote-ref deletion. Construction/definition lookup/ref selection
never open a target, launch/discover an adapter, perform a handshake or read local
tracking. Offline `repo.refs.remotes[name].heads/.tags` remain pinned `Commit`s;
tracking `tag_name=None`, same-ID local tag aliases and local origin are unchanged.

`origin.with_options(**kwargs)` is in-memory only: `timeout`, `ssh_config`,
`manifest_cache`, `piece_budget`, `runtime_options`. Inputs/accessors are defensive
copies, repr omits target/options, no hidden defaults are introduced, each supplied
key replaces its previous value (`runtime_options` replaces the whole JSON object),
and `None` removes a key. Exact validation and bounds belong to the owning API.
Only canonical descriptor bytes enter existing `meta/remotes`; no credentials,
runtime options, sync state/cache/staging or new LMDB entity is created. The LMDB
diagram was reviewed against sources: existing DMLR, both-kind exact-prefix guard,
metadata/non-root and no-network boundaries are unchanged, so no diagram edit is
needed. Top-level Python modules only; core/builtin/calls/remotes/CLI plumbing,
native schema 2, receipts, profiles and optional separate S3 packaging remain.

### Design and cross-review

Before runtime edits, both reviewers independently agreed APIs/guards/secrets/
ownership, inspected owning contracts/native helpers and checked the finite design.
Independent review also covered the complete sketch, cumulative M1–M4, Windows
reliability handoff and actual native/runtime/plumbing; the peer completed some
of that broader reading during implementation review, not before runtime edits.
Both freshly ran pinned Quint **0.33.1** TLC on the [M5 finite design](../spec/remote_descriptors_design.qnt):
**24,193 generated / 193 distinct states, depth 2, empty queue**. Six genuine
invariant-violation controls reject refreshed pins, blind pruning, kind aliasing,
partial publication, eager lookup IO and orphan reuse. Bounds/assumptions and
commands are in the [test guide](../tests/README.md#spike-2-m5-typed-remote-descriptors).
Both also inspected and freshly rechecked the existing named-remote model:
**13,877,441 generated / 15,153 distinct states, depth 10, empty queue**, plus all
four genuine controls. Neither finite check is inherited implementation proof,
native/codec/crash/ABA, unbounded concurrency or liveness evidence.

### Fresh frozen-source validation and preservation

Final gates ran **fresh and serially**, first invocation each on the final
relevant sources. The path-sorted per-file SHA-256 manifest covers **427 source
files**, excluding only this informative cumulative evidence document; digest:
`3d1d706d57b4134c53b6e3a43f94b0a69c6e35191a764368b0b3b5a7215a54dc`.
Both reviewers independently verified bytes and the complete source set. Packaging's
six generated adapter `.egg-info` files were removed; the exact 427-file set
and every original byte match again. No frozen gate input changed afterward.

- `nix develop .#quint -c ./scripts/check.sh --quint`: **89/89 suites OK**, zero
  failures, exact complete unsliced inventory audit. This is the 87-suite baseline
  plus the public descriptor workflow and remote porcelain suite; Windows has
  one existing Unix-only suite absent, not a local Windows OS result. All **107
  porcelain cases** (94 preserved + 13 M5), **26 live public M5 workflow modes**,
  **38 named-remote helper modes** (36 preserved + two recursive runtime-field
  exclusions), core one-call/native/binding histories and earlier M1–M4 behavior
  remain active. The new workflow uses closed golden raw LMDB inventories,
  actual test-only malformed opposite-kind keys/values, guarded both-kind pruning,
  stale/missing pins and genuine synthetic oracle controls; runners report,
  Quint decides. Unit-only late fault injection checks Python transaction abort,
  not a new native map-exhaustion or crash proof.
- Fresh pip-enabled CPython **3.13** under `nix develop .#quint` ran
  `python -B tests/check_packaging.py --build-dir build/spike2-m5-final-packaging-check
  --log-dir build/spike2-m5-final-packaging-logs`. Both wheel audits and isolated
  core-only/adapter-only consumers passed. The actual installed core wheel ran
  all **107 cases**, **nine smokes** (eight preserved plus M5-only), all **26 public
  descriptor / 38 helper** modes, **28 binding histories**, **68 filesystem/SSH**
  tag cases and prior **71 executable + 31 CAS** cases / **23-attempt M4-only** smoke.
  Installed CLI/maintenance/staging/receipt/head-delete/CAS-GC and S3 SDK/SigV4
  loopback passed (**29/29 each**, single/two-target). The core remains dependency-free,
  uses top-level installed modules and contains no test supervisor/fault helper.
  Existing explicit opaque head-only fixture ancestry skips are not new passing
  tag/native evidence; no external AWS/IAM/TLS, real-host SSH or full-Spike-2 result
  is claimed. No native ABI or memory-critical runtime changed, and no new native
  memory/Valgrind claim is made.
- A second independent consumer installed the actual final core wheel outside
  the checkout, confirmed installed-only module provenance and zero runtime
  dependencies, and reran all **107 cases**, M5 smoke, **26 public workflows** and
  **38 helper modes**, including their synthetic controls. All passed.
- Both independently reviewed all contributions, owning contracts, finite models,
  live application/core separation, packaging and substantive fixes. Review
  strengthened malformed canonical-target reads, public orphan-prefix rejection,
  exact whole-inventory rollback and clearing runtime credentials/options on
  retarget. Both reran focused checks and the other contribution. Markdown links
  and whitespace checks passed. The unchanged LMDB diagram was source-reviewed,
  not newly browser-validated; no storage/displayed-boundary change was needed.
- Reliability remains unchanged: semantic **30-second inactivity**, maximum **256**
  finite completed-work checkpoints, Wire **10s** and worker **30s**, existing
  negative controls, full attempt-scoped artifacts, two strict disjoint Windows
  slices and protected aggregate, with no timeout/budget/guard relaxation.

The first complete 89-suite and packaging runs also passed against manifest
`6aca6b92b003f05af884ce0b1a40d089cd611ebfd3bd878fab30f63ee2884ccf`.
Final review noticed the preserved M4 smoke's status line still said “M5/M6 remain
deferred.” Only that output string changed to “not full Spike 2 acceptance”; its
23 cases/assertions did not change. Both independently checked the correction.
A new manifest was created and both complete serial gates were rerun fresh; the
liaison executed the gates, while the peer independently verified manifests/logs
and reran focused/installed checks. The old results are historical, not substituted
for the final corrected identity.

Development/setup failures are not passing evidence: initial finite-model reserved
variable/conjunction syntax and missing Java, initial workflow-oracle typechecks
using unsupported list/string operations (corrected before the first live pass),
a Meson setup using nonexistent
`-Dquint` instead of `-Dquint_tests=true`, and an old-model control invocation
without its `controlInit` (which correctly found no violation from empty state).
Correct invocations passed/genuinely violated as appropriate. No failed final gate,
blind retry, waived safeguard or acceptance exception was used. Temporary evidence:
`/tmp/dml-m5-final-quint.log`, `/tmp/dml-m5-final-packaging.log`,
`/tmp/dml-m5-liaison-design.log`, `/tmp/dml-m5-liaison-existing-model.log`,
`/tmp/dml-m5-peer-reviewed107.log`, `/tmp/dml-m5-peer-final-wheel-check.log`,
`build/core-check-quint/meson-logs/` and
`build/spike2-m5-final-packaging-logs/`. Build/temp paths are disposable; this
record and the PR delivery record preserve summaries rather than those paths.

Work started from verified PR [#104](https://github.com/micha/dml/pull/104),
**MERGED**, all **ten** checks successful, `origin/master`
`3cf8d1c29b1ce52cdf0967b3445f731db7afdd28`, tree
`b4ed6591665254831f8210083d12eca0dd3715b0`, in fresh outside-build worktree
`/tmp/dml-m5`, branch `feat/python-porcelain-spike2-m5`. The original reliability
checkout stays clean at `9b1c08f`; `/tmp/dml-m3-continuation` at `4bc2eaf`,
`/tmp/dml-m4` at `1394b48`, archive `57c7e50`, original local master
`e2d401ed0cf4614f7c9856557307b479d751688a` and prior branches/drafts/user work
are preserved. No previous draft was imported or used as fresh evidence.

The separate M5 PR delivery record owns actual final-head **ten-check** hosted
outcomes, both Windows artifacts' exact inventory/control evidence, and supported
guarded **rebase** merge SHA/tree after verification. Local Linux and previous
milestone results do not substitute. This avoids a self-referential post-green
source commit; an incomplete/failed/canceled check is never passing evidence.

### Explicit M6 continuation boundary

A fresh M6 team must use these merged identities and implement guarded network
push/fetch/pull/head deletion, confirmed-ACK-only tracking advancement,
`SyncOperation` load/lookup/resume and conservative auto-state lifecycle/uncertainty,
fetch-all, final sketch acceptance audit and an actual full-Spike-2 smoke.
No `.fetch`, `.push`, `.pull`, `.prepare`, `SyncOperation` or remote-ref-delete stub
is installed by M5. Future call kwargs must use the same external-options boundary;
explicit call options should override in-memory options without changing saved
identity, and runtime object replacement must remain unambiguous.

`Remote._check_current(tx)` is the shared private pre-external-action seam: compare
saved canonical bytes against the original pin inside a caller-owned short local
transaction; never substitute a newly looked-up target. A successful check is a
snapshot observation, **not a reservation or lock across network IO**. M6 must
recheck identity as needed before local publication and design the concurrent
retarget/in-flight operation boundary without holding a native writer over IO.
Guards remain value-based; identical-byte ABA is undetectable. Endpoint trust,
external credentials and native open/thread/one-transaction lifetime still apply.
Descriptor identity remains inspectable after close, but new selection/options/
mutations require the original open Repository; it is not a detached capability.

Preserve the narrow M4 executable-tag prepare ordering (validated local operands
then read-only capability/bounded metadata and clean close **before** capture/state),
without inheriting that handshake on M5 lookup. Preserve schema-1 rejection,
absent-only fresh tags, exact historical typed receipts, original preflight ETag
CAS, all-parent closure/no damaged-root repair, full head/tag/receipt CAS retention,
explicit GC, no implicit adoption and no automatic unknown-outcome resubmission.
Spike 3 execution/maintenance/history remains out of scope. **Stop after M5.**

## M6 guarded synchronization, recovery and complete Spike 2 audit

### Base, interfaces and preservation

This fresh final team verified PR [#105](https://github.com/micha/dml/pull/105)
**MERGED with all ten checks successful**, fetched `origin/master`
`c17d6b070d35708a774e30f19f5a2ecb6592430c`, tree
`532b02065930a2920e2a4e401d46e663e34aabd3`, and created outside-build worktree
`/tmp/dml-m6`, branch `feat/python-porcelain-spike2-m6`. The original reliability
checkout stays at `9b1c08f`; original local master
`e2d401ed0cf4614f7c9856557307b479d751688a`, M3 continuation `4bc2eaf`, M4
`1394b48`, M5 `8ca39b5`, archived M3 `57c7e50`, every prior ref/draft and user
work are preserved. No old checkout, unmerged draft or inherited passing result
was substituted for this base or fresh validation.

The pair agreed exact signatures/evidence before implementation, independently
reviewed actual native/runtime/porcelain/models, and received the lead's approval
for the necessary additive atomic native boundary. Owning contracts were updated
first: [Python sync](spec/python.md#guarded-synchronization-porcelain),
[SyncOperation](spec/python.md#syncoperation-state-and-recovery), and
[definition-guarded receive](spec/transfer.md#definition-guarded-tracking-receive).

- `Remote.prepare(source, *, state=None, operation_id=None, **options)` returns
  `SyncOperation`; `push` with the same operands returns a tracking-neutral-origin
  `Commit`. Pinned Head name/ID or observed local-tag origin selects the source,
  never reverse ID inference. Sole head guard is observed local tracking or
  absence; fresh tags require absence even at the same tip.
- `RemoteRef.fetch(commit=None, *, state=None, operation_id=None, **options)`
  receives only its matching typed tracking label. Exact bytes or same-Repository
  snapshots pin selection. `Remote.fetch` returns separate name-preserving head/tag
  maps; `repo.remotes.fetch` adds remote-name maps. Bulk can leave earlier progress;
  failing selectors/remotes are exposed even before a resumable checkpoint.
- `pull(head, *, ff_only=True, state=None, operation_id=None, **options)` fetches
  then merges into the entry-pinned Head. Divergence/staleness leaves fetched
  tracking, not an implicitly adopted local head. Remote head deletion uses only
  the local tracking ID and preserves local refs/tracking, remote tags and receipts.
- `SyncOperation.load(state, *, repository=None, **options)` is offline.
  `lookup` returns a historical bytes ID without local/source/payload access or
  tracking mutation. `resume` requires the original open Repository or explicitly
  attached same-physical new-open wrapper, uses original sealed typed intent and
  guards, and never silently reopens/replaces a user handle or retries unknown IO.
- Attempt and independent ACK markers preserve uncertainty and known remote
  success across reload/local failure. Known-ACK local CAS/definition failure is
  not relabeled unknown or rollback. Auto cleanup requires original temporary
  path/device/inode ownership; copied/moved/replaced and explicit state are not
  silently deleted. Runtime options remain defensive, external and nonserialized.
- The new head/tag native imports compare explicit remote-name definition bytes
  and original tracking guard in the same receiving writer before insertion.
  Confirmed push similarly checks definition and tracking in one short already-
  local writer. Legacy APIs remain unchanged. Live handles are borrowed for
  capture/materialization/import, never second-opened or closed by sync. A weak
  defensive registry rejects known physical aliases/FS targets; raw-core handle
  restrictions remain the caller's responsibility.

### Finite design and independent substantive review

Before initial production changes, both reviewers independently ran the boundary-
combination model with pinned Quint **0.33.1** TLC: **6,913 generated / 49 distinct,
depth 2, empty queue**, with all eight genuine invariant-violation controls.
Its whole-trace macro abstraction enumerates independent boundary snapshots and
outcomes; it alone does not establish sequential ordering. At the lead's explicit
review request, the pair added and independently checked the sequential lifecycle
supplement before durable marker fixes: **783 generated / 456 distinct, depth 11,
empty queue**, plus eight genuine causal controls. It separates attempt durability,
IO/clean close, rival definition/tracking writes, ACK persistence, local publication,
cleanup and unknown→offline load→lookup/original-intent resume. Controls reject
premature ACK, lost guard/definition, unsafe cleanup, forgotten attempt/ACK,
lookup publication and refreshed resume. Bounds, assumptions and commands live in
[the test guide](../tests/README.md#spike-2-m6-synchronization-and-full-acceptance).
Neither model proves native/codec/OS-crash/ABA, unbounded concurrency or liveness.

Each reviewed the other's contribution and rechecked substantive fixes. Review
caught the otherwise unsafe precheck/import race (resolved by the additive native
writer guard), lost recovery state on a loaded retry's local precheck failure,
missing durable known-ACK state, same-ID CAS suppression, mutable pull-handle
refresh, missing bulk failure context, changed live-path identity, and copied
owned-state deletion. The last had a genuine before/fix regression: the old code
removed the copied caller directory after actual publication; the identity-bound
fix preserves it. Tests also cover actual native malformed/late failure/output
boundaries, alias/weak wrapper lifetime and original tag snapshots after deletion/
recreation. The diagram changes only depicted importer/ACK/external-state boundaries;
schema 2, twelve families, DMLR and DMLP layouts remain unchanged.

### Whole-sketch and original-roadmap acceptance map

This is a final included-scope audit, not a new feature roadmap. The original
[Spike 1 included scope and Spike 2 roadmap](python-porcelain-spike1-handoff.md#scope-of-spike-1),
[complete sketch](python-porcelain-sketch.md) and the earlier
[Spike 1 acceptance audit](python-porcelain-spike1-progress.md#final-original-spike-1-acceptance-audit)
were rechecked against current contracts, sources and active fresh tests.

| Included target | Implemented ownership and active acceptance |
| --- | --- |
| Explicit repository lifecycle/default root/no resurrection/ref-less CLI; pinned Head/immutable Commit and all head mapping operations | Python Repository/snapshot contract; preserved foundations/ref/lifetime suites and Spike 1 smoke |
| DAG authoring/reassignment/abort/CAS/linear history; Node vs Dag; cross-branch computational provenance | Builder/reader contracts; preserved authoring, collections, deep/projection/retention suites and full original Spike 1 flow |
| Ten strict datums, canonical duplicates, Uri, fresh values, lossless Python-colliding/unhashable collections, explicit Map/Set | Datum/collection contracts; preserved exact input/native edge tests, collection smoke, zero runtime dependencies |
| Genuine bounded-LCA three-way merge, FF/no-op/divergence/conflicts, all stale paths and ordered parents | Guarded local merge contract; preserved merge topology/native-fault tests and both full acceptance smokes |
| Native create-only local tags, same-ID explicit local origin, full closure retention/schema compatibility | Repository tags/origin contracts; native local tags/GC/compaction, binding histories, tag suites/smoke; no detached authoring |
| Typed head/tag tracking namespaces, offline inspection/pruning, atomic guard/rollback and native already-local advance | Repository tracking/Python offline contracts; typed native faults/core replay/installed consumer, tracking suites/smoke |
| Filesystem/restricted-SSH/executable/CAS typed tags; absent-only publication, exact historical receipts, full all-parent retention and explicit GC | Transfer/incremental/adapter contracts; all earlier M3/M4 real workflows, native inventories/faults, CAS lifecycle/SDK loopback; no old-layout migration or damaged-root repair |
| Typed descriptor CRUD/create-only, both-kind atomic prune/retarget, offline lazy selectors and external replace/clear options | Python remote contract; preserved 26 public M5 and 38 helper modes, raw inventories/controls, descriptor suite/smoke |
| All-remotes/all-refs/per-ref exact-pin fetch with kind/name/source retained; no implicit adoption | Guarded sync contract; 58 separate live Quint workflows, focused public cases, full 41-check Spike 2 smoke and actual installed SSH/S3 consumer |
| Pinned head/tag push, sole tracking expectation, absent-only tags, confirmed clean ACK then strict local CAS/definition check | Sync/native guard contracts; real separate-process post-ACK races, lost reply/close, paused/native source faults, typed receipts and installed consumer |
| Fetch-first pull, default FF, stale/divergent local head preservation, guarded remote head delete without local pruning | Sync/merge/delete contracts; public workflows/units/full smoke and actual installed backend deletion/receipt checks |
| Public SyncOperation/typed unknown+paused errors; auto vs explicit state; offline load, exact lookup/resume, no credentials | State contract; cross-process recovery, marker/ownership/identity tests, real lost-response backend recovery and payload/source-free lookup |
| Pure top-level installed modules/public exports/legacy core,builtin,calls,remotes,CLI | Meson/public exports/wheel audits, isolated core-only and adapter-only consumers; no S3 SDK dependency or fault supervisor installed in core |

The new `porcelain_spike2_smoke.py` runs the full **41-check M1–M6 flow** through an
owned initialized filesystem endpoint, not an external `dml-peer` assumption.
`smoke_porcelain_backends.py` independently exercises new public methods through
actual installed local restricted OpenSSH and actual installed SDK/SigV4 S3 HTTP
loopback. Earlier smokes remain active rather than relabeled full acceptance.

Approved clarifications/limits are explicit: bulk is sequential/non-atomic and may
partially progress; selectors remain lazy/offline until explicit action; lookup
is historical and never publishes tracking; resume requires explicit live binding
and may conflict after an earlier local publication rather than widen guards;
self/already-open filesystem targets reject; retarget is not cancellation or an IO
reservation; value ABA, trusted endpoints/stable paths, explicit capacity and
non-pinning snapshots remain. No external SSH-host deployment, AWS/IAM/TLS,
maximum-size, unbounded concurrency or power-loss guarantee follows. Spike 3
`func`/execution/closures/reuse, maintenance/history/provenance inspection remain
**deferred without public stubs**. Native maintenance/CLI plumbing is preserved.

### Fresh final evidence and delivery

The corrected final ASCII-status source freeze covers **437 files**, excluding
only this informative cumulative progress document. The path-sorted canonical JSON
per-file SHA-256 manifest digest is
`68df01e75a84ad845cdfe5ed353b4bca75d78aef657caa300c4c94a1016174a1`.
Both reviewers independently verified every byte and the exact set before/after
validation. Packaging generated exactly six owned adapter `.egg-info` files; those
build outputs were removed and the complete 437-file source set matched again.
No frozen runtime/model/test/contract input changed afterward.

The liaison ran the corrected complete gates **fresh and serially**, first
invocation each on this corrected identity; the peer independently checked their
logs/manifests and reran focused/installed consumers:

- `nix develop .#quint -c ./scripts/check.sh --quint`: **93/93 suites OK**, zero
  failures, exact complete unsliced inventory with final `verified=True`. Expected
  Windows registration is 92 (one existing Unix-only wrapper absent), not a local
  Windows OS result. Includes all **141 porcelain cases** (107 preserved plus 34
  M6), new **58** real public workflows and **41-check** full Spike 2 smoke, the
  new one-CAPI native guarded-receive history and **30 public binding histories**,
  preserved **26 M5 public / 38 helper**, **68 FS/SSH**, **71 executable + 31 CAS**
  cases and earlier native integrity/retention/GC/schema checks.
- Fresh pip-enabled CPython **3.13** under `nix develop .#quint` ran
  `python -B tests/check_packaging.py --build-dir
  build/spike2-m6-ascii-packaging-check --log-dir
  build/spike2-m6-ascii-packaging-logs`: both wheel audits and isolated
  core-only/adapter-only consumers passed, including **141 cases, ten smokes**
  (nine preserved plus the new full acceptance), new **58** workflows,
  **30 binding histories** and previous CLI/maintenance/staging/receipts/head-delete/
  CAS-GC workflows. Actual SDK/SigV4 S3 loopback passed **29/29 each** single/two
  target, including independent native all-parent readback and real GC/tag/receipt
  retention. Existing explicit opaque-fixture ancestry skips are not new native/
  tag evidence. Core `Requires-Dist` stays empty; no test supervisor/fault state or
  nested Python package is installed.
- Both independently installed the **actual corrected packaging wheels** in fresh
  outside-checkout core-only/adapter-only environments and verified site-packages
  provenance and no core SDK dependency. The liaison independently repeated all
  **141 cases and ten smokes**; the peer repeated all **34 M6 cases and 41 full
  acceptance checks**. Each independently passed **28 actual new-public-API
  backend checks**: **14 real local restricted OpenSSH + 14 actual SDK/SigV4 HTTP
  S3 loopback**, with no patched installed methods. Initial push sent **2,507**
  record-body bytes, deduplicated tag push **zero**, fetch received **2,395**;
  actual lost final reply sent **382**, remained `outcome_unknown` and did not
  advance tracking. Exact lookup/resume after payload deletion and lookup after
  head/local-source retirement used **zero record-body bytes**. SSH observations
  count payload events; S3 observations count HTTP events. No external SSH host,
  AWS/IAM/TLS or deployment claim follows.
- Both independently freshly installed C public headers/archive and compiled/ran
  the strengthened consumer using **only installed inputs**, including both new
  definition guards, full rollback/output checks, native retention/GC and source
  preservation. Both freshly ran current native transfer faults under Valgrind
  **3.26.0**: **14,999 allocations/frees, zero exit blocks, zero errors** (large
  scratch-map address warnings are not faults). The liaison's allocation-byte
  total was **1,086,614,301**; path-sized allocations can differ between runs.
- Both cross-reviewed all contributions and independently rechecked substantive
  fixes. The peer independently replayed all **58** current-source public workflows
  and synthetic controls; the liaison independently replayed the peer's **34**
  focused cases/full **41** smoke. Offline Chromium checked nine cards/twelve key
  families, unchanged schema/DMLR/DMLP layouts, new displayed guard/ACK/external-
  state boundaries, keyboard reset and zero runtime errors; the screenshot was
  visually reviewed by both. Markdown accepted **758 local inline links in 42
  documents** before this evidence append; whitespace checks passed.
- Reliability remains unchanged: **30-second semantic inactivity**, maximum
  **256** finite completed-work checkpoints, Wire **10s** and worker **30s**, all
  **18** original negative configurations, **16** watchdog, **13** native-JSON and
  **14** actual-Windows-branch API-stub controls, strict disjoint Windows slices,
  attempt-scoped artifacts and protected aggregate, with no deadline/job-budget,
  control, assertion or guard relaxation. Linux stub results are not Windows OS
  evidence.

### Attributable validation failures and corrected fresh gates

The first frozen identity (437 files, manifest
`4c300eec2848c6c5c386d9acec725f60357754557f9b4c4c18a4635f173b9c6b`)
passed the complete **93/93** gate, but packaging stopped at the preserved
M5-only smoke: its historical assertion still required a lazy RemoteRef to have
**no `fetch` method**. This was an attributable test compatibility oversight,
not a runtime failure, waiver, inherited passing result or permission to retry
unchanged. Both independently reproduced the exact old assertion failure and
checked the correction: retain all M5 offline CRUD/options/no-endpoint checks,
remove only `fetch` from absent snapshot attributes and assert its explicit method
is callable without invoking it. No runtime/model/timeout changed. A grep audit
found only intentionally network-free offline tracking handles still asserting
absence. The second manifest
`26319850d8ad08739d077677bd87e3a7fb9b5951e4a16432b260be5b7cde8ad7`
differs in **that smoke file only**. Both complete serial gates then passed fresh;
they were not replaced by the old 93-suite result.

That second identity was published as PR 106 candidate
`f2b454037df895c6fc59ec6a4b02b28496350324`, tree
`346ae0aa26ff8e3675ddceb8ed3c69778dc9df5c`. Hosted run **48233301381,
attempt 1** completed with **nine green / one failed**, never all ten green.
Both Windows core slices and aggregate passed their exact 92-suite union, but
Windows packaging failed while forwarding the new full acceptance smoke's status.
The child had actually passed **all 41 checks**, returned zero and produced no
stderr: its CP1252 stdout encoded the en dash in `M1–M6` as byte `0x96`.
The existing packaging supervisor decoded UTF-8 with replacement, then its CP1252
stdout could not encode `U+FFFD`, raising `UnicodeEncodeError`.
Both independently inspected the actual attempt-scoped child artifact and
reproduced that exact output pipeline. The sole further source fix replaces the
**status-line en dash with ASCII `M1-M6`**. No assertion, runtime, model, guard,
encoding supervisor, deadline or budget changed. Both independently ran the actual
41-check child under CP1252 and the identical parent output pipeline: genuine old
control failed, corrected child/pipeline passed. The final 437-file manifest above
differs from the published second identity in **that status file only**.

Both complete gates were then run **fresh and serially again** on this final
ASCII identity, as reported above, followed by both independent actual-wheel
installed/real-backend consumers. Historical local/hosted passes are not
substituted for the final gates or new exact-head hosted delivery. All runtime
wheels remain byte-identical because both corrections affect noninstalled tests.

Core wheel SHA-256:
`3eb7ed9a3511e96558eb7a11500733fa64866bb428c173dd6d0791e2751002a5`;
adapter wheel SHA-256:
`96138dc2802e29b01e70c3612a120303f907b71a7227d7ce2251e427bbc19af5`.
Other development/setup failures are not passing evidence: login-shell PATH
selected host Quint 0.34 before corrected pinned commands; initial model reserved
names/assignment precedence and workflow List/Map syntax or uncopied fixture
imports stopped before verdicts; an obsolete focused test name stopped before
execution; initial workflow observation omitted successful fetch's operation ID.
Each was corrected and independently checked. The copied-owned-state bug had a
genuine before/fix regression, not a hidden retry. No safeguard was bypassed.

Temporary final evidence includes `/tmp/dml-m6-ascii-final-quint.log`,
`/tmp/dml-m6-ascii-final-packaging.log`,
`/tmp/dml-m6-{liaison,peer}-ascii-final-installed.log`, corresponding final public
backend logs/reports, both CP1252 controls, model/control and installed-C/Valgrind
logs, `build/core-check-quint/meson-logs/` and
`build/spike2-m6-ascii-packaging-logs/`. Initial/second gate logs, failed Windows
packaging artifact/output and the second source manifest are preserved separately.
These are disposable; this record and hosted delivery preserve summaries, not
reliance on temp paths.

A user pause followed the final fresh serial gates. Direct continuations reached
both teammate sessions before the controlling assigner confirmed the coordinated
team resume; only read-only reconciliation and fresh outside-checkout installed
consumers ran in that interval. No source edit, commit, push, new CI run or merge
occurred during it, and nothing was undone. A renewed coordination hold was
honored. The controlling user then explicitly selected **Resume milestone 6**,
authorizing final validation, the Windows fix push and merge only after all checks
pass. Delivery resumed under that confirmation. Paused or incomplete work is not
claimed as delivery.

The PR delivery record owns exact-head ten-check hosted outcomes, both Windows
artifacts' exact disjoint inventory union and supported guarded **rebase merge**
SHA/tree. Incomplete/failed/canceled attempts are never counted passing. This
external identity record avoids a self-referential post-green source commit.
**STOP after verified M6 delivery; no Spike 3.**

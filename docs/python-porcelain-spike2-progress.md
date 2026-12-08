# Python porcelain Spike 2 milestone progress

Status: M1 local tags implementation and cumulative continuation handoff. Later
milestones below are authorized direction, not implemented contracts or validation.

## Authority boundary

This document owns Spike 2 milestone scope, implementation seams, evidence and
continuation notes. [Local repository](spec/repository.md) and
[Python APIs](spec/python.md#local-python-porcelain) own implemented contracts.
The [API sketch](python-porcelain-sketch.md) is non-normative. Preserve the
[Spike 1 evidence](python-porcelain-spike1-progress.md) and its unmerged draft;
none of that evidence substitutes for fresh Spike 2 gates.

## Agreed sequential roadmap

Each milestone uses a fresh team, a separately reviewed and merged PR, and fresh
validation of its actual sources. Stop after M1; the next team begins from its
merged interfaces, not an unmerged implementation or inherited test result.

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

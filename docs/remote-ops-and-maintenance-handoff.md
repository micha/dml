# Remote operations and maintenance spike: implementation plan and handoff

Status: Non-normative completed implementation plan and session handoff.
All five milestones are implemented; the as-built contracts linked below own behavior.

## Authority boundary

This document records the agreed design and five-milestone implementation plan
for completing DML's remaining remote synchronization operations, CLI
merge/pull, remote/local maintenance administration, and maintenance porcelain
before beginning Spike 3 (`func`s, closures, execution adapters, and
provenance inspection). It is a working plan, not an as-built specification.
For currently implemented contracts, see [spec/python.md](spec/python.md),
[spec/repository.md](spec/repository.md), [spec/transfer.md](spec/transfer.md),
[spec/incremental-sync.md](spec/incremental-sync.md),
[spec/remote-adapters.md](spec/remote-adapters.md), and
[spec/cli.md](spec/cli.md). For validation rules, see
[validation-policy.md](validation-policy.md). For overarching direction, see
[design-decisions.md](design-decisions.md).

All code and CLI examples below are informative.

## Pre-1.0 development assumption

This is a pre-`v1.0.0` green-field repository (see
[spec/AGENTS.md](spec/AGENTS.md#pre-10-development)). Do not add migration
layers, legacy compatibility shims, or version-negotiation fallbacks for older
pre-1.0 binaries, ephemeral development repositories, or saved operation state.
Keep changes clean, direct, and minimal. `daggerml` MUST retain zero
third-party runtime dependencies; `dml-remote-s3` remains the sole owner of
Boto3.

## Summary of agreed design decisions

1. **Guarded remote tag deletion:**
   - Mirror existing [guarded remote head deletion](spec/incremental-sync.md#guarded-remote-head-deletion)
     for tags across filesystem (`LocalEndpoint`), restricted SSH, executable
     repository adapters, CAS/S3, CLI, and Python porcelain.
   - Always requires an exact expected 16-byte commit ID (never `absent`, no
     force/unconditional delete, no automatic retry on `outcome_unknown`).
   - Preserves all local refs/tracking, other remote refs, historical receipts,
     and immutable objects/staging.
   - Porcelain exposes `del origin.refs.tags[name]` using local
     `repo.refs.remotes[remote].tags[name]` as its sole expected guard.

2. **CLI `merge` and `pull`:**
   - Extract the existing porcelain [guarded local merge](spec/python.md#guarded-local-merge)
     implementation (`Head.merge` — bounded iterative genuine-LCA traversal,
     default `-X ours` all-LCAs consensus, opt-in `strict=True`, `ff_only=True`,
     and pinned expected-head CAS) into one shared internal helper so CLI and
     porcelain cannot drift.
   - Add `dml merge` and `dml pull` to the unified `dml` CLI. `dml pull` keeps
     fast-forward-only (`--ff-only`) as its default, matching porcelain
     `origin.pull(head, ff_only=True, strict=False)`, with explicit `--merge`
     for default `-X ours` merging and `--strict` for fail-closed 3-way merge.

3. **Guarded force push (lease-checked non-fast-forward head updates):**
   - Applies to **heads only**; tags remain create-only (reject `force=True`
     with `INVALID_ARGUMENT`).
   - Always requires an exact `expected` tip guard (`--force-with-lease`
     semantics; never unconditional blind overwrite). Relaxes only the
     fast-forward ancestry check while still verifying the replaced local tip
     is not structurally damaged.
   - Binds `force` into receipt identity so a force-push operation ID can never
     falsely match a normal fast-forward intent or vice versa.
   - Advertised via explicit wire/adapter capability (`force_push`), supported
     in CAS `ObjectStoreEndpoint`, CLI (`--force`), and porcelain
     (`origin.push(head, force=True)` / `origin.prepare(head, force=True)`
     using local tracking head as sole expected guard).

4. **Timestamped push receipts, explicit age-based pruning, and opt-in auto-TTL:**
   - Record UTC creation timestamps (`created_at`, `uint64_t` Unix epoch
     seconds) in both native DMLP receipts (caller-supplied timestamp in C API
     for deterministic core replay) and CAS `metadata.json` receipts.
   - Receipt matching for retry/lookup compares exact intent (including `force`
     and kind) and ignores `created_at`; exact-token guarded deletion continues
     to compare exact stored bytes (including `created_at`).
   - Support explicit age-based pruning (`dml receipt prune --older-than ...`,
     `repo.receipts.prune_older_than(...)`, `origin.receipts.prune_older_than(...)`).
   - Support opt-in automatic receipt TTL (`dml serve --receipt-ttl ...` for
     native SSH and configurable `receipt_ttl_seconds` policy on CAS stores)
     that atomically prunes expired receipts during publish/GC. Default is
     **disabled** (no silent receipt expiry unless explicitly configured).

5. **Atomic multi-ref updates (push/delete batches and atomic multi-ref fetch):**
   - Generalize native DMLL framing to multi-root **DMLL v2** (`root_count >= 0`:
     `0` for delete-only batches; `>= 1` for a single deduplicated
     dependency-first closure where every object is reachable from at least one
     root commit).
   - Native C core provides atomic multi-ref push/delete publication (up to 256
     unique `(kind, name)` operations across heads/tags, supporting `PUT`,
     `FORCE_PUT` [heads only], and `DELETE`) with one atomic **DMLP batch
     receipt** in a single LMDB write transaction; any guard/validation failure
     rolls back the entire batch.
   - Native C core provides atomic multi-ref tracking receive (single
     definition-guarded LMDB write transaction advancing all fetched tracking
     heads and tags together).
   - Supported across filesystem, restricted SSH / repository adapters
     (`atomic_batch` capability), CAS/S3 (single ETag-guarded `cas_metadata`
     batch update), CLI, and porcelain (`origin.update(...)` / multi-ref
     `origin.push([...])` / atomic `origin.fetch()`).

6. **Reachable-only non-filesystem fetch staging recovery:**
   - Extend restricted SSH and repository-mode adapters with an explicit
     `reachable_recovery` capability (`recover_select`).
   - When remote sidecar staging was cleaned up during a paused fetch, the
     server reconstructs staging for the exact saved `root` commit **only if**
     `root` is still reachable from a live head or tag on the server (preserving
     the untrusted wire privilege boundary—never serving arbitrary unreachable
     commits).

7. **Privilege-gated remote native GC and remote staging cleanup:**
   - `dml serve` adds explicit opt-in flags `--allow-gc` and
     `--allow-staging-cleanup` (both **off** by default so routine sync
     endpoints keep least privilege).
   - SSH and repository-mode adapters advertise `native_gc` and `staging_admin`
     only when explicitly enabled.
   - `dml gc --remote <name>` extends beyond CAS to support native remotes
     (filesystem, SSH, repository adapters), pairing read-only integrity
     inspection with atomic `dml_txn_collect_garbage`.
   - `dml staging inspect|cleanup --remote <name>` delegates to
     `_staging_admin.py` on the remote endpoint under exact inspected token +
     `--quiescent` (matching local staging cleanup).

8. **Caller-state inspection and safe cleanup:**
   - Add `_state_admin.py` using `_staging_admin.py`'s no-follow containment
     and exact-token discipline over either a single saved `--state` directory
     or a root directory of state directories.
   - Classifies entries as `completed`, `pre_mutation_failed`, `paused`,
     `outcome_unknown`, or `corrupt_or_foreign` (foreign files/symlinks block
     cleanup).
   - Refuses to delete `paused` or `outcome_unknown` states unless explicitly
     acknowledged (`--include-unresolved` / `allow_unresolved=True`).
   - Exposed in CLI (`dml state inspect|cleanup`) and porcelain
     (`SyncOperation.discard`, `dml.inspect_state`, `dml.cleanup_state`).

9. **Complete local and remote maintenance porcelain:**
   - Local `Repository`: `dml.open(path, read_only=True)`, `repo.stats()`,
     `repo.check()`, `repo.gc()`, `repo.compact(dest)`, `repo.log(...)` /
     `commit.history(...)`, `repo.receipts`, and `repo.staging`.
   - Remote `Remote`: `origin.gc_inspect()`, `origin.gc(...)` (CAS and native),
     `origin.staging`, and `origin.receipts`.

---

## Sequenced milestone plan

Execute these five milestones in order. Each milestone uses a fresh team, a
clean worktree under `worktrees/micha/dml/<milestone>`, finite Quint/TLC design
verification before runtime edits, independent cross-review, and a fresh serial
validation gate on frozen sources before moving to the next milestone.

### Milestone 1: Guarded remote tag deletion & CLI `merge` / `pull`

**Scope:** Zero C-core changes; pure Python sync, adapter, CLI, and porcelain.

1. **Finite design check:**
   - Extend `spec/remote_head_delete_design.qnt` (or add
     `spec/remote_tag_delete_design.qnt`) to cover guarded remote tag deletion
     across native, SSH/repository-adapter, and CAS stores: exact-ID guard,
     absent/mismatch rejection, preservation of heads/other tags/receipts/
     immutable data, no automatic retry on `outcome_unknown`, and rejection when
     `tag_delete` capability is absent.
   - Run pinned Quint 0.33.1 TLC safety + negative controls (missing expected
     guard, blind overwrite/retry after `outcome_unknown`, cross-kind head
     deletion, missing capability bypass) before editing runtime code.
2. **Remote tag deletion:**
   - `python/daggerml/_incremental_sync.py`: add `LocalEndpoint.delete_tag(ref, expected)`
     calling `core.txn_tag_delete_expected` inside one write transaction
     (matching `delete_head` status/error mapping and already-open/self-target
     safety).
   - `python/daggerml/_incremental_ssh.py`: advertise `"tag_delete"` in
     `features`; handle `delete_tag` RPC on server and `SSHEndpoint.delete_tag`
     on client (sticky `publication_attempted = True` before first write;
     reject missing capability with `unsupported_profile` before mutation).
   - `python/daggerml/remote_adapter.py`: allow `"tag_delete"` in repository-mode
     `features`; add `SubprocessRepoEndpoint.delete_tag(ref, expected)` with
     matching sticky unknown-outcome discipline and pre-mutation capability check.
   - `python/daggerml/_object_store.py`: add `ObjectStoreEndpoint.delete_tag(ref, expected)`:
     read metadata snapshot, verify `tags[ref]["root"] == expected`, remove
     only `tags[ref]` in one ETag-guarded `cas_metadata` write (preserving
     `tags: {}`, all heads, other tags, receipts, and immutable objects).
   - `python/daggerml/_porcelain_remotes.py` & `python/daggerml/_porcelain_sync.py`:
     enable `del origin.refs.tags[name]` (removing the current `TypeError` /
     `InvalidArgumentError` stub), using local `repo.refs.remotes[remote].tags[name]`
     as the sole expected guard, checking pinned remote definition, and
     preserving local tracking/tags/heads/receipts.
   - `python/daggerml/cli.py`: add `--ref-kind head|tag` (default `head`) to
     `dml ref delete` (both local and `--remote <name>`), keeping `--expected`
     strictly 32-lowercase-hex (never `absent`).
3. **Shared merge engine & CLI `merge` / `pull`:**
   - Extract the bounded genuine-LCA and tree-merge logic from
     `python/daggerml/_porcelain.py` into a shared internal module (e.g.
     `python/daggerml/_merge.py` — register in `python/daggerml/meson.build` and
     check `tests/packaging_audit.py` if needed) so `Head.merge` and CLI
     `merge`/`pull` execute identical logic.
   - `python/daggerml/cli.py`:
     - Add `dml merge <head> <source> [--source-kind head|tag|tracking|commit] [--remote <r>] [--ff-only | --strict] [--expected <head-id>]`
       (or clean explicit source selectors matching `dml log`: positional source
       head or `--commit ID` / `--tracking REMOTE NAME` / `--tag NAME`).
       Wait-free atomic CAS against `--expected` (or inspected head when
       specified), deterministic `--json` output schema (outcome: `noop` /
       `fast_forward` / `merged`, old/new commit IDs, parents).
     - Add `dml pull <remote> <ref> [--into <local-head>] [--ff-only | --merge] [--strict] [--expected <head-id>] [--state <dir>]`:
       defaults to `--ff-only` (matching porcelain `origin.pull`); `--into`
       defaults to `<ref>`; fetches remote head into tracking ref, then runs
       the shared guarded merge into `<local-head>`. On merge conflict or stale
       local head, leaves updated tracking intact and exits nonzero cleanly.
4. **Tests, smokes, and docs:**
   - Add Quint workflow rules/histories + runners for remote tag deletion across
     filesystem, restricted SSH, executable repository adapter, and CAS/S3
     (including `outcome_unknown` lost-reply, stale ETag, missing capability,
     and head/tag isolation).
   - Extend `tests/test_porcelain_sync.py`, `tests/test_porcelain_merge.py`,
     `tests/porcelain_spike2_smoke.py`, `tests/run_cli_workflow.py`, and
     `tests/smoke_porcelain_backends.py` (real OpenSSH + real SDK S3 loopback).
   - Update [spec/incremental-sync.md](spec/incremental-sync.md),
     [spec/remote-adapters.md](spec/remote-adapters.md),
     [spec/cli.md](spec/cli.md), [spec/python.md](spec/python.md),
     [python-porcelain-sketch.md](python-porcelain-sketch.md), and
     `tests/README.md`.
5. **Gate:** Fresh serial `nix develop .#quint -c ./scripts/check.sh --quint`,
   `python -B tests/check_packaging.py` (core `Requires-Dist` empty), real
   OpenSSH + S3 loopback smokes, Markdown link check, and `git diff --check`.

---

### Milestone 2: Timestamped push receipts, age/TTL expiry, & guarded force push

**Scope:** C core (`src/repo.c`, `src/transfer_file.c`, `include/dml/`),
`python/dml_core.c`, sync endpoints, CAS metadata, CLI, and porcelain.

1. **Finite design check (`spec/force_push_and_receipt_expiry_design.qnt`):**
   - Model guarded force push (head lease CAS, non-FF allowed, stale expected
     rejected, tag force rejected, force vs. non-force receipt separation) and
     timestamped receipt expiry (explicit age prune, opt-in TTL auto-prune on
     publish/GC, `outcome_unknown` recovery before vs. after expiry).
   - Run pinned TLC + negative controls before runtime edits.
2. **C core & thin binding:**
   - Cut over single-ref push receipts to **DMLP v5** (clean pre-1.0 format):
     - Header `DMLP\x05`, `flags` byte (bit 0 = `has_expected`, bit 1 = `is_tag`,
       bit 2 = `is_force`; reject `is_tag && (has_expected || is_force)` and
       any reserved bit), `created_at` (`uint64_t` LE UTC epoch seconds),
       `expected` (16B), `root` (16B), `stream_sha256` (32B), `ref_name`.
     - Explicit `uint64_t now_epoch_s` parameter on receipt-writing C APIs so
       core replay remains 100% deterministic.
     - Receipt matching compares exact intent (`flags`, `expected`, `root`,
       `stream_sha256`, `ref_name`) while ignoring `created_at`; guarded delete
       (`dml_txn_push_receipt_delete_expected`) compares exact stored bytes.
     - Add `dml_txn_push_receipt_prune_older_than(txn, cutoff_epoch_s, &removed, error)`
       (atomically removes receipts with `created_at <= cutoff_epoch_s` inside
       the caller's write txn; rejects malformed receipts with `INTEGRITY_ERROR`).
   - Add guarded force-push support (`DML_IMPORT_FORCE` flag or explicit
     `dml_repo_import_file_expected_force` /
     `dml_repo_import_incremental_file_expected_force_receipt` + optional
     `receipt_ttl_s` parameter):
     - Heads only; requires exact `expected` CAS; relaxes only fast-forward
       ancestry while still checking replaced local tip's direct links via
       `require_old(..., allow_non_ff=true)`.
     - If `receipt_ttl_s > 0`, atomically prunes receipts strictly older than
       `now_epoch_s - receipt_ttl_s` in the same publication transaction
       (never pruning the newly written receipt).
   - Expose updated/new primitives in `python/dml_core.c`.
3. **Sync, CAS, CLI, & porcelain:**
   - `python/daggerml/_push_receipts.py`: project `created_at` and `force` in
     receipt inspections for both DMLP v5 and CAS receipts; add strict duration
     parser (`<N>s|m|h|d`, positive integer seconds).
   - `python/daggerml/_object_store.py`:
     - Store `created_at` (int UTC epoch seconds) on CAS receipts and optional
       top-level `receipt_ttl_seconds: int | null` policy in CAS `metadata.json`.
     - Support `intent["force"] == True` for heads (skipping ancestry check,
       retaining exact expected head + ETag CAS + full preflight).
     - Support explicit `prune_receipts_older_than(cutoff)` and automatic
       expired-receipt pruning on publish / CAS GC when `receipt_ttl_seconds`
       is configured (never pruning the newly published receipt).
   - `python/daggerml/_incremental_ssh.py` & `python/daggerml/remote_adapter.py`:
     - Advertise `"force_push"` and `"receipt_expiry"` features.
     - Add `--receipt-ttl <duration>` to `dml serve` (default disabled).
     - Add `prune_receipts_older_than(cutoff)` RPC.
   - `python/daggerml/cli.py`:
     - Add `--force` to `dml prepare` and `dml push` (heads only, still requires
       `--expected`).
     - Extend `dml receipt prune [--remote <r>] --older-than <duration>` (and
       CAS policy configuration command `dml receipt ttl [--remote <r>] <duration|off>`).
   - `python/daggerml/_porcelain_remotes.py` & `_porcelain_sync.py`:
     - Add `force: bool = False` to `Remote.push` and `Remote.prepare` (heads
       only; sole expected guard remains local tracking head).
4. **Tests, Quint replay, Valgrind, installed-C, & docs:**
   - Core replay histories for DMLP v5 receipts, `created_at` matching vs exact
     delete, `prune_older_than`, force push CAS/non-FF/damage rejection, and
     opt-in TTL pruning on publish.
   - Native C fault/boundary tests + Valgrind + updated `tests/installed_maintenance.c`.
   - Workflow replay & real OpenSSH / S3 loopback checks.
   - Update [spec/repository.md](spec/repository.md),
     [spec/transfer.md](spec/transfer.md),
     [spec/incremental-sync.md](spec/incremental-sync.md),
     [spec/remote-adapters.md](spec/remote-adapters.md),
     [spec/cli.md](spec/cli.md), [spec/python.md](spec/python.md), and
     [lmdb-entity-diagram.html](lmdb-entity-diagram.html).
5. **Gate:** Full serial Quint + packaging + installed-C + Valgrind + loopbacks.

---

### Milestone 3: Atomic multi-ref updates (push/delete batches & atomic multi-ref fetch)

**Scope:** C core multi-root DMLL v2 + batch publication/tracking receive,
`python/dml_core.c`, sync/SSH/adapter/CAS batch protocols, CLI, and porcelain.

1. **Finite design check (`spec/atomic_multi_ref_design.qnt`):**
   - Model all-or-nothing batch push/delete (mixed head put/force-put/delete +
     tag create/delete), duplicate-ref rejection, single-ref conflict rolling
     back the whole batch, batch receipt `outcome_unknown` recovery, CAS
     single-ETag batch commit, and atomic multi-ref tracking fetch CAS.
   - Run pinned TLC + negative controls before runtime edits.
2. **C core & thin binding:**
   - **DMLL v2 multi-root stream (`src/transfer_file.c`):**
     - Supports `root_count >= 0` (up to 256 roots; `0` for delete-only batch,
       `>= 1` for single deduplicated dependency-first stream where every frame
       is reachable from at least one listed root commit; existing DMLL v1
       remains supported for single-ref transfers or cleanly shares the parser).
   - **Atomic batch publication (`include/dml/transfer.h`, `src/transfer_file.c`, `src/repo.c`):**
     - `dml_repo_apply_batch_file_receipt(...)` and
       `dml_repo_lookup_batch_push_receipt(...)`:
       - Bounded array (1..256) of unique `(kind, name)` `dml_ref_update`
         descriptors (`PUT`, `FORCE_PUT` [heads only], `DELETE`).
       - Single LMDB write transaction: match/create **DMLP v6 batch receipt**
         (stores `created_at`, batch count, canonical SHA-256 of sorted
         update descriptors + stream SHA-256), check ALL ref guards and
         ancestry/damage constraints before writing, insert missing objects
         once, apply ALL ref changes atomically, apply optional TTL prune, and
         commit. Any failure rolls back everything.
   - **Atomic multi-ref tracking receive:**
     - `dml_repo_import_file_tracking_batch_remote_expected(...)`: single
       definition-guarded LMDB write transaction validating pinned
       `(backend, target)` and ALL expected tracking tips, inserting missing
       objects once, and advancing ALL tracking heads/tags atomically.
   - Expose batch primitives in `python/dml_core.c`.
3. **Sync, SSH, adapter, CAS, CLI, & porcelain:**
   - SSH & repository adapters: advertise `"atomic_batch"` feature; add
     `select_batch`, `publish_batch`, and `lookup_batch` RPCs.
   - CAS (`_object_store.py`): upload shared missing pieces + per-root
     manifests once, run one unified preflight, then apply ALL head/tag
     updates/deletes + single batch receipt in **one `cas_metadata` ETag CAS**.
   - CLI: `dml push-batch` (accepting explicit batch specs / JSON plan with
     `--operation-id` and `--state`) and atomic `dml fetch --all` (single
     atomic local tracking receive).
   - Porcelain:
     - `origin.update(*, push=(), force=(), delete=(), state=None, operation_id=None, **options)`
       and multi-ref `origin.push([head1, head2, tag1], ...)` returning/using a
       single resumable `SyncOperation` with atomic local tracking advancement
       on confirmed ACK.
     - `origin.fetch(**options)` fetches all remote heads & tags into one
       deduplicated transfer and commits ALL local tracking ref updates in one
       atomic transaction.
4. **Tests, Quint replay, Valgrind, installed-C, & docs:**
   - Core replay histories for DMLL v2, batch rollback on partial conflict,
     duplicate target rejection, batch receipt retry/lookup, and atomic
     multi-ref tracking receive.
   - Native C fault tests (including mid-batch map-full rollback) + Valgrind +
     updated `tests/installed_maintenance.c`.
   - Real OpenSSH + S3 loopback tests for multi-ref atomic push/delete/fetch
     and batch `outcome_unknown` recovery.
   - Update all owning `docs/spec/*.md` files and `docs/lmdb-entity-diagram.html`.
5. **Gate:** Full serial Quint + packaging + installed-C + Valgrind + loopbacks.

---

### Milestone 4: Reachable-only non-filesystem fetch recovery, remote native GC, & remote staging cleanup

**Scope:** Pure Python sync endpoints, restricted SSH server, executable
adapter protocol, and CLI (zero C-core changes).

1. **Finite design check (`spec/remote_maintenance_and_recovery_design.qnt`):**
   - Model reachable-only SSH/adapter recovery (allows `root` reachable from a
     live head or tag; rejects unreachable/force-pushed-away/deleted `root`),
     privilege-gated remote native GC (rejected when `--allow-gc` disabled;
     blocked on integrity damage; atomic collection when clean), and
     privilege-gated remote staging cleanup (rejected when
     `--allow-staging-cleanup` disabled; exact inspected token + `--quiescent`
     required; partial failure requires reinspection).
   - Run pinned TLC + negative controls before runtime edits.
2. **Reachable-only non-filesystem fetch staging recovery:**
   - `python/daggerml/_incremental_sync.py`: add `LocalEndpoint.recover_select(ref_kind, ref, root)`
     which checks (in one read transaction) that `root` is reachable from a
     live head or tag before reconstructing exact staging pieces/manifest and
     verifying `stream_sha256` / `manifest_sha256`.
   - `python/daggerml/_incremental_ssh.py` & `python/daggerml/remote_adapter.py`:
     advertise `"reachable_recovery"` feature and `recover_select` RPC; wire
     fetch resume so missing remote staging falls back to `recover_select`
     instead of failing when the commit is still live-reachable (and fails
     cleanly with `not_found`/`invalid_state` when unreachable).
3. **Privilege-gated remote native GC & remote staging cleanup:**
   - `python/daggerml/cli.py` (`dml serve`): add opt-in `--allow-gc` and
     `--allow-staging-cleanup` flags (default both **False**).
   - `python/daggerml/_incremental_ssh.py` & `python/daggerml/remote_adapter.py`:
     - Advertise `"native_gc"` only when `--allow-gc` is enabled: expose
       `gc_inspect` (read-only integrity + stats report) and `gc_collect`
       (atomic `dml_txn_collect_garbage`, returning `removed` count).
     - Advertise `"staging_admin"` only when `--allow-staging-cleanup` is
       enabled: expose `staging_inspect` and `staging_cleanup(expected, quiescent=True)`
       delegating directly to `_staging_admin.py` on the server.
   - `python/daggerml/_incremental_sync.py`: implement `gc_inspect`,
     `gc_collect`, `staging_inspect`, and `staging_cleanup` on `LocalEndpoint`
     for `filesystem` remotes (respecting open-handle/self-sync guards).
   - `python/daggerml/cli.py`:
     - Extend `dml gc --remote <name>` to dispatch cleanly to either CAS GC
       (existing token + `--quiescent` flow) or native remote GC (`--inspect`
       or explicit collection; rejects if server lacks `native_gc`).
     - Extend `dml staging inspect|cleanup [--remote <name>]` to support
       remote native endpoints (requires `--expected` + `--quiescent`; rejects
       CAS remotes and servers without `staging_admin`).
4. **Tests, smokes, and docs:**
   - Workflow replay & real OpenSSH loopback tests covering:
     - Paused SSH fetch after server staging cleanup succeeds when `root` is
       still reachable (including after remote head advances), and rejects when
       `root` was force-pushed away or deleted.
     - `dml serve` without `--allow-gc` / `--allow-staging-cleanup` rejects
       both RPCs with `unsupported_profile`; with flags enabled, performs
       integrity-checked native GC and exact-token quiescent staging cleanup.
   - Update [spec/incremental-sync.md](spec/incremental-sync.md),
     [spec/remote-adapters.md](spec/remote-adapters.md),
     [spec/cli.md](spec/cli.md), and `tests/README.md`.
5. **Gate:** Full serial Quint + packaging + real OpenSSH/S3 loopbacks.

---

### Milestone 5: Caller-state cleanup & complete local + remote maintenance porcelain

**Scope:** Pure Python state administration, local & remote maintenance
porcelain, CLI state commands, walkthrough, and final spike audit.

1. **Finite design check (`spec/state_cleanup_and_maintenance_design.qnt`):**
   - Model caller-state classification (`completed`, `pre_mutation_failed`,
     `paused`, `outcome_unknown`, `corrupt_or_foreign`), exact-token cleanup,
     refusal to delete unresolved states without explicit acknowledgment, and
     read-only `Repository` rejection of mutating operations.
   - Run pinned TLC + negative controls before runtime edits.
2. **Caller-state inspection & safe cleanup (`python/daggerml/_state_admin.py`):**
   - Reuse `_staging_admin.py`'s no-follow containment and exact-token hashing.
   - Inspect either one saved `--state` directory or a parent directory of
     state directories, classifying every entry without touching unknown files
     or symlinks.
   - Default cleanup deletes only `completed` and `pre_mutation_failed` states
     matching the exact inspected token; `paused` and `outcome_unknown` require
     explicit `--include-unresolved` / `allow_unresolved=True`; foreign/corrupt
     entries block cleanup.
   - CLI: `dml state inspect <path>` and
     `dml state cleanup <path> --expected <token> [--include-unresolved]`.
   - Porcelain: `SyncOperation.discard(*, allow_unresolved=False)`,
     `dml.inspect_state(path)`, and
     `dml.cleanup_state(path, expected=..., include_unresolved=False)`.
3. **Complete local & remote maintenance porcelain (`python/daggerml/_porcelain_maintenance.py`):**
   - **Local `Repository`:**
     - `dml.open(path, *, create=False, default_branch="main", map_size=0, read_only=False)`:
       when `read_only=True`, rejects `create=True` and opens via
       `core.repo_open_readonly` without extending `data.mdb`; all mutating
       operations (`dag`, `merge`, `ref` writes, `gc`, `receipts.prune`,
       remote sync writes) raise `InvalidStateError`.
     - `repo.stats()` -> frozen `RepoStats` dataclass (all 25 native fields).
     - `repo.check(*, include_unreachable=False)` -> frozen `IntegrityReport`
       dataclass (`clean: bool`, counts, optional unreachable typed IDs).
     - `repo.gc()` -> atomic `core.txn_collect_garbage`, returning `removed: int`.
     - `repo.compact(destination)` -> validated copy via `core.repo_compact`.
     - `repo.log(start, *, all_parents=False, limit=None)` &
       `commit.history(*, all_parents=False, limit=None)` -> deterministic
       `Commit` history traversal.
     - `repo.receipts` -> inspection/listing/exact-token `prune(...)` and
       `prune_older_than(...)`.
     - `repo.staging` -> `.inspect()` and `.cleanup(expected=..., quiescent=True)`.
   - **Remote `Remote`:**
     - `origin.receipts` -> `.list()`, `.inspect(operation_id)`,
       `.prune(operation_id, expected=...)`, `.prune_older_than(older_than)`.
     - `origin.gc_inspect()` and `origin.gc(*, expected=None, quiescent=False)`
       (handles both CAS GC with token+quiescence and privilege-gated native
       remote GC).
     - `origin.staging` -> `.inspect()` and
       `.cleanup(expected=..., quiescent=True)` (filesystem/SSH/repo adapters;
       raises `UnsupportedProfileError` on CAS remotes).
   - Export new frozen dataclasses (`RepoStats`, `IntegrityReport`,
     `ReceiptInfo`, `StagingReport`, `StateReport`, `GcReport`) cleanly from
     `python/daggerml/__init__.py` (keeping `Requires-Dist` empty).
4. **Tests, smokes, walkthrough, & docs:**
   - Comprehensive unit & installed-wheel tests covering all local/remote
     maintenance porcelain, read-only open, caller-state cleanup, and
     end-to-end OpenSSH + S3 loopback maintenance flows.
   - Update [spec/python.md](spec/python.md), [spec/cli.md](spec/cli.md),
     [design-decisions.md](design-decisions.md),
     [python-porcelain-sketch.md](python-porcelain-sketch.md), `tests/README.md`,
     and `walkthrough/` (adding concise hands-on lessons for batch/force sync
     and maintenance).
5. **Final spike validation gate (fresh and serial on frozen sources):**
   - `nix develop .#quint -c ./scripts/check.sh --quint`
   - `python -B tests/check_packaging.py` (confirm `daggerml` `Requires-Dist`
     stays empty and no private test helpers are packaged)
   - Installed-C consumer and Valgrind checks on native paths
   - Real OpenSSH + SDK S3 loopback smokes
   - Repository-local Markdown link/anchor verification and `git diff --check`

---

## Final spike audit

All five milestones now have owning contracts and independent runtime checks.
The final milestone adds only Python administration/porcelain, tests and docs;
it changes no C source, public header, native ABI/storage format or adapter SDK
ownership. `daggerml` retains empty `Requires-Dist`; only `dml-remote-s3` owns Boto3.

| Delivered boundary | Owning contract | Verification |
| --- | --- | --- |
| Guarded typed ref deletion, shared CLI merge/pull, exact-lease force | [Sync](spec/incremental-sync.md), [CLI](spec/cli.md#guarded-merge-and-pull) | Existing native/CAS workflow, transport and real-loopback suites |
| Timestamped receipts/age/opt-in TTL and atomic typed batches | [Sync](spec/incremental-sync.md#atomic-typed-batches), [transfer](spec/transfer.md) | Core one-call replay plus separate application workflows and installed consumers |
| Reachable-only recovery and default-off remote native administration | [Native maintenance](spec/incremental-sync.md#remote-native-maintenance) | Distinct-root recovery, privilege/ambiguity tests and real OpenSSH/SDK loopbacks |
| Read-only repositories, frozen maintenance/history and native-vs-CAS dispatch | [Python maintenance](spec/python.md#maintenance-and-history) | Public unit/Quint workflows, installed wheel and walkthrough |
| No-follow single/batch state classification and exact-token discard | [Python state](spec/python.md#caller-state-inspection-and-cleanup), [CLI state](spec/cli.md#caller-state-inspection-and-cleanup) | Model-first TLC and negative controls, live Quint observations, failure-path unit/installed checks |

The [M5 validation inventory](../tests/README.md#caller-state-cleanup-and-maintenance-porcelain)
records bounds and checks. Both reviewers independently checked the finite design
before runtime edits (Quint 0.33.1/TLC: 261 generated, 10 distinct, depth 2, empty
queue; all ten negative controls violated the invariant). Source-frozen final
validation uses the full serial gate, packaging, installed C/Valgrind, real
OpenSSH and SDK S3 loopbacks, all walkthrough blocks, local links/anchors,
offline diagram interactions and whitespace checks. Local loopbacks do not
establish live AWS/IAM/TLS, external deployment or untested platform coverage.

Partial external deletion is not transactional: reinspection can classify a
partially deleted state envelope corrupt, requiring manual investigation.
Quiescence/stable paths are operator preconditions, not locks or protection
against hostile concurrent replacement. Discard never cancels or retries an
unknown remote publication. No migration or automatic maintenance was added.
The remaining execution/provenance work below is still explicitly deferred.

## Explicitly out of scope (deferred)

- **Spike 3 (`func` & execution):** `func` authoring, composition, closures,
  reuse/selections, versioning, execution adapters, `refs/exec/<uuid>`
  execution-snapshot handoff protocol, and node/DAG provenance inspection API.
- **Additional remote adapters** beyond `filesystem`, `ssh`, and `dml-remote-s3`
  (e.g. GCS, HTTP smart-repository servers).
- **Hosted/real cloud CI** (live AWS/IAM/TLS accounts remain external to CI).
- **Pre-1.0 migration layers or backward-compatibility shims.**

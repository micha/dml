# Repository and Sync Tool Design

Status: all four delivery slices implemented; retained as an informative design
and delivery record. The standalone adapter conformance suite and installed wheel
CI checks are also implemented.

## Authority boundary

This document records the design for DML's local repository tooling, named
remotes, executable remote-adapter seam, and unified `dml` CLI. It does not define
implemented behavior or modify current contracts. Architectural descriptions
below record the delivered direction; the linked as-built contracts own exact
syntax, bounds and lifecycle behavior.

- As-built storage, transfer, and Python contracts live in
  [docs/spec-next/README.md](spec-next/README.md).
- Agreed long-term direction lives in [docs/design-decisions.md](design-decisions.md).
- Validation requirements live in [docs/validation-policy.md](validation-policy.md).

## Goals and constraints

1. **Zero third-party dependencies in `daggerml`.** The Python package remains
   C11 core + CPython stdlib only so transport SDKs (`boto3`, HTTP/cloud clients)
   never conflict with a research environment's pinned dependencies.
2. **Core owns repository invariants.** Atomic ref and metadata transitions,
   closure validation, all-parent fast-forward checks, historical push receipts,
   integrity scans, and garbage collection remain in the C core (and one shared
   object-store validator in `daggerml`).
3. **Explicit guards everywhere.** Keep explicit expected tips, no silent retries
   on `outcome_unknown`, no head moves on `fetch`, and no silent mixing of
   tracking history when a remote is retargeted.
4. **Incremental, verifiable delivery.** Delivered in four independent vertical slices,
   using Quint/TLC for stateful ordering/atomicity designs and `scripts/check.sh --quint`
   plus native tests for implementation replay.

## Architecture overview

### 1. Local repository primitives (C core + `daggerml.core`)

`include/dml/repo.h` and `python/dml_core.c` provide local inspection and
pruning operations:

- Read-only enumeration of local heads (`refs/heads/*`) and tracking refs
  (`refs/remotes/<remote>/<name>`) in deterministic key order.
- Guarded tracking-ref deletion (`dml_txn_tracking_ref_delete_expected`), matching
  `dml_txn_ref_delete_expected` for heads so stale tracking tips can be pruned
  and reclaimed by explicit garbage collection.
- Public Python exposure of existing C operations: `txn_check_integrity`,
  `repo_schema`, `uri_canonicalize`, and the remaining `datum_encode` kinds
  (`BOOL`, `F64`, `BYTES`, `SET`).

### 2. Named remotes in LMDB (`meta/remotes/<name>`)

Repository-local remote definitions are stored inside LMDB under the dedicated
metadata key family `meta/remotes/<name>`, following the same rules as `meta/push-receipts/`:

- `<name>` satisfies `dml_name_validate()` and selects both the saved endpoint
  and the `refs/remotes/<name>/*` tracking namespace.
- Each value holds a versioned header, backend name (`dml_name_validate()`), and
  bounded canonical UTF-8 target payload (e.g., canonical JSON object). Credentials
  and runtime options (SSH config paths, AWS profiles, TLS settings, timeouts,
  cache directories) are never stored in LMDB and never sealed into sync intents.
- Valid `meta/remotes/<name>` rows are metadata: they are validated by
  `dml_txn_check_integrity()`, are never retention roots for GC, and are never
  exported in DMLB/DMLL commit bundles. Malformed rows are reported as
  `invalid_entries` and block GC.
- **Atomic tracking-namespace protection:** Removing or changing a remote's
  `(backend, target)` is rejected inside the write transaction if any
  `refs/remotes/<name>/*` tracking ref still exists. Callers must explicitly prune
  tracking refs before removing or retargeting a remote, preventing silent mixing
  of history from two endpoints.
- Compatibility note: as with tracking refs and push receipts, older schema-1
  binaries that do not recognize `meta/remotes/` will treat those rows as unknown
  keys and refuse GC.

### 3. Two-mode executable remote adapters (`$PATH` discovery)

`filesystem` (in-process `LocalEndpoint`) and `ssh` (stdlib OpenSSH client
speaking `dml-incremental-sync-v1`) are built in with zero third-party Python
dependencies.

All other backends resolve on `$PATH` as `dml-remote-<backend>`, where `<backend>`
strictly satisfies `dml_name_validate()` (ASCII alphanumerics and `._-`, no path
separators). Each sync session spawns **one long-lived adapter process** speaking
newline-delimited JSON messages + raw binary payload bytes over stdin/stdout
(reusing the framing, deadline, clean `close`, and `outcome_unknown` discipline
from `python/daggerml/_sync_ssh.py`).

In the initial `capabilities` handshake, the driver passes `{backend, target,
runtime_options}`, and the adapter validates them and declares one of **two modes**
(neither requires `libdml` or `daggerml.core`):

- **`mode: "repository"` (smart remote, e.g., `dml-remote-http`):**
  The far-side server runs DML native validation. The adapter implements the
  incremental-sync repository verbs: `capabilities`, `tip`, optional `list_heads`,
  `select`, `inventory`, `has`, `has_batch`, `put`, `get`, `publish`, `lookup`,
  `close`.
- **`mode: "cas-store"` (object store, e.g., `dml-remote-s3`, `dml-remote-gcs`):**
  The far side has no DML server. The adapter implements only **6 storage verbs**:
  `head`, `head_batch`, `get`, `put_immutable` (create-only `If-None-Match: *`
  with full-object SHA-256), `get_metadata` (returning body + ETag), and
  `cas_metadata` (conditional `If-None-Match: *` / `If-Match: etag`, distinguishing
  `ok`, `conflict`, `write_rejected`, and `outcome_unknown`), plus `capabilities`
  and `close`.

For `cas-store` adapters, `daggerml` runs one shared **`ObjectStoreEndpoint`**
(in `python/daggerml/_object_store.py`) that owns all preflight
checks, manifest validation, scratch-LMDB closure and fast-forward verification,
receipt handling, and lost-CAS recovery.

Including bounded **`head_batch` / `has_batch`** verbs (e.g., up to 256 keys per
message) lets adapters parallelize network I/O internally without complicating
sequential streaming `put`/`get`.

### 4. Unified `dml` CLI

The installed `dml` console script (`[project.scripts]` in `pyproject.toml`)
combines local repository administration and named-remote sync over the
incremental-sync engine:

- **Local repository:** `init`, `check`, `gc`, `heads`, `tracking`,
  `ref get|create|update|delete`, `tracking delete`, `log`, `inspect`, `apply`.
- **Remotes and sync:** `remote add|list|show|remove`, `tip`, `ls-remote` (when
  supported by the backend), `prepare`, `push`, `fetch`, `resume`, `lookup`,
  `serve`.

The `python -m daggerml.incremental_sync` entry point remains available. Older
`ssh_transfer`, `s3_transfer` and `full_sync` commands follow the
[compatibility policy](spec-next/README.md#transfer-entry-points-and-compatibility).
The `s3 = ["boto3"]` optional dependency has already been removed from
`daggerml`'s `pyproject.toml`; only the separately packaged `dml-remote-s3`
declares Boto3. Legacy S3 commands need an explicit Boto3 installation in their
own environment. The former private `_incremental_s3` embedded-client bridge is
not shipped; replay keeps that bridge under `tests/`.

## Delivery slices

All slices below are implemented; these summaries describe the delivered scope,
not a remaining task list. Current contracts are
[local repositories](spec-next/repository.md), [Python bindings](spec-next/python.md),
[remote adapters](spec-next/remote-adapters.md) and [the CLI](spec-next/cli.md).
The [validation policy](validation-policy.md) owns the current gates, including
installed wheel checks; historical design/model checks are not substitutes.

1. **Slice 1 — Core repository inspection and pruning primitives.**
   Added C + Python head/tracking enumeration, guarded tracking-ref deletion,
   Python exposure of `txn_check_integrity`, `repo_schema`, `uri_canonicalize`,
   and remaining datum kinds. No new LMDB key families.
2. **Slice 2 — LMDB-stored named remotes.**
   Added `meta/remotes/<name>` C + Python APIs, integrity/GC handling, atomic
   tracking-ref guards on remove/retarget, and `docs/lmdb-entity-diagram.html`
   updates. Finite remove/retarget/tracking-ref interleavings were modeled in
   Quint/TLC before implementation.
3. **Slice 3 — Executable remote-adapter protocol and `ObjectStoreEndpoint`.**
   Extracted `ObjectStoreEndpoint`, implemented the two-mode stdin/stdout
   subprocess driver (`dml-remote-<backend>`) with `head_batch`/`has_batch`, and
   ported S3 to standalone `dml-remote-s3`. A reusable black-box adapter
   conformance suite followed. Finite `cas-store` / `repository` crash and
   `outcome_unknown` paths were modeled in Quint/TLC.
4. **Slice 4 — Unified `dml` CLI.**
   Added the `dml` console entry point for local repository ops, named remotes,
   inspection and incremental sync, with Quint/process replay against an
   installed wheel and dedicated cross-platform wheel CI checks.

## Out of scope

- Force push, automatic pull/merge, remote ref deletion, and remote/S3 garbage
  collection.
- Push-receipt expiry or pruning.
- Automatic LMDB `map_size` growth or `data.mdb` compaction.
- Execution adapters, closure installation, and research observability UIs (owned
  by later layers).

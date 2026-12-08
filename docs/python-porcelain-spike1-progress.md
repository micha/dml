# Python porcelain Spike 1 milestone progress

Status: Milestone 1 implementation and continuation handoff; final validation
results are recorded below. This is not the full Spike 1 delivery.

## Authority boundary

This document owns milestone scope, implementation seams, evidence and
continuation notes. [Python APIs](spec/python.md#local-python-porcelain) owns the
implemented contract. The [original handoff](python-porcelain-spike1-handoff.md)
and [API sketch](python-porcelain-sketch.md) remain non-normative target plans.

## Milestone 1 scope

Implemented repository foundations only:

- Repository open/close/context lifetime and new-environment default-branch
  bootstrap, with an explicit ref-less option and no default-ref resurrection.
- Local heads mapping: create-only assignment, lookup, enumeration and atomic
  read/expected-delete `del`/`pop`; pinned `Head.delete()` rejects a moved tip.
- Immutable `Commit` IDs/parents and read-only Tree mapping, plus pinned `Head`
  snapshot delegation.
- Typed porcelain/native errors preserving native status, code and detail.
- Minimal committed `Node.value`/`Node.dag` and read-only `Dag` binding mappings,
  sufficient to inspect snapshots authored through native plumbing. Native
  datums decode to ordinary Python values, with `Uri` distinguishing URI text.

M1 does not install `Head.dag`, `Head.merge`, DAG-entry deletion, `DagBuilder`,
`Map`, `Set`, a datum authoring encoder, Node collection indexing/iteration or
collection/projection provenance profiles. No placeholder methods promise those
features. No C core, native binding, existing builtin/calls/remotes/CLI behavior
or LMDB storage format was changed.

## Interfaces for the next team

Public interfaces and lifetime rules are owned by the
[as-built contract](spec/python.md#local-python-porcelain). Important seams:

- `open(path, *, create=False, default_branch="main", map_size=0)` and
  `Repository(...)` have the same arguments; callers explicitly close or use
  a context manager. `repo.refs.heads` is the sole porcelain ref namespace.
- `Head.id` and `Commit.id` are immutable 16-byte `bytes`, not hex strings.
  `Head.name` is a `str`; `Head.commit` is a `Commit`, and both types' `parents`
  properties return ordered tuples of `Commit` wrappers. A new lookup obtains
  a fresh pinned handle; reads never refresh old handles.
- `Node` equality/hashing uses Python identity. `.value` rereads native storage,
  produces fresh containers and does not retain a cache or GC pin.
- `Uri` is a frozen standalone value type with canonical `.text` and `str()`.

Private integration points are not separate supported public APIs:

- `Repository._handle` is the native handle; `_ensure_open()` guards lifetime.
- `Repository._transaction(write=False)` owns one short native transaction,
  aborts reads/errors, commits successful writes and translates `core.Error`.
- `Commit._tree(tx)` copies the selected Tree into `dict[str, dag_id]`.
- `Head._guard(tx)` compares the saved tip with storage and raises
  `ConflictError`; M1 uses it only for `Head.delete()`.
- `Node._from_dag(repo, dag_id)` retains the whole Tree-selected DAG boundary,
  including named bindings, rather than flattening its root literal.
- `_porcelain_datums` contains only native read/decode helpers and `Uri`;
  `_porcelain_nodes` contains only committed views. There is no staging or
  writer callback seam in M1. Every new top-level runtime module is registered
  in `python/daggerml/meson.build`; public exports live in `__init__.py`.

## Preserved full draft

The earlier full Spike 1 draft is preserved, pushed and **unmerged** on
[`wip/python-porcelain-spike1-full`](https://github.com/micha/dml/tree/wip/python-porcelain-spike1-full)
at commit
[`faa82de085c83a5023b4b62f68e23d6f03cf9373`](https://github.com/micha/dml/commit/faa82de085c83a5023b4b62f68e23d6f03cf9373).
It is not in M1's branch history. It includes authoring, strict datum encoding,
collection/projection provenance, bounded iterative merge and the full handoff
acceptance flow. Its local 68-suite gate and installed-wheel checks passed before
rescoping, but those results are reusable investigation evidence, **not M1
validation** or approval to merge that larger implementation wholesale.

## M1 validation

- `tests/test_porcelain.py`: 9 stdlib unittest cases for lifecycle/bootstrap,
  ref mapping/create/delete/pop, stale-delete CAS, pinned metadata and native
  snapshot readback, input guards and typed diagnostics.
- `tests/test_porcelain_nodes.py`: 6 stdlib unittest cases using native-authored
  fixtures for Node/Dag mappings, decoded native values, fresh containers,
  lossy SET/MAP refusal, URI/float canonicalization, close/GC lifetime, no
  read-side writes and iterative reads deeper than Python's recursion limit.
- Both suites are registered under Meson's `quint_tests` gate. Packaging repeats
  them and `tests/porcelain_foundations_smoke.py` against an isolated core-only
  installed wheel. This smoke is scoped to M1, not the full handoff snippet.
- Fresh M1 final gate: `nix develop .#quint -c ./scripts/check.sh --quint`
  passed **68/68 Meson suites, zero failures**, including the 15 M1 unittest
  cases. Native sources remained unchanged.
- Fresh installed-wheel gate: under `nix develop .#quint`, ran a pip-enabled
  Python 3.13 venv's `python -B tests/check_packaging.py --log-dir
  build/porcelain-m1-packaging-logs`; packaging passed, including the isolated
  installed M1 foundations smoke and all **9 + 6** unittest cases. Wheel audit
  retained zero runtime dependencies for daggerml. The existing S3 loopback
  reported 28/28 checks for each target arrangement; no real AWS/IAM/TLS check
  was run.
- Both teammates independently reviewed the other's implementation and reran
  all 15 focused tests. The reader, native multi-parent metadata fixture,
  installed smoke and documentation were cross-checked after rescoping.
  Markdown links/anchors and `git diff --check` passed.
- Runtime/test/build inputs were frozen for these runs: SHA-256 of their sorted
  per-file SHA-256 manifest is
  `236c85b3503d19fd14bfac52c69fc2e91f501b3b9f6e82f06f399e7f6782fcf5`.
  Only this document's evidence text changed afterward. Current-run logs are
  `/tmp/porcelain-m1-quint.log`, `/tmp/porcelain-m1-packaging.log`, Meson's
  `build/core-check-quint/meson-logs/` and
  `build/porcelain-m1-packaging-logs/`; build paths are disposable.

## M1 delivery identity

Implementation: [`e359f44bb69220d5cf4fd7d67cd4f1d274198d63`](https://github.com/micha/dml/commit/e359f44bb69220d5cf4fd7d67cd4f1d274198d63).
Delivery PR: [#95](https://github.com/micha/dml/pull/95).
Hosted check outcomes and merge identity are recorded by that PR; this handoff
does not assert a green or merged state.

## Known boundaries and risks

- Native thread ownership, one-active-transaction and one-open-handle-per-physical
  repository restrictions still apply. There are no retries or generation/ABA
  guards. Bootstrap follows a pre-open `data.mdb` absence check plus the initial
  write-snapshot emptiness check; it does not claim a filesystem creation lock.
- A ref list/lookup is an observation, not an integrity scan. Native GC may
  invalidate detached Commit/Node/Dag views; Python wrappers do not pin objects.
- Python cannot represent every valid native SET/MAP losslessly. M1 raises
  `ValueError` rather than dropping entries; lossless Node-level collection
  traversal belongs to a later milestone. Native `core` remains available.
- Validation here is local Linux evidence, not a fresh macOS/Windows CI result,
  exhaustive concurrency proof or external-service interoperability result.
- Packaging generates `adapters/dml-remote-s3/dml_remote_s3.egg-info/`; it is
  setuptools build metadata, not source, and must remain outside the Git change.

## Next milestone: M2 literal authoring and datum input

Use a fresh team/PR for literal DAG authoring and the exact datum input mapping.
Start from the M1 interfaces and original target handoff; selectively inspect the
preserved draft rather than merging it wholesale. Agree the short-transaction
publication seam, stale-head CAS and staging/abort/reuse lifetimes first. Add
strict scalar/collection validation and explicit authoring types only with their
own positive/negative native and installed-consumer checks. Merge topology and
collection/index provenance remain separate later scoped work unless newly
explicitly authorized. Record each milestone's actual contract and fresh gate
results here; the lead adds PR/merge identity when available.

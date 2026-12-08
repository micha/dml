# Spike 1 implementation plan and handoff: local Python porcelain

Status: Non-normative working implementation plan and session handoff.

## Authority boundary

This document plans Spike 1 of the agent-facing Python porcelain API described
in [python-porcelain-sketch.md](python-porcelain-sketch.md). It is a working
plan, not an as-built specification. For implemented contracts, see
[spec/python.md](spec/python.md), [spec/repository.md](spec/repository.md),
[spec/objects.md](spec/objects.md), and [spec/records.md](spec/records.md). For
validation rules, see [validation-policy.md](validation-policy.md).

All code examples below are informative.

## Spike roadmap (context)

- **Spike 1 (this handoff — pure Python, zero C-core changes):** Local
  porcelain over existing `daggerml.core`: `dml.open`, `repo.refs.heads`,
  `Head` vs. `Commit`, `merge`, `with branch.dag(...) as dag:`, `Node` vs.
  `Dag`, provenance-preserving collections and indexing, exact 10-datum Python
  mapping, and typed errors.
- **Spike 2 (deferred — C core + sync):** C-core `refs/tags/<name>`, remote tag
  tracking namespace, guarded local tracking-ref advance on confirmed push,
  remote tag wire sync, and `repo.refs.tags` / `repo.refs.remotes` /
  `repo.remotes` porcelain.
- **Spike 3 (deferred — execution & maintenance):** `func` authoring, closures,
  reuse/selections, adapters, repo maintenance (`log`, `gc`, `check`, `stats`,
  `compact`), and explicit provenance inspection API.

## Scope of Spike 1

### Included

1. **Repository lifecycle (`dml.open` / `Repository`)**
   - `dml.open(path, *, create=False, default_branch="main", map_size=0)`
     (context manager + explicit `.close()`).
   - When `create=True` initializes a genuinely new repository (verified before
     open and confirmed empty via `core.txn_stats` inside the initial write
     transaction) and `default_branch is not None`, creates the universal
     empty-tree root commit `C0 = Commit(Tree(), parents=())` and
     `refs/heads/<default_branch> -> C0`.
   - Opening an existing repository with `create=True` does not recreate a
     deleted `main`.
   - CLI `dml init` stays ref-less and untouched.

2. **Local heads and commits (`repo.refs.heads`, `Head`, `Commit`)**
   - `repo.refs.heads`: mapping interface (`__getitem__`, `__setitem__`,
     `__delitem__`, `pop`, `get`, `__contains__`, `__iter__`, `__len__`,
     `keys`, `values`, `items`).
   - `repo.refs.heads[name]` returns a `Head` pinned to the `Commit` observed
     at lookup.
   - `repo.refs.heads[new_name] = head_or_commit` creates a new head via
     `core.txn_ref_create`; rejects if `new_name` already exists (no silent
     overwrite).
   - `del repo.refs.heads[name]` and `repo.refs.heads.pop(name[, default])`
     perform atomic read-then-`txn_ref_delete_expected` inside one write
     transaction (`pop` returns the deleted `Commit`).
   - `head.delete()` deletes `refs/heads/<name>` using `head.id` as the CAS
     `expected` guard (fails with `ConflictError` if moved externally).
   - `Commit` implements `Mapping[str, Node]` over its Tree (`commit["greeting"]`
     returns a `Node`; `list(commit)` yields canonical DAG names). Exposes
     `.id` (16-byte `bytes` or hex-friendly ID—decide and keep consistent across
     `Commit`/`Head`), `.parents` (`tuple[Commit, ...]`), and has **no `.dag()`
     method** (preventing detached-HEAD commits by type).
   - `Head` delegates `Mapping[str, Node]` (`head["greeting"]`, `list(head)`),
     `.parents`, `.commit`, `.id`, `.name`, and provides:
     - `with head.dag(name) as dag:`
     - `del head[name]` (1-parent child commit omitting `name` from the Tree,
       CAS-guarded on `head.id`, advances `head` in place)
     - `head.merge(other, *, ff_only=False)` (CAS-guarded on `head.id`,
       advances `head` in place)
     - `head.delete()`

3. **Merge semantics (`head.merge(other, *, ff_only=False)`)**
   - Accepts a `Head` or `Commit` from the same `Repository`.
   - Uses bounded iterative commit-graph traversal (detects cycles ->
     `IntegrityError`; no Python recursion limit hazard).
   - If `other` equals `head.commit` or is already an ancestor of `head.commit`:
     no-op, returns `head.commit`.
   - If `head.commit` is an ancestor of `other`: fast-forward via CAS-checked
     `txn_ref_update` (`txn_ref_get == head.id`).
   - If diverged and `ff_only=True`: raises `MergeConflictError`.
   - If diverged and `ff_only=False`:
     - Computes lowest common ancestor(s) (LCA).
     - If no common ancestor (unrelated histories) or multiple LCAs
       (criss-cross merge): fail closed with `MergeConflictError` in Spike 1.
     - With unique LCA `base`: 3-way Tree merge across `(base, ours, theirs)`:
       unchanged keeps; one-sided add/update/delete applies; identical change on
       both sides (same `dag_id` or both deleted) applies; differing edits to
       the same DAG name raise `MergeConflictError`.
     - Writes 2-parent merge commit `Commit(merged_tree, parents=(head.id, other.id))`
       and updates `refs/heads/<name>` atomically under CAS `txn_ref_get == head.id`.

4. **DAG authoring (`with head.dag(name) as dag:`), `Node`, and `Dag`**
   - Holds no LMDB write transaction open while Python code runs inside the
     `with` block.
   - `dag["a"] = value`: encodes/validates immediately (or binds an existing
     `Node` without duplicating it) and updates the builder's binding map.
     Reassigning `dag["a"] = other` replaces the exported binding `"a"` while
     earlier immutable nodes retain full provenance.
   - `b = dag.put(value)`: creates an anonymous `Node`.
   - `dag["c"] = [dag["a"], "dml", b]`: collections containing any `Node`
     preserve member node edges (see storage representation below).
   - `dag["c"][i]`, `[*dag["c"], "!"]`, list comprehensions, and `map_node[k]`
     yield child `Node`s with recorded element/key provenance when inside an
     active `DagBuilder` (and read-only child `Node`s when inspecting committed
     nodes).
   - `dag.commit(result)`: opens one short LMDB write transaction, verifies
     `txn_ref_get == head.id` (stale head -> `ConflictError`), verifies any
     referenced committed nodes belong to the same `Repository` and exist,
     writes reachable objects + DAG + updated Tree + 1-parent Commit, advances
     `refs/heads/<name>`, seals `dag` (further mutation or a second commit
     raises `InvalidStateError`), updates `head` in place, and returns the new
     `Commit`.
   - Exiting `with head.dag(...)` without calling `dag.commit(...)` is a silent
     abort (seals `dag`, writes nothing).
   - `g = head["greeting"]` (or `commit["greeting"]`, including cross-branch
     `repo.refs.heads["other"]["greeting"]`) returns a `Node`:
     - `g.value` -> fresh decoded Python value
     - `g[i]`, `*g`, `g[key]`, `g.items()` -> value-level access returning
       `Node`s
     - `g.dag` -> `Dag` for user sub-DAG nodes (`None` for plain literal nodes
       and built-in collection/index nodes)
   - `h = g.dag` returns a `Dag` (`Mapping[str, Node]` over named bindings):
     - `h["a"]` -> `Node`, `list(h)` -> canonical binding names
     - `h.value` raises `AttributeError`

5. **Exact 10-datum Python mapping**
   - Scalars (strict `type(...)` checks, no silent coercion):
     - `None` <-> `DATUM_NULL`
     - `bool` <-> `DATUM_BOOL`
     - `int` (signed 64-bit) <-> `DATUM_I64`
     - `float` (`-0.0 -> 0.0`, canonical NaN) <-> `DATUM_F64`
     - `bytes` <-> `DATUM_BYTES`
     - `str` (NFC-normalized by C core) <-> `DATUM_STRING`
     - `dml.Uri(text)` (standalone frozen class, not a `str` subclass;
       auto-canonicalizes via `core.uri_canonicalize`) <-> `DATUM_URI`
   - Collections:
     - `(list, tuple)` -> `DATUM_LIST` -> fresh `list`
     - `(set, frozenset)` -> `DATUM_SET` -> fresh `set`
     - `dict` -> `DATUM_MAP` -> fresh `dict`
   - Edge cases:
     - Duplicate canonical `SET` members or `MAP` keys (including NFC-equivalent
       strings or distinct `Node`s with the same datum ID) raise on write.
     - `.value` on `SET`/`MAP` raises loudly (`ValueError`) if any key/member is
       unhashable (`LIST`/`SET`/`MAP`) or collapses under Python equality
       (`True == 1 == 1.0`, detected via length mismatch against DML member
       count).
     - `Node`-level iteration (`iter(node)` for `LIST`/`SET`, `node.items()` for
       `MAP`) works losslessly on every valid DML collection.
     - Explicit `dml.Map(pairs)` and `dml.Set(items)` allow authoring
       collections with unhashable or Python-colliding keys/members.
   - `Node` equality and hashing:
     - `Node` never equals a raw Python value (`node.value == ...`).
     - `Node` is hashable so `{dag["a"], b}` and `{dag["a"]: 1}` work directly.

6. **Exception hierarchy**
   - Base `DmlError(RuntimeError)` (or subclassing/wrapping `core.Error` cleanly
     while preserving `.status`, `.native_code`, `.detail`), with focused
     subclasses mapped from `core.Error` status names plus porcelain guards:
     - `NotFoundError`, `InvalidArgumentError`, `InvalidStateError`,
       `IntegrityError`, `MapFullError`, `StorageError`
     - `ConflictError(InvalidStateError)` (stale head / ref race)
     - `MergeConflictError(ConflictError)` (divergent `ff_only=True`, tree
       conflict, or unsupported merge topology)

### Explicitly out of scope for Spike 1

- C-core changes (no `src/`, `include/`, `python/dml_core.c`, or
  `docs/lmdb-entity-diagram.html` edits).
- `repo.refs.tags`, `repo.refs.remotes`, and `repo.remotes` sync (Spike 2).
- `func`s, closures, reuse policies, adapters (Spike 3).
- Changes to `daggerml.core`, `daggerml.builtin`, `daggerml.calls`,
  `daggerml.remotes`, or `daggerml.cli`.

## Storage representation for Spike 1 collection/index provenance

Because DML's C core (`docs/spec/objects.md`, `docs/spec/records.md`) stores
only datum IDs inside `DATUM_LIST`/`SET`/`MAP` and only `NODE_LITERAL` or
`NODE_SUBDAG` inside `REC_NODE`:

- **Pure literal values and pure literal collections** (no `Node` anywhere
  inside): stored as plain `REC_NODE(NODE_LITERAL, datum_id)`.
- **Collections built with at least one `Node`** (`[dag["a"], "dml", b]`,
  `{dag["a"], b}`, `{dag["a"]: 1}`): stored as `REC_NODE(NODE_SUBDAG, op_dag_id)`
  where `op_dag_id` is an ordinary C-core `REC_DAG` with:
  - `root` = `REC_NODE(NODE_LITERAL, result_datum_id)` (exact native `LIST`,
    `SET`, or `MAP` datum at the root),
  - `role` = `STRING` (`dml-porcelain-list-v1` / `dml-porcelain-set-v1` /
    `dml-porcelain-map-v1`),
  - `value` = `root`,
  - indexed member bindings linking each exact member `Node` (preserving
    `NODE_SUBDAG` and `NODE_LITERAL` targets verbatim; no 16-item cap).
- **Indexed/unpacked elements inside an active `DagBuilder`** (`dag["c"][0]`,
  `*dag["c"]`, `map_node[k]`): stored as `REC_NODE(NODE_SUBDAG, op_dag_id)` with
  `root` = `REC_NODE(NODE_LITERAL, element_datum_id)`, `role` =
  `dml-porcelain-list-get-v1` or `dml-porcelain-map-get-v1`, `value` = `root`,
  `container` = container `Node`, and `index`/`key` = index/key `Node`.
- **Porcelain `.dag` boundary:** Built-in collection/index nodes report
  `node.dag is None` (only user DAGs expose `.dag`), while LMDB retains every
  real object edge so `dml check`, `dml gc`, and cross-branch retention work
  natively.
- Leave `daggerml.builtin` untouched so existing Quint built-in suites stay
  unchanged.

## Target acceptance snippet (informative)

The Spike 1 test suite covers this end-to-end flow plus all negative/edge cases:

```python
import daggerml as dml

with dml.open("./repo", create=True) as repo:
    # Default main exists at empty root commit C0
    assert list(repo.refs.heads) == ["main"]
    assert list(repo.refs.heads["main"]) == []

    # Fork from main (no silent overwrite)
    repo.refs.heads["exp"] = repo.refs.heads["main"]
    branch = repo.refs.heads["exp"]

    with branch.dag("greeting") as dag:
        dag["a"] = "hello"
        b        = dag.put("world")
        dag["c"] = [dag["a"], "dml", b]
        dag.commit([*dag["c"], "!"])

    g = branch["greeting"]
    assert g.value == ["hello", "dml", "world", "!"]

    h = branch["greeting"].dag
    assert h["a"].value == "hello"
    assert h["c"][0].value == "hello"
    assert list(h) == ["a", "c"]
    # h.value raises AttributeError

    # Commit is immutable (no .dag() method — prevents detached-HEAD commits)
    parent = branch.parents[0]
    assert not hasattr(parent, "dag")

    # Cross-branch composition keeps provenance and linear history
    main = repo.refs.heads["main"]
    with main.dag("loud") as dag:
        dag.commit([*branch["greeting"], "!!"])
    assert main["loud"].value == ["hello", "dml", "world", "!", "!!"]

    # Clean 2-parent merge combining non-conflicting DAGs ("loud" + "greeting")
    merged = main.merge(branch)
    assert len(merged.parents) == 2
    assert set(main) == {"greeting", "loud"}

    del repo.refs.heads["exp"]
```

## Repo layout and packaging constraints

Check these before adding files:

1. **Top-level `.py` modules only under `python/daggerml/`:**
   `tests/packaging_audit.py` enforces
   `CORE_SOURCE = re.compile(r"daggerml/[a-zA-Z_][a-zA-Z_0-9]*\.py\Z")`. Do not
   create nested subpackages under `python/daggerml/`. Keep zero third-party
   runtime dependencies (`Requires-Dist` stays empty).
2. **Register new modules in `python/daggerml/meson.build`:** Add every new
   `.py` module to the `foreach name : [...]` list so both `build/` and built
   wheels install it.
3. **Public exports in `python/daggerml/__init__.py`:** Re-export the porcelain
   API (`open`, `Repository`, `Head`, `Commit`, `Dag`, `DagBuilder`, `Node`,
   `Uri`, `Map`, `Set`, error classes) while preserving existing imports
   (`from daggerml import core, builtin, calls, remotes, cli`).
4. **Suggested module split:**
   - `python/daggerml/_porcelain_datums.py` (`Uri`, `Map`, `Set`, strict
     encode/decode, `.value` collision guard)
   - `python/daggerml/_porcelain.py` (`open`, `Repository`, `Refs`, `Heads`,
     `Head`, `Commit`, `Dag`, `DagBuilder`, `Node`, merge, error classes)
   - `python/daggerml/__init__.py` (re-exports + `__all__`)

## Test plan (`tests/test_porcelain.py`)

Use stdlib `unittest` (matching `tests/test_check_packaging.py`), registered in
`meson.build` under `if get_option('quint_tests')` with `env: binding_env` and
`depends: public_python_core`. Cover:

- **Repo & initial branch:** `create=True` initializes `main -> C0`; `default_branch=None`
  creates ref-less repo; reopening existing repo with `create=True` after
  deleting `main` does not resurrect `main`; `create=False` on missing dir fails.
- **Refs (`repo.refs.heads`):** create from `Head` and from `Commit`
  (`parents[0]`); reject duplicate head name; `del` and `pop` (including
  missing-key errors and default); CAS-guarded `head.delete()` succeeds when
  unchanged and raises `ConflictError` when moved; `Commit` has no `.dag()`.
- **DAG authoring & `Node`/`Dag`:** named bindings, reassignment preserving
  provenance of earlier immutable nodes, anonymous `dag.put`, `dag["alias"] = b`
  without duplication, silent abort when exiting without `dag.commit()`, error
  on post-commit reuse, Tree preservation across sequential commits, `del head[name]`,
  `g.value` vs `g.dag` (`h.value` raises `AttributeError`), literal `b.dag is None`,
  cross-branch node input + GC retention after deleting source branch, rejecting
  nodes from another `Repository` or inactive `DagBuilder`.
- **Collection provenance in LMDB:** verify with `daggerml.core` that
  `[dag["a"], "dml", b]` and `[*dag["c"], "!"]` record real `NODE_SUBDAG` edges
  in LMDB, survive `txn_collect_garbage`, pass `txn_check_integrity` with zero
  damage, and work beyond 16 items (e.g. 50-element list).
- **Datums:** all 10 kinds round-trip; `Uri` auto-canonicalizes and does not
  equal `str`; `bool` rejected as `I64`; `int` overflow rejected; `-0.0` / `NaN`
  canonicalization; NFC normalization and NFC-duplicate map key rejection;
  `(tuple, list) -> list`, `(set, frozenset) -> set`; fresh copies from `.value`;
  `dml.Map`/`dml.Set` authoring with `1` + `True` and `LIST` keys; `.value`
  raises on Python equality/hashability collisions while `iter(node)` /
  `node.items()` remain lossless; `Node` hashability and `node != raw_value`.
- **Stale head & merge:** concurrent stale `Head` commit raises `ConflictError`
  without clobbering; fast-forward merge, no-op ancestor merge, `ff_only=True`
  rejection on divergence, clean 3-way 2-parent merge (including one-sided add,
  update, delete, and identical both-sides update), conflicting edits raise
  `MergeConflictError`, criss-cross / unrelated history fails closed.

## Validation commands

Run all of the following before finishing Spike 1:

1. Full Quint + native + Python gate (use Nix shell if `quint` is not on `PATH`):
   ```sh
   nix develop .#quint -c ./scripts/check.sh --quint
   ```
2. Packaging & installed-wheel audit (required whenever `python/daggerml/`
   changes, per `docs/validation-policy.md`):
   ```sh
   python -B tests/check_packaging.py
   ```
3. Verify installed-wheel smoke test imports `daggerml` and exercises the
   acceptance snippet without errors.

## Documentation follow-up for the implementing session

- Follow [documentation-guidelines.md](documentation-guidelines.md) and
  [spec/AGENTS.md](spec/AGENTS.md).
- Keep [docs/lmdb-entity-diagram.html](lmdb-entity-diagram.html) untouched in
  Spike 1 (no LMDB key family or storage format changes).
- Update status notes in [python-porcelain-sketch.md](python-porcelain-sketch.md)
  (and `docs/spec/python.md` if appropriate once the spike lands) strictly for
  what is actually implemented—do not claim Spike 2/3 features as implemented.

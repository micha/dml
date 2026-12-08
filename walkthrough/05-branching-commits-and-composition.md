# Lesson 5: Branching, immutable `Commit`s, and cross-branch composition

> Status: Informative walkthrough. The [Repository and snapshots](../docs/spec/python.md#repository-and-snapshots) and [Literal DAG authoring](../docs/spec/python.md#literal-dag-authoring) sections are authoritative for implemented behavior.

Porcelain separates **immutable snapshots (`Commit`)** from **mutable local branches (`Head`)**, making detached-HEAD commits and silent branch overwrites impossible.

## `Commit` vs. `Head`

| Capability | `Commit` (immutable snapshot) | `Head` (pinned local branch) |
| --- | --- | --- |
| Inspect Tree (`obj["dag"]`, `list(obj)`, `len(obj)`) | Yes | Yes (delegates to `.commit`) |
| `.id` (16-byte `bytes`) & `.parents` (`tuple[Commit, ...]`) | Yes | Yes (plus `.name` and `.commit`) |
| Create a new branch from it (`repo.refs.heads["x"] = obj`) | Yes | Yes |
| Author / delete DAG / merge / delete ref | **No** (not defined) | Yes (`.dag()`, `del head[k]`, `.merge()`, `.delete()`) |

## Example

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        # 1. Create a branch from a Head (rejects existing names with InvalidStateError)
        repo.refs.heads["exp"] = main
        exp = repo.refs.heads["exp"]

        with exp.dag("greeting") as dag:
            dag["a"] = "hello"
            dag["hidden"] = "internal provenance"
            dag.commit([dag["a"], "world"])

        # 2. Walk history via .parents -> always returns immutable Commit objects
        root_commit = exp.parents[0]
        assert isinstance(root_commit, dml.Commit)
        assert len(root_commit.id) == 16        # raw 16-byte bytes (use .id.hex() for display)
        assert not hasattr(root_commit, "dag")  # cannot commit directly onto a historical Commit

        # Branch from a historical Commit to start work there:
        repo.refs.heads["hotfix"] = root_commit
        hotfix = repo.refs.heads["hotfix"]

        # 3. Cross-branch composition: reuse exp["greeting"] inside main
        with main.dag("loud") as dag:
            dag["upstream"] = exp["greeting"]   # wraps the WHOLE source DAG via NODE_SUBDAG
            dag.commit([*exp["greeting"], "!"])

        # main's commit history stays linear (1 parent), not a merge commit:
        assert len(main.parents) == 1
        assert list(main) == ["loud"]           # "greeting" is NOT in main's Tree

        # 4. Three ways to delete a branch:
        old_tip = repo.refs.heads.pop("exp")    # atomic read + expected-delete -> returns Commit
        assert old_tip == exp.commit
        assert repo.refs.heads.pop("missing", None) is None

        hotfix.delete()                         # CAS delete: raises ConflictError if hotfix moved
        # (del repo.refs.heads["some_branch"] also performs an atomic expected-delete)

        # 5. Even after deleting `exp` (and even after native GC), main["loud"] keeps
        #    the full upstream DAG and all its internal bindings reachable:
        assert main["loud"].value == ["hello", "world", "!"]
        assert main["loud"].dag["upstream"].dag["hidden"].value == "internal provenance"
```

## Details worth knowing

- **Create-only assignment**: `repo.refs.heads["exp"] = ...` never silently moves an existing branch. Attempting to overwrite raises `dml.InvalidStateError`.
- **Snapshot pinning**: `exp` and `old_tip` keep referring to their observed commit even after `"exp"` is deleted (until native GC collects unreachable objects).
- **Same-repository boundary**: you can compose `Node`s and create branches from any `Head`/`Commit` belonging to the **same** `Repository` wrapper. Passing a handle from another `Repository` raises `dml.InvalidArgumentError`.
- **Whole-boundary preservation**: when `exp["greeting"]` (a Tree-selected DAG) is assigned or indexed in another DAG, porcelain wraps it as a native `NODE_SUBDAG` pointing to the complete original DAG—never flattening its root literal—so internal bindings (`"hidden"`) survive branch deletion and GC.

---

Previous: [Lesson 4: Provenance-preserving collections, indexing, unpacking, and read-only views](04-provenance-collections-and-views.md) | Next: [Lesson 6: Guarded local merging (`Head.merge`)](06-guarded-local-merge.md)

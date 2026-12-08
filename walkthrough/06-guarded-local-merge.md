# Lesson 6: Guarded local merging (`Head.merge`)

> Status: Informative walkthrough. The [Guarded local merge](../docs/spec/python.md#guarded-local-merge) section is authoritative for implemented behavior.

`head.merge(other, *, ff_only=False)` merges a pinned `Head` or `Commit` from the same `Repository` into `head`. It is **fail-closed and atomic**: any conflict, ambiguity, stale destination, or graph error rolls back completely and leaves `head` untouched.

## The four merge outcomes

| Relationship between `head` (`ours`) and `other` (`theirs`) | Behavior |
| --- | --- |
| Equal, or `theirs` is already an ancestor of `ours` | **No-op**: writes no objects or refs; returns `ours` |
| `ours` is an ancestor of `theirs` | **Fast-forward**: moves ref to `theirs` (no new commit); returns `theirs` |
| Diverged with `ff_only=True` | Raises `dml.MergeConflictError` |
| Diverged with `ff_only=False` | **3-way Tree merge** on a unique genuine LCA -> 2-parent commit `(ours, theirs)` |

## Example

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("shared") as dag:
            dag.commit("v1")

        # 1. Fast-forward merge
        repo.refs.heads["ff_branch"] = main
        ff = repo.refs.heads["ff_branch"]
        with ff.dag("added") as dag:
            dag.commit([1, 2])

        res = main.merge(ff, ff_only=True)
        assert res == ff.commit             # reused commit directly; no new merge commit
        assert main["added"].value == [1, 2]

        # 2. Ancestor / equal no-op (still checks that `main` has not moved!)
        assert main.merge(main) == res
        assert main.merge(res.parents[0]) == res

        # 3. Divergent 3-way Tree merge (independent DAG names -> clean merge)
        repo.refs.heads["feature"] = main
        feature = repo.refs.heads["feature"]

        with main.dag("from_main") as dag:
            dag.commit("A")
        with feature.dag("from_feature") as dag:
            dag.commit("B")

        # ff_only rejects divergence:
        try:
            main.merge(feature, ff_only=True)
        except dml.MergeConflictError:
            pass
        else:
            raise AssertionError("expected MergeConflictError on divergent ff_only merge")

        ours_before = main.commit
        merged = main.merge(feature)
        assert merged.parents == (ours_before, feature.commit)  # ordered (ours, theirs)
        assert set(main) == {"shared", "added", "from_main", "from_feature"}

        # 4. Conflicting edits to the same DAG name -> MergeConflictError (atomic rollback)
        repo.refs.heads["left"] = main
        repo.refs.heads["right"] = main
        left, right = repo.refs.heads["left"], repo.refs.heads["right"]

        with left.dag("shared") as dag:
            dag.commit("v2-left")
        with right.dag("shared") as dag:
            dag.commit("v2-right")

        before_left = left.commit
        try:
            left.merge(right)
        except dml.MergeConflictError:
            assert left.commit == before_left   # handle & storage completely unchanged
            assert left["shared"].value == "v2-left"
        else:
            raise AssertionError("expected MergeConflictError on conflicting DAG edits")
```

## How 3-way Tree merging decides each DAG entry

Merges operate at **Tree granularity** (DAG name -> exact DAG ID). Porcelain never merges the internals of two different DAGs.

Given `(base, ours, theirs)` for a DAG name:
- Both unchanged, or only one side changed (added / updated / deleted) -> that change applies.
- Both sides made the **exact same** change (identical DAG ID, or both deleted it) -> applies cleanly.
- Both sides changed the same name differently (add/add with different DAGs, update/update with different DAGs, or delete/update) -> raises `dml.MergeConflictError`.

## Details worth knowing

- **Pinned source**: `other` is evaluated at the exact commit it points to when passed—even if `other`'s branch was later advanced or deleted before the merge call (as long as its objects were not GC'd).
- **Genuine LCA and fail-closed topology**: porcelain computes true lowest common ancestors (not shortest-path distance). Unrelated histories (**0 LCAs**) and criss-cross histories (**> 1 LCA**) both raise `dml.MergeConflictError`.
- **Bounded graph validation**: every merge (even a no-op) validates the complete union commit-parent closure iteratively—catching cycles, missing/corrupt commits, or union graphs exceeding **100,000 distinct commits** or **1,000,000 parent edges** with `dml.IntegrityError`.
- **Same-handle update only**: a successful merge advances only `head` in place; any other `Head` variable previously fetched for the same branch stays pinned to its old commit.

---

Previous: [Lesson 5: Branching, immutable `Commit`s, and cross-branch composition](05-branching-commits-and-composition.md) | Next: [Lesson 7: Optimistic concurrency (CAS), short transactions, typed errors, and scope](07-concurrency-errors-and-scope.md)

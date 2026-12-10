# Lesson 6: Guarded local merging (`Head.merge`)

> Status: Informative walkthrough. The [Guarded local merge](../docs/spec/python.md#guarded-local-merge) section is authoritative for implemented behavior.

`head.merge(other, *, ff_only=False, strict=False)` merges a pinned `Head` or `Commit` from the same `Repository` into `head`. By default, `-X ours` keeps the destination's DAG on conflicting edits while applying clean changes from the source. `strict=True` opts into fail-closed merging. Every merge is **atomic**: a stale destination, graph error, or policy rejection rolls back completely and leaves `head` untouched.

## Merge outcomes

| Relationship between `head` (`ours`) and `other` (`theirs`) | Behavior |
| --- | --- |
| Equal, or `theirs` is already an ancestor of `ours` | **No-op**: writes no objects or refs; returns `ours` |
| `ours` is an ancestor of `theirs` | **Fast-forward**: moves ref to `theirs` (no new commit); returns `theirs` |
| Diverged with `ff_only=True` | Raises `dml.MergeConflictError` |
| Diverged with `ff_only=False, strict=False` | **`-X ours` Tree merge** using all-LCAs consensus, or unrelated-history overlay -> 2-parent commit `(ours, theirs)` |
| Diverged with `ff_only=False, strict=True` | **Fail-closed 3-way Tree merge** requiring one genuine LCA; conflicts or other LCA counts reject |

## Example 1: Fast-forward, clean divergence, and conflicting edits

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

        # 4. Strict conflicting edits -> MergeConflictError (atomic rollback)
        repo.refs.heads["left"] = main
        repo.refs.heads["right"] = main
        left, right = repo.refs.heads["left"], repo.refs.heads["right"]

        with left.dag("shared") as dag:
            dag.commit("v2-left")
        with right.dag("shared") as dag:
            dag.commit("v2-right")

        before_left = left.commit
        try:
            left.merge(right, strict=True)
        except dml.MergeConflictError:
            assert left.commit == before_left   # handle & storage completely unchanged
            assert left["shared"].value == "v2-left"
        else:
            raise AssertionError("expected MergeConflictError on strict conflicting DAG edits")

        # Default -X ours resolves the same conflict to the destination's version.
        merged = left.merge(right)
        assert merged.parents == (before_left, right.commit)
        assert left["shared"].value == "v2-left"
```

## How 3-way Tree merging decides each DAG entry

Merges operate at **Tree granularity** (DAG name -> exact DAG ID). Porcelain never merges the internals of two different DAGs.

Given `(base, ours, theirs)` for a DAG name:
- Both unchanged, or only one side changed (added / updated / deleted) -> that change applies.
- Both sides made the **exact same** change (identical DAG ID, or both deleted it) -> applies cleanly.
- Both sides changed the same name differently (add/add with different DAGs, update/update with different DAGs, or delete/update) -> keeps ours by default; raises `dml.MergeConflictError` with `strict=True`.

## Example 2: Unrelated histories use an ours-over-theirs overlay

Porcelain starts new repositories from the same universal empty commit. To demonstrate **zero LCAs** in one repository, this example uses native plumbing to create a parentless commit with an existing Tree. The private `repo._transaction` helper is only an inspection/fixture aid here, not an additional public porcelain API.

```python
from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        ours = repo.refs.heads["main"]
        repo.refs.heads["source"] = ours
        source = repo.refs.heads["source"]
        with ours.dag("shared") as dag:
            dag.commit("ours")
        with source.dag("shared") as dag:
            dag.commit("theirs")
        with source.dag("theirs_only") as dag:
            dag.commit("keep this too")

        with repo._transaction(write=True) as tx:
            _, tree_id, _ = core.object_decode(
                core.txn_get_object(tx, core.REC_COMMIT, source.id)
            )
            root_id = core.txn_put_object(
                tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree_id)
            )                               # no parent IDs -> unrelated root
        unrelated = dml.Commit(repo, root_id)
        assert unrelated.parents == ()

        before = ours.commit
        try:
            ours.merge(unrelated, strict=True)
        except dml.MergeConflictError:
            assert ours.commit == before
        else:
            raise AssertionError("strict merging rejects zero LCAs")

        merged = ours.merge(unrelated)       # default: {**theirs, **ours}
        assert merged.parents == (before, unrelated)
        assert ours["shared"].value == "ours"
        assert ours["theirs_only"].value == "keep this too"
```

## Example 3: Criss-cross histories use every LCA

The crossed merges below have two LCAs: the saved `left_tip` and `right_tip`. Both LCAs agree on `edit` and `remove`, so clean source updates/deletions apply. They disagree on `disagreed`, so the destination keeps its entry—even though it matches one of the LCAs.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        left = repo.refs.heads["main"]
        for name in ("edit", "remove", "disagreed"):
            with left.dag(name) as dag:
                dag.commit("base")
        repo.refs.heads["right"] = left
        right = repo.refs.heads["right"]

        with left.dag("disagreed") as dag:
            dag.commit("left")
        left_tip = left.commit
        with right.dag("disagreed") as dag:
            dag.commit("right")
        right_tip = right.commit

        # Cross the saved tips, not the newly merged handles.
        left_cross = left.merge(right_tip)
        right_cross = right.merge(left_tip)
        assert left_cross.parents == (left_tip, right_tip)
        assert right_cross.parents == (right_tip, left_tip)

        with right.dag("edit") as dag:
            dag.commit("clean source update")
        del right["remove"]
        with right.dag("disagreed") as dag:
            dag.commit("new source version")

        before = left.commit
        try:
            left.merge(right, strict=True)
        except dml.MergeConflictError:
            assert left.commit == before
        else:
            raise AssertionError("strict merging rejects multiple LCAs")

        merged = left.merge(right)
        assert merged.parents == (before, right.commit)
        assert left["edit"].value == "clean source update"
        assert "remove" not in left
        assert left["disagreed"].value == "left"
```

## Details worth knowing

- **Pinned source**: `other` is evaluated at the exact commit it points to when passed—even if `other`'s branch was later advanced or deleted before the merge call (as long as its objects were not GC'd).
- **Genuine LCAs**: porcelain computes true lowest common ancestors (not shortest-path distance). With no LCAs, the default overlays ours on theirs. With multiple LCAs, it takes a source entry only when ours matches every LCA entry, including absence; otherwise it keeps ours. Thus clean source updates/deletions apply even in criss-cross histories. `strict=True` rejects both unrelated and criss-cross histories. See the [owning contract](../docs/spec/python.md#guarded-local-merge) for the exact policy.
- **Bounded graph validation**: every merge (even a no-op) validates the complete union commit-parent closure iteratively—catching cycles, missing/corrupt commits, or union graphs exceeding **100,000 distinct commits** or **1,000,000 parent edges** with `dml.IntegrityError`.
- **Exact flags and stale guards**: `ff_only` and `strict` accept exact `bool`s, not truthy integers. Stale destination handles raise `dml.ConflictError` on every path, including equal/ancestor no-ops. The default only removes merge-policy conflicts on divergence; it does not suppress CAS, integrity or storage failures.
- **Same-handle update only**: a successful merge advances only `head` in place; any other `Head` variable previously fetched for the same branch stays pinned to its old commit.

---

Previous: [Lesson 5: Branching, immutable `Commit`s, and cross-branch composition](05-branching-commits-and-composition.md) | Next: [Lesson 7: Optimistic concurrency (CAS), short transactions, typed errors, and scope](07-concurrency-errors-and-scope.md)

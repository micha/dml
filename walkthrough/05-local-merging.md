# Lesson 5: Guarded Local Merging

> Informative walkthrough. Authoritative spec: [Guarded local merge](../docs/spec/python.md#guarded-local-merge).

`head.merge(other, *, ff_only=False, strict=False)` merges a same-Repository
`Head` or `Commit` into a pinned destination Head. It compares **DAG names and
exact DAG IDs**, not the contents inside a DAG.

## Fast-forward and guarded no-ops

A fast-forward reuses the source Commit. An equal source or an already-merged
ancestor returns the destination Commit without creating another one. Every
path checks the destination ref against its observed ID, including no-ops.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        stale = repo.refs.heads["main"]
        base = main.commit
        repo.refs.heads["feature"] = main
        feature = repo.refs.heads["feature"]
        feature.dag("added").commit([1, 2])

        result = main.merge(feature, ff_only=True)
        assert result == feature.commit
        assert main["added"].value == [1, 2]
        assert main.merge(result) == result       # equal: no-op
        assert main.merge(base) == result         # ancestor: no-op
        assert stale.commit == base               # other handles do not refresh

        try:
            stale.merge(base)                     # even an equal-tip no-op is guarded
        except dml.ConflictError:
            assert repo.refs.heads["main"].commit == result
            assert stale.commit == base
        else:
            raise AssertionError("stale destination must reject")
```

Sources are pinned too: moving or deleting a source branch does not refresh an
already selected source snapshot. Ref guards compare values, not generations;
an identical delete/recreate (ABA) is not detected.

## Divergence: strict rollback or default ours

A divergent merge creates ordered parents `(ours, theirs)`. `ff_only=True`
rejects divergence. With one lowest common ancestor (LCA), `strict=True` rejects
different edits to the same DAG name. The default keeps ours on conflicts and
applies clean source additions, updates and deletions.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        ours = repo.refs.heads["main"]
        ours.dag("shared").commit("base")
        repo.refs.heads["feature"] = ours
        theirs = repo.refs.heads["feature"]
        ours.dag("shared").commit("ours")
        theirs.dag("shared").commit("theirs")
        theirs.dag("added").commit("clean source addition")
        before, source = ours.commit, theirs.commit

        for flags in ({"ff_only": True}, {"strict": True}):
            try:
                ours.merge(source, **flags)
            except dml.MergeConflictError:
                assert ours.commit == before
                assert repo.refs.heads["main"].commit == before
                assert "added" not in ours
            else:
                raise AssertionError("merge policy must reject")

        merged = ours.merge(source)              # ff_only=False, strict=False
        assert merged.parents == (before, source)
        assert ours["shared"].value == "ours"
        assert ours["added"].value == "clean source addition"
```

## Criss-cross history: all LCAs matter

Crossing saved tips creates two LCAs. The default takes a source entry only
where ours equals that entry in **every** LCA, treating absence as an entry.
Here the LCAs agree on `edit` and `remove`, so the source update/deletion applies.
They disagree on `disagreed`, so ours survives. Strict merging rejects multiple
LCAs even when the final Trees would otherwise merge cleanly.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        left = repo.refs.heads["main"]
        for name in ("edit", "remove", "disagreed"):
            left.dag(name).commit("base")
        repo.refs.heads["right"] = left
        right = repo.refs.heads["right"]
        left.dag("disagreed").commit("left")
        left_tip = left.commit
        right.dag("disagreed").commit("right")
        right_tip = right.commit

        left.merge(right_tip)                    # cross saved tips, not moving handles
        right.merge(left_tip)
        right.dag("edit").commit("source update")
        del right["remove"]
        right.dag("disagreed").commit("new source version")
        before = left.commit
        try:
            left.merge(right, strict=True)
        except dml.MergeConflictError:
            assert left.commit == before
        else:
            raise AssertionError("strict merging requires one LCA")

        merged = left.merge(right)
        assert merged.parents == (before, right.commit)
        assert left["edit"].value == "source update"
        assert "remove" not in left
        assert left["disagreed"].value == "left"
```

With **zero LCAs**, the default overlays `{**theirs, **ours}`; strict merging
rejects. See the [merge policy](../docs/spec/python.md#guarded-local-merge) for the
full decision rules and commit-graph validation limits. Policy defaults do not
suppress stale-ref, integrity or storage failures. Flags accept exact `bool`s.

[Previous: Branches, Commits, and Tags](04-branches-commits-and-tags.md) · [Index](README.md) · [Next: Remotes and Options](06-remotes-and-options.md)

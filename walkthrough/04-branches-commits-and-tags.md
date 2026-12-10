# Lesson 4: Branches, Commits, and Tags

> Informative walkthrough. Authoritative spec: [Repository and snapshots](../docs/spec/python.md#repository-and-snapshots) and [Tag snapshot origin](../docs/spec/python.md#tag-snapshot-origin).

A `Head` is a pinned branch handle that can publish; a `Commit` is an immutable snapshot.
Tags name snapshots in a separate create-only namespace and record which tag was selected.

## Branches and pinned snapshots

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("data").commit([1, 2])
        snapshot = main.commit
        assert isinstance(snapshot, dml.Commit)
        assert type(snapshot.id) is bytes and len(snapshot.id) == 16
        assert len(snapshot.parents) == 1
        repo.refs.heads["review"] = snapshot       # create, never overwrite
        review = repo.refs.heads["review"]
        pinned = repo.refs.heads["review"]
        review.dag("note").commit("reviewed")
        assert pinned.id == snapshot.id and "note" not in pinned
        assert "note" not in snapshot             # immutable tree mapping
        assert repo.refs.heads["review"].id == review.id
        try:
            repo.refs.heads["review"] = main
        except dml.InvalidStateError:
            pass                                 # even identical existing names reject
        else:
            raise AssertionError("branch overwrite accepted")
        removed = repo.refs.heads.pop("review")
        assert removed == review.commit and "review" not in repo.refs.heads
        repo.refs.heads["temporary"] = removed
        repo.refs.heads["temporary"].delete()      # guards that handle's observed ID
        repo.refs.heads["scratch"] = main
        del repo.refs.heads["scratch"]            # selects and deletes atomically
        assert repo.refs.heads.pop("missing", None) is None
```

Successful authoring advances only the handle used to publish. Other handles
stay pinned until explicitly looked up again. `Commit.parents` is an ordered
tuple of snapshots; a `Commit` has no authoring `dag` method.

## Compose across branches without merging history

Passing a Tree-selected Node retains its whole DAG, including internal bindings.
Composition adds a dependency edge, not the source branch's commit as a history parent.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        repo.refs.heads["producer"] = main
        producer = repo.refs.heads["producer"]
        with producer.dag("training") as dag:
            dag["dataset"] = [2, 4, 6]
            dag["parameter"] = 3
            dag.commit(12)
        selected = producer["training"]
        base = main.commit
        with main.dag("report") as dag:
            dag["source"] = selected
            dag.commit([selected, "accepted"])
        assert main.parents == (base,)            # not a merge commit
        assert main["report"].value == [12, "accepted"]
        source = main["report"].dag["source"]
        assert source.value == 12
        assert source.dag["dataset"].value == [2, 4, 6]
        assert source.dag["parameter"].value == 3
        producer.delete()
        assert source.dag["dataset"].value == [2, 4, 6]
```

## Tags and selected origin

Two tag snapshots can compare equal while carrying different `tag_name` values.
Origin is observed metadata, not part of identity, a live ref, or an object-retention guarantee.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("model").commit("ready")
        repo.refs.tags["release"] = main
        repo.refs.tags["approved"] = main.commit
        release = repo.refs.tags["release"]
        approved = repo.refs.tags["approved"]
        assert release.tag_name == "release" and approved.tag_name == "approved"
        assert release == approved and hash(release) == hash(approved)
        assert release == main.commit and main.commit.tag_name is None
        assert all(parent.tag_name is None for parent in release.parents)
        try:
            repo.refs.tags["release"] = main
        except dml.InvalidStateError:
            pass                                 # tags cannot be overwritten either
        else:
            raise AssertionError("tag overwrite accepted")
        repo.refs.heads["release"] = release       # head/tag names are independent
        branch = repo.refs.heads["release"]
        assert branch.commit.tag_name is None
        branch.merge(approved)                    # merging does not transfer origin
        assert branch.commit.tag_name is None
        popped = repo.refs.tags.pop("release")
        assert popped.tag_name == "release" and popped == release
        del repo.refs.tags["approved"]
        assert release.tag_name == "release"      # deletion does not alter old wrappers
        assert list(repo.refs.tags) == []
        assert "release" in repo.refs.heads
```

Only local tag lookup/pop supplies tag origin. Ordinary `Commit(repo, id)`,
Head snapshots, parents, and remote tracking snapshots have `tag_name=None`.
Keep separately selected tag wrappers when their names matter, even if they compare equal.

[Previous: Errors and WIP](03-errors-and-wip.md) · [Index](README.md) · [Next: Local Merging](05-local-merging.md)

# Lesson 8: Local tags (`repo.refs.tags`) and tag snapshot origin

> Status: Informative walkthrough. The [Repository and snapshots](../docs/spec/python.md#repository-and-snapshots) and [Tag snapshot origin](../docs/spec/python.md#tag-snapshot-origin) sections are authoritative for implemented behavior.

Alongside mutable branches (`repo.refs.heads`), porcelain provides **`repo.refs.tags`**—a separate, **create-only** namespace that always returns immutable **`Commit`** snapshots (never `Head`s).

## `repo.refs.heads` vs. `repo.refs.tags`

| Property | `repo.refs.heads[name]` | `repo.refs.tags[name]` |
| --- | --- | --- |
| Return type | `Head` (mutable branch handle) | `Commit` (immutable snapshot; no `.dag()`, `.merge()`, `.delete()`) |
| Assignment (`[...] = target`) | Create-only (`InvalidStateError` if exists) | Create-only (`InvalidStateError` if exists, even at the same commit ID) |
| Namespace | `refs/heads/<name>` | `refs/tags/<name>` (independent—`"main"` can exist in both) |
| `.tag_name` on returned `Commit` | `None` | Observed local tag name (`str`) on `tags[name]` and `tags.pop(name)` |
| Native GC retention | Full commit/DAG closure root | Full commit/DAG closure root (counted separately in `stats["tags"]`) |

## Example

```python
from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        root = main.commit
        with main.dag("release_notes") as dag:
            dag.commit("v0 initial release")

        # 1. Create tags from a Head or Commit (independent namespace from heads)
        repo.refs.tags["v0"] = main
        repo.refs.tags["latest"] = main.commit
        repo.refs.tags["main"] = root           # does not collide with heads["main"]
        assert list(repo.refs.tags) == ["latest", "main", "v0"]

        # Create-only: assigning an existing tag fails even for the identical commit
        try:
            repo.refs.tags["v0"] = main
        except dml.InvalidStateError:
            pass
        else:
            raise AssertionError("expected InvalidStateError when overwriting tag")

        # 2. Lookup returns an immutable Commit with explicit .tag_name origin
        v0 = repo.refs.tags["v0"]
        latest = repo.refs.tags["latest"]
        assert isinstance(v0, dml.Commit)
        assert not hasattr(v0, "dag")
        assert not hasattr(v0, "merge")
        assert (v0.tag_name, latest.tag_name) == ("v0", "latest")

        # 3. tag_name is NOT part of Commit equality or hashing
        assert v0 == latest
        assert len({v0, latest, main.commit}) == 1
        # Do not deduplicate tagged Commits in a set when preserving tag names!

        # 4. Tag origin never leaks to heads, parents, or fast-forward merges
        assert main.commit.tag_name is None
        assert v0.parents[0].tag_name is None
        repo.refs.heads["from-tag"] = v0
        assert repo.refs.heads["from-tag"].commit.tag_name is None

        repo.refs.heads["dest"] = root
        dest = repo.refs.heads["dest"]
        merged = dest.merge(v0, ff_only=True)
        assert merged.tag_name is None and dest.commit.tag_name is None

        # 5. Discard obsolete WIP wrappers, then isolate tag-only retention.
        with repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        # Tags are full GC roots even if every local branch is deleted.
        del repo.refs.heads["main"]
        del repo.refs.heads["from-tag"]
        del repo.refs.heads["dest"]
        with repo._transaction(write=True) as tx:
            assert core.txn_collect_garbage(tx) == 0
        assert v0["release_notes"].value == "v0 initial release"

        # 6. Atomic del / pop (reads & expected-deletes in one write txn)
        popped = repo.refs.tags.pop("v0")
        assert popped.id == v0.id and popped.tag_name == "v0"
        assert repo.refs.tags.pop("missing", None) is None
        del repo.refs.tags["latest"]
        del repo.refs.tags["main"]

        # Recreating "v0" later does NOT mutate an earlier pinned snapshot:
        with repo._transaction(write=True) as tx:
            assert core.txn_collect_garbage(tx) > 0
        assert v0.tag_name == "v0"              # observational metadata survives GC/close
```

## Details worth knowing

- **Why `Commit.tag_name` exists**: `origin.push(repo.refs.tags["v0"])` (Lesson 10) uses `v0.tag_name` to know which tag name to push, rather than guessing or reverse-inferring a name from a commit ID.
- **Observational, not a live handle**: deleting or recreating `"v0"` never refreshes an earlier `v0` snapshot's `.id` or `.tag_name`. Reading its Tree still requires an open repository and retained objects.
- **Popped tag snapshots stay pushable**: `selected = repo.refs.tags.pop("v0")` keeps `selected.tag_name == "v0"`, so you can still pass `selected` to `origin.push(selected)` while its commit remains retained.
- **Same validation rules as heads**: tag names follow the [native name profile](../docs/spec/objects.md#names-and-canonical-ordering), foreign-repository targets raise `InvalidArgumentError`, and missing lookups raise `NotFoundError` (also `KeyError`).

---

Previous: [Lesson 7: Optimistic concurrency (CAS), short transactions, typed errors, and scope](07-concurrency-errors-and-scope.md) | Next: [Lesson 9: Typed remote descriptors, options, and lazy selectors](09-remote-descriptors-and-lazy-refs.md)

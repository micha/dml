# Lesson 10: Guarded push, tracking-first fetch, pull, and remote head deletion

> Status: Informative walkthrough. The [Offline tracking snapshots](../docs/spec/python.md#offline-tracking-snapshots) and [Guarded synchronization porcelain](../docs/spec/python.md#guarded-synchronization-porcelain) sections are authoritative for implemented behavior.

Porcelain synchronization keeps **remote observations** (`repo.refs.remotes[remote].heads/.tags`) strictly separate from **local heads and tags** (`repo.refs.heads`, `repo.refs.tags`). Fetching never mutates local branches or tags; pushing never overrides guards or advances tracking before confirmed remote acknowledgment. Local `repo.refs.index` staging pointers are excluded from sync inventories, fetch, push and pull; they are not remote publication targets.

## Synchronization rules at a glance

| Operation | Expected remote guard | Local side effect on success |
| --- | --- | --- |
| `origin.push(head)` | Local `repo.refs.remotes[origin].heads[head.name]` (or absent) | Advances that local tracking head after confirmed ACK |
| `origin.push(tag_commit)` | Remote tag must be **absent** (even at same ID) | Advances `repo.refs.remotes[origin].tags[tag_commit.tag_name]` after confirmed ACK |
| `origin.refs.heads[n].fetch(commit=None)` | Current remote tip (or exact `commit`) + local tracking head CAS | Updates **only** `repo.refs.remotes[origin].heads[n]` |
| `origin.refs.tags[n].fetch(commit=None)` | Current remote tip (or exact `commit`) + local tracking tag CAS | Updates **only** `repo.refs.remotes[origin].tags[n]` |
| `origin.fetch()` / `repo.remotes.fetch()` | Lists all remote heads & tags once, fetches sequentially | Updates tracking refs only; never prunes missing refs or adopts locally |
| `origin.pull(head, *, ff_only=True, strict=False)` | Fetches `origin.refs.heads[head.name]`, then forwards both flags to `head.merge(...)` | Updates tracking head, then merges into `head` (fast-forward only by default) |
| `del origin.refs.heads[n]` | Existing local `repo.refs.remotes[origin].heads[n]` | Deletes **only** remote head; preserves all local refs & tracking |

## Example 1: Push, tracking-first fetch, offline inspection, and explicit adoption

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint, source_path, receiver_path = base / "remote", base / "source", base / "receiver"

    # Initialize a ref-less peer repository
    with dml.open(endpoint, create=True, default_branch=None):
        pass

    with dml.open(source_path, create=True) as source:
        main = source.refs.heads["main"]
        with main.dag("greeting") as dag:
            dag.commit(["hello", "sync"])
        tip = main.commit

        # Tag the commit (and reuse the name "main" in the tag namespace too!)
        source.refs.tags["v0"] = main
        source.refs.tags["main"] = main

        source.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        origin = source.remotes["origin"]

        # 1. Push a Head -> updates remote heads["main"] and local tracking heads["main"]
        pushed_head = origin.push(main)
        assert pushed_head.id == tip.id and pushed_head.tag_name is None
        assert source.refs.remotes["origin"].heads["main"].id == tip.id

        # 2. Push local-tag Commits (uses Commit.tag_name; remote tag must be absent)
        origin.push(source.refs.tags["v0"])
        origin.push(source.refs.tags["main"])
        assert source.refs.remotes["origin"].tags["v0"].id == tip.id

        # Fresh tag push rejects if the remote tag already exists (even at the same ID!):
        try:
            origin.push(source.refs.tags["v0"])
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("expected ConflictError pushing existing remote tag")

        # Unnamed Commits (like main.commit or a parent) cannot be pushed:
        try:
            origin.push(main.commit)
        except dml.InvalidArgumentError:
            pass
        else:
            raise AssertionError("expected InvalidArgumentError for unnamed Commit")

    # 3. Fetch into a separate receiver repository (tracking-first, never touches local refs)
    with dml.open(receiver_path, create=True) as receiver:
        receiver.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        incoming = receiver.remotes["origin"]
        local_main = receiver.refs.heads["main"]
        initial_root = local_main.commit

        # Single-ref fetch (with optional exact commit= pin: 16-byte ID or Commit/Head)
        fetched_head = incoming.refs.heads["main"].fetch(commit=tip.id)
        fetched_tag = incoming.refs.tags["v0"].fetch()
        assert fetched_head.id == tip.id and fetched_tag.id == tip.id
        assert fetched_tag.tag_name is None         # tracking tags NEVER carry local tag_name
        assert local_main.id == initial_root.id     # local head untouched!
        assert list(receiver.refs.tags) == []       # local tags untouched!

        # Bulk fetch across all heads & tags on one remote, or across all saved remotes
        inventory = incoming.fetch()
        assert set(inventory["heads"]) == {"main"}
        assert set(inventory["tags"]) == {"main", "v0"}
        all_remotes = receiver.remotes.fetch()
        assert set(all_remotes) == {"origin"}

        # 4. Offline inspection via repo.refs.remotes (read + release only, no assignment)
        tracked_origin = receiver.refs.remotes["origin"]
        assert list(receiver.refs.remotes) == ["origin"]
        assert tracked_origin.tags["v0"]["greeting"].value == ["hello", "sync"]

        # Explicit offline adoption into local tags or local heads:
        receiver.refs.tags["v0"] = tracked_origin.tags["v0"]
        receiver.refs.heads["adopted"] = tracked_origin.tags["v0"]
        assert receiver.refs.tags["v0"].tag_name == "v0"
        assert receiver.refs.heads["adopted"].commit.tag_name is None

        # Explicit offline pruning: del, pop(), or pinned CAS delete_expected()
        pinned = tracked_origin.tags["main"]
        tracked_origin.tags.delete_expected("main", pinned)
        assert "main" not in tracked_origin.tags
```

## Example 2: `Remote.pull()` and guarded remote head deletion

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint, peer_a, peer_b = base / "remote", base / "peer-a", base / "peer-b"
    with dml.open(endpoint, create=True, default_branch=None):
        pass

    with dml.open(peer_a, create=True) as repo_a, dml.open(peer_b, create=True) as repo_b:
        repo_a.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        repo_b.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        origin_a, origin_b = repo_a.remotes["origin"], repo_b.remotes["origin"]

        head_a, head_b = repo_a.refs.heads["main"], repo_b.refs.heads["main"]
        with head_a.dag("shared") as dag:
            dag.commit("v1")
        origin_a.push(head_a)

        # 1. Default pull() is fast-forward only (ff_only=True)
        pulled = origin_b.pull(head_b)
        assert pulled.id == head_a.id
        assert head_b["shared"].value == "v1"

        # 2. Divergent pull fails closed with MergeConflictError, preserving fetched tracking
        with head_a.dag("from_a") as dag:
            dag.commit(1)
        with head_a.dag("shared") as dag:
            dag.commit("theirs")
        origin_a.push(head_a)

        with head_b.dag("from_b") as dag:
            dag.commit(2)
        with head_b.dag("shared") as dag:
            dag.commit("ours")
        local_before = head_b.commit

        try:
            origin_b.pull(head_b)               # ff_only=True by default
        except dml.MergeConflictError:
            assert head_b.commit == local_before
            # Fetched tracking head IS updated so you can inspect and merge explicitly:
            assert repo_b.refs.remotes["origin"].heads["main"].id == head_a.id
        else:
            raise AssertionError("expected MergeConflictError on divergent pull")

        # Opt-in strict merging rejects the conflicting "shared" edits too.
        try:
            origin_b.pull(head_b, ff_only=False, strict=True)
        except dml.MergeConflictError:
            assert head_b.commit == local_before
            assert repo_b.refs.remotes["origin"].heads["main"].id == head_a.id
        else:
            raise AssertionError("strict pull must reject same-name conflict")

        # Default -X ours keeps our conflicting DAG, applies clean incoming DAGs.
        merged = origin_b.pull(head_b, ff_only=False)  # strict=False by default
        assert merged.parents == (local_before, repo_b.refs.remotes["origin"].heads["main"])
        assert head_b["shared"].value == "ours"
        assert head_b["from_a"].value == 1 and head_b["from_b"].value == 2
        origin_b.push(head_b)

        # 3. Guarded remote head deletion: uses local tracking head as expected guard
        repo_a.refs.heads["temp"] = head_a
        origin_a.push(repo_a.refs.heads["temp"])
        tracked_temp = repo_a.refs.remotes["origin"].heads["temp"]

        del origin_a.refs.heads["temp"]
        # Local tracking and local branch are preserved (prune explicitly if desired):
        assert repo_a.refs.remotes["origin"].heads["temp"] == tracked_temp
        assert "temp" in repo_a.refs.heads
        repo_a.refs.remotes["origin"].heads.delete_expected("temp", tracked_temp)

        # Remote tag deletion is intentionally unsupported:
        try:
            del origin_a.refs.tags["v0"]
        except TypeError:
            pass
        else:
            raise AssertionError("remote tag deletion should raise TypeError")
```

## Details worth knowing

- **Live handle borrowing**: synchronization borrows your open `Repository` handle without closing or reopening it. A weak live-repository registry prevents opening the same physical LMDB environment twice in one process—including through symlinks, hardlinks, or syncing a repository to itself (`InvalidArgumentError` / `InvalidStateError`).
- **Sequential bulk fetch diagnostics**: `origin.fetch()` and `repo.remotes.fetch()` are sequential, not an atomic multi-ref network transaction. If a later ref fails, earlier fetched tracking updates remain and the raised `DmlError` exposes `err.remote_ref` (and `err.remote_name` for `repo.remotes.fetch()`).
- **Merge flags**: `ff_only` and `strict` accept exact `bool`s and are validated before fetching. `ff_only=True` is still the pull default; `ff_only=False` enables the [Lesson 6 merge policies](06-guarded-local-merge.md), with `strict=True` opting into conflict rejection.
- **Local WIP is not synchronized**: index refs retain local unfinished work but do not appear in remote inventories or named-remote orphan-tracking guards. [Lesson 12](12-write-through-durability-and-index.md) exercises this with live builders.
- **Schema 2**: native typed head/tag tracking uses repository schema 2. Opening older schema-1 storage fails closed with `dml.IntegrityError` (`unsupported_schema`) without modifying bytes.
- **No `del origin.refs.heads[name]` without tracking**: deleting a remote head requires an existing local tracking head for that name (`InvalidStateError` if absent)—there is no unguarded delete.

---

Previous: [Lesson 9: Typed remote descriptors, options, and lazy selectors](09-remote-descriptors-and-lazy-refs.md) | Next: [Lesson 11: Sealed `SyncOperation` recovery, error hierarchy, and scope](11-sync-operations-recovery-and-scope.md)

# Lesson 7: Sync and Tracking

> Informative walkthrough. Authoritative spec: [Guarded synchronization porcelain](../docs/spec/python.md#guarded-synchronization-porcelain) and [Offline tracking snapshots](../docs/spec/python.md#offline-tracking-snapshots).

Push explicitly publishes one selected local head or tag; fetch updates only
local tracking observations. Neither operation adopts a remote result into
local heads or tags. Filesystem/SSH endpoints use native repository transfer;
CAS endpoints use native selected-record deltas in immutable DMLK packs, not
per-record object-store writes. Remote metadata/catalogs and local verified index
caches are not new repository entities. The same original semantic guards and
clean-close acknowledgment boundary apply to both transports.

## Push named heads and local-tag snapshots

A head push expects the observed same-name tracking head ID, or remote absence
if none is tracked. A tag push always requires remote absence, even at the same
ID. Tracking advances only after clean remote acknowledgment and a successful
local definition/tracking comparison. Heads-only `force=True` retains that exact
tracking lease; there is no blind overwrite or manual guard override. See
[atomic batches and guarded force](09-batches-and-force.md).
Index refs are local WIP roots, not sync inventory or publication targets.

The filesystem endpoint is closed before sync opens it; never open the same
physical repository twice in one process or synchronize it with itself.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint = base / "remote"
    with dml.open(endpoint, create=True, default_branch=None):
        pass
    with dml.open(base / "source", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("greeting").commit(["hello", "sync"])
        repo.refs.tags["main"] = main             # same name, distinct ref kind
        repo.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        origin = repo.remotes["origin"]
        pushed = origin.push(main)
        tracked = repo.refs.remotes["origin"]
        assert pushed.id == main.id and pushed.tag_name is None
        assert tracked.heads["main"].id == main.id
        tag = repo.refs.tags["main"]
        assert tag.tag_name == "main"
        origin.push(tag)
        assert tracked.tags["main"].id == main.id
        try:
            origin.push(tag)                       # fresh operation, existing remote tag
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("tag publication requires absence")
        try:
            origin.push(main.commit)               # ordinary Commit has no push name
        except dml.InvalidArgumentError:
            assert main.commit.tag_name is None
        else:
            raise AssertionError("IDs do not imply a head or tag name")
```

The selection is pinned: moving/deleting the source ref does not refresh it.
Historical typed receipt recovery is distinct from a fresh tag publication
([Lesson 8](08-sync-recovery-and-errors.md)).

## Fetch to tracking, then explicitly adopt or prune

`selector.fetch(commit=...)` accepts an exact 16-byte ID or a same-Repository
Head/Commit; omission selects the current typed tip. The remote ref must match
that selection. Tracking snapshots are immutable Commits with `tag_name=None`,
including tracked tags. Reading them is offline, without resolving a definition
or contacting an endpoint.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint = base / "remote"
    with dml.open(endpoint, create=True, default_branch=None):
        pass
    descriptor = dml.FilesystemRemote(str(endpoint))
    with dml.open(base / "source", create=True) as source:
        main = source.refs.heads["main"]
        main.dag("result").commit("published")
        tip = main.id
        source.refs.tags["v1"] = main
        source.remotes["origin"] = descriptor
        source.remotes["origin"].push(main)
        source.remotes["origin"].push(source.refs.tags["v1"])

    with dml.open(base / "receiver", create=True) as repo:
        repo.remotes["origin"] = descriptor
        origin = repo.remotes["origin"]
        before = repo.refs.heads["main"].commit
        fetched = origin.refs.heads["main"].fetch(commit=tip)
        tag = origin.refs.tags["v1"].fetch()
        assert fetched.id == tag.id == tip
        assert repo.refs.heads["main"].commit == before and not repo.refs.tags
        inventory = origin.fetch()                # all heads and tags, atomic tracking receive
        assert set(inventory["heads"]) == {"main"}
        assert set(inventory["tags"]) == {"v1"}
        assert set(repo.remotes.fetch()) == {"origin"}
        tracked = repo.refs.remotes["origin"]       # offline observations, not selectors
        assert list(repo.refs.remotes) == ["origin"]
        assert tracked.tags["v1"]["result"].value == "published"
        assert tag.tag_name is None
        repo.refs.heads["adopted"] = fetched
        repo.refs.tags["v1"] = tag
        assert repo.refs.tags["v1"].tag_name == "v1"
        tracked.heads.delete_expected("main", fetched)  # explicit pinned-ID guard
        assert tracked.tags.pop("v1") == tag
        assert tracked.tags.pop("missing", None) is None
        origin.refs.tags["v1"].fetch()
        del tracked.tags["v1"]                    # atomic select + expected-delete
        assert list(repo.refs.remotes) == []
```

Tracking mappings have no assignment operation. `delete_expected` never refreshes
its supplied guard; a stale ID rejects atomically. `del`/`pop` select and delete
within one writer. No pruning changes local refs or implicitly collects objects.
Wrappers alone do not retain objects against GC.

Bulk fetch selects the typed inventory and receives all selected tracking refs
in one definition/ALL-tracking-CAS transaction after clean source close. A failed
batch does not partially advance tracking; missing remote refs do not prune it.
Separate remotes still complete independently. `error.operation` is available only
after a resumable checkpoint exists; earlier negotiation failures have no saved
operation.

## Pull policies and guarded remote ref deletion

`origin.pull(head)` fetches the same-name head, then fast-forwards by default.
A rejected merge leaves the fetched tracking snapshot available for inspection.
With `ff_only=False`, the [local merge policies](05-local-merging.md) apply;
`strict=True` opts into conflict rejection instead of default ours.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    endpoint = base / "remote"
    with dml.open(endpoint, create=True, default_branch=None):
        pass
    with dml.open(base / "a", create=True) as a, dml.open(base / "b", create=True) as b:
        for repo in (a, b):
            repo.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        outgoing, incoming = a.remotes["origin"], b.remotes["origin"]
        source, local = a.refs.heads["main"], b.refs.heads["main"]
        source.dag("shared").commit("base")
        outgoing.push(source)
        assert incoming.pull(local).id == source.id  # default fast-forward
        source.dag("shared").commit("theirs")
        source.dag("source_only").commit(1)
        outgoing.push(source)
        local.dag("shared").commit("ours")
        before = local.commit
        for flags in ({}, {"ff_only": False, "strict": True}):
            try:
                incoming.pull(local, **flags)
            except dml.MergeConflictError:
                assert local.commit == before
                assert b.refs.remotes["origin"].heads["main"].id == source.id
            else:
                raise AssertionError("divergent/strict pull must reject")
        merged = incoming.pull(local, ff_only=False)
        tracked = b.refs.remotes["origin"].heads
        assert merged.parents == (before, tracked["main"])
        assert local["shared"].value == "ours" and local["source_only"].value == 1
        incoming.push(local)
        expected = tracked["main"]
        del incoming.refs.heads["main"]            # existing tracking is the sole guard
        assert local.commit == expected
        assert b.refs.heads["main"].commit == tracked["main"] == expected
        try:
            del incoming.refs.tags["v1"]
        except dml.InvalidStateError:
            pass                                  # no matching local tracking-tag guard
        else:
            raise AssertionError("deletion requires an existing tracking tag")
```

Remote head/tag deletion requires existing same-kind local tracking; without it,
`InvalidStateError` is raised. It preserves local heads/tags/tracking, other remote
refs, objects and receipts. There is no automatic retry, force or manual guard.
Pull flags accept exact `bool`s and are validated before fetch.

[Previous: Remotes and Options](06-remotes-and-options.md) · [Index](README.md) · [Next: Sync Recovery and Errors](08-sync-recovery-and-errors.md)

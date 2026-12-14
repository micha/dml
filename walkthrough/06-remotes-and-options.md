# Lesson 6: Remotes and Options

> Informative walkthrough. Authoritative spec: [Typed remote definitions and lazy selectors](../docs/spec/python.md#typed-remote-definitions-and-lazy-selectors) and [Named remote helpers](../docs/spec/python.md#named-remote-helpers).

`repo.remotes` stores endpoint **definitions**, separate from the local tracking
**observations** in `repo.refs.remotes`. Defining a remote and selecting its refs
are offline operations, not synchronization.

## Immutable descriptors and create-only definitions

The four descriptors expose `.backend` and a fresh JSON `.target` copy.
Constructing/saving descriptors and selecting remote refs never opens an
endpoint, launches an adapter or checks target existence. Filesystem paths must
already be absolute strings; SSH configuration and credentials belong outside
the target. Plugin backends cannot alias built-ins.

```python
from dataclasses import FrozenInstanceError
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "local", create=True) as repo:
        missing = (Path(tmp) / "not-created").resolve()
        descriptors = {
            "files": dml.FilesystemRemote(str(missing)),
            "ssh": dml.SshRemote(host="dml-peer"),
            "s3": dml.S3Remote(bucket="team-bucket", prefix="models", region="us-east-1"),
            "plugin": dml.PluginRemote("example", {"project": "models"}),
        }
        for name, descriptor in descriptors.items():
            repo.remotes[name] = descriptor
            assert repo.remotes[name].target == descriptor
            copy = descriptor.target
            copy.clear()
            assert descriptor.target              # independent copy
        assert descriptors["files"].backend == "filesystem"
        try:
            descriptors["files"].backend = "ssh"
        except FrozenInstanceError:
            pass
        else:
            raise AssertionError("descriptors are immutable")
        try:
            repo.remotes["files"] = descriptors["files"]
        except dml.InvalidStateError:
            pass                                  # even identical assignment rejects
        else:
            raise AssertionError("remote definitions are create-only")
        assert not missing.exists()                # no endpoint IO
        removed = repo.remotes.pop("plugin")
        assert isinstance(removed, dml.Remote)
        assert repo.remotes.pop("missing", None) is None
        del repo.remotes["s3"]                     # no tracking rows to prune
        assert list(repo.remotes) == ["files", "ssh"]
```

Targets recursively reject reserved credential/runtime fields. Unknown
plugin-specific secrets cannot be recognized automatically; keep them external
in `runtime_options`, never in saved targets.

## In-memory options and lazy typed selectors

The only option keys are `timeout`, `ssh_config`, `pack_cache`, `piece_budget`
and `runtime_options`. Values replace inherited options; `None` clears a key.
`runtime_options` replaces the whole object rather than recursively merging it.
Options are copied, never persisted, and omitted from representations.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        repo.remotes["origin"] = dml.SshRemote(host="dml-peer")
        origin = repo.remotes["origin"]
        configured = origin.with_options(
            timeout=30, ssh_config=Path(tmp) / "ssh-config",
            piece_budget=0, runtime_options={"token": "external-secret"},
        )
        assert repo.remotes["origin"].options == {}  # not saved
        copied = configured.options
        copied["runtime_options"]["token"] = "changed"
        assert configured.options["runtime_options"]["token"] == "external-secret"
        trimmed = configured.with_options(
            ssh_config=None, piece_budget=None, runtime_options={"scope": "read"},
        )
        assert "ssh_config" not in trimmed.options
        assert trimmed.options["runtime_options"] == {"scope": "read"}
        assert "external-secret" not in repr(configured)
        repo.remotes["archive"] = dml.S3Remote(
            bucket="team-bucket", prefix="models", region="us-east-1",
        )
        archive = repo.remotes["archive"].with_options(pack_cache=Path(tmp) / "cache")
        assert archive.options["pack_cache"] == str(Path(tmp) / "cache")
        assert "pack_cache" not in archive.with_options(pack_cache=None).options

        head = configured.refs.heads["main"]
        tag = configured.refs.tags["main"]
        assert isinstance(head, dml.RemoteRef)
        assert head.remote is configured
        assert (head.kind, tag.kind, head.name) == ("head", "tag", "main")
        assert head != tag and not hasattr(head, "id")
        try:
            list(configured.refs.heads)
        except TypeError:
            pass                                  # select names; do not enumerate
        else:
            raise AssertionError("remote selectors are not an inventory")
```

`pack_cache` overrides the native verified index-tail cache for CAS backends,
not filesystem/SSH sync; its default is `<repo>/.dml-pack-cache`. It never certifies
a remote pack body or retains objects. These files and private ephemeral LMDB
planning indexes are outside repository storage, and compact copies exclude them.
There is no `manifest_cache` compatibility option. For packed CAS, `piece_budget`
counts missing packs actually transferred; repository endpoints count pieces.
Timeout is finite and in `(0, 86400]`; a piece budget is a nonnegative exact
integer. Paths are nonempty string-valued paths. Runtime options are a strict
JSON object, at most 4096 encoded bytes. Construction does not open these paths.
`Remote` and `RemoteRef` are returned handles, not supported direct constructors.

## S3 deployment boundary

Install `dml-remote-s3` separately on trusted PATH; the core wheel has no SDK or
other runtime dependency. Use a dedicated initially empty prefix in an existing
general-purpose bucket. Credentials, SSH configuration and runtime options stay
outside saved targets. Routine sync, receipt administration and online repack
make no listing/deletion calls and need no deletion permission. They need
metadata/pack read-write permissions; AWS may additionally require scoped
`ListBucket` permission for absence visibility rather than HTTP 403. A separate
GC role needs prefix-scoped listing and deletion only under `PREFIX/packs/*`,
never `metadata.json`. Advertised GC capabilities do not grant IAM permissions.
The [S3 deployment contract](../docs/spec/remote-adapters.md#s3-deployment-and-limits)
owns the exact requirements; the examples here do not verify AWS, IAM or TLS.

## Guarded retarget and deletion

Mutation compares the handle's original definition, never a refreshed target.
Tracking pruning and definition replacement/deletion share one transaction:
**every** tracking head and tag must be explicitly listed with its expected
snapshot. Omitting a row rolls back the whole batch.

```python
from pathlib import Path
import tempfile
import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    peer_a, peer_b = base / "peer-a", base / "peer-b"
    for path in (peer_a, peer_b):
        with dml.open(path, create=True, default_branch=None):
            pass
    with dml.open(base / "local", create=True) as repo:
        main = repo.refs.heads["main"]
        main.dag("result").commit("v1")
        repo.refs.tags["main"] = main
        repo.remotes["origin"] = dml.FilesystemRemote(str(peer_a))
        origin = repo.remotes["origin"].with_options(timeout=30)
        origin.push(main)                          # Lesson 7 explains synchronization
        origin.push(repo.refs.tags["main"])
        tracked = repo.refs.remotes["origin"]
        head, tag = tracked.heads["main"], tracked.tags["main"]
        try:
            origin.delete(expected_tracking=[("main", head)])
        except dml.InvalidStateError:
            assert tracked.heads["main"] == head   # omitted tag: no partial pruning
            assert tracked.tags["main"] == tag
        else:
            raise AssertionError("unlisted tracking must block deletion")

        moved = origin.retarget(
            dml.FilesystemRemote(str(peer_b)),
            expected_tracking=[("main", head)], expected_tracking_tags=[("main", tag)],
        )
        assert list(repo.refs.remotes) == []
        assert moved.options == {}                # credentials do not follow retarget
        assert origin.options == {"timeout": 30}  # old handle remains unchanged
        try:
            origin.delete()
        except dml.ConflictError:
            pass                                  # stale pinned definition
        else:
            raise AssertionError("stale remote handle must reject")
        moved.delete()
        assert "origin" not in repo.remotes
```

`del repo.remotes[name]` and `.pop(name)` prune nothing and reject any tracking
rows. Orphan tracking also blocks a new definition under the same name; local
`repo.refs.index` entries do not. Definition/ref guards compare values, not
ABA generations, and do not authenticate endpoint identity.

[Previous: Local Merging](05-local-merging.md) · [Index](README.md) · [Next: Sync and Tracking](07-sync-and-tracking.md)

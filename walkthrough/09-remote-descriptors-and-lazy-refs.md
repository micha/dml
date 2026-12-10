# Lesson 9: Typed remote descriptors, options, and lazy selectors

> Status: Informative walkthrough. The [Typed remote definitions and lazy selectors](../docs/spec/python.md#typed-remote-definitions-and-lazy-selectors) section is authoritative for implemented behavior.

Saved remote definitions live under **`repo.remotes`** (mirroring LMDB's `meta/remotes/<name>`), separate from local tracking snapshots (`repo.refs.remotes`, covered in Lesson 10). Creating, inspecting, configuring, and selecting from `repo.remotes` is **offline**—no endpoint existence checks, adapter launches, or network IO happen until you explicitly call a sync method.

## The four immutable target descriptors

| Descriptor | Required fields | Notes |
| --- | --- | --- |
| `dml.FilesystemRemote(repository)` | absolute path `str` | Does not resolve paths or check existence |
| `dml.SshRemote(host=...)` | restricted ASCII host alias `str` | User/port/keys stay external in `ssh_config` |
| `dml.S3Remote(bucket=..., prefix=..., region=...)` | bucket, prefix (≤ 877 chars), AWS region | Uses `dml-remote-s3` on `PATH` when syncing |
| `dml.PluginRemote(backend, target)` | non-built-in backend name + canonical JSON `dict` | Launches `dml-remote-<backend>` on `PATH`; cannot alias `filesystem`/`ssh`/`s3` |

Descriptors reject the [reserved credential and runtime-option keys](../docs/spec/python.md#named-remote-helpers) recursively (`credentials`, `password`, `timeout`, `ssh_config`, `endpoint_url`, `aws_profile`, `runtime_options`, `backend`, etc.) with `dml.InvalidArgumentError`. Unknown plugin-specific secret names cannot be inferred: a key such as `token` still belongs in external `runtime_options`, never in a saved target.

## Example 1: Defining remotes, in-memory options, and lazy `RemoteRef` selectors

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    local = Path(tmp) / "local"
    missing_target = Path(tmp) / "does-not-exist-yet"

    with dml.open(local, create=True) as repo:
        # 1. Register typed descriptors (purely offline, create-only)
        repo.remotes["fs"] = dml.FilesystemRemote(str(missing_target))
        repo.remotes["origin"] = dml.SshRemote(host="dml-peer")
        repo.remotes["archive"] = dml.S3Remote(
            bucket="team-bucket", prefix="models/v1", region="us-east-1",
        )
        repo.remotes["gcs"] = dml.PluginRemote("gcs", {"bucket": "my-gcs", "prefix": "dml"})

        assert list(repo.remotes) == ["archive", "fs", "gcs", "origin"]  # sorted names
        assert not missing_target.exists()  # target was never opened or created

        # Create-only: even identical reassignment raises InvalidStateError
        try:
            repo.remotes["origin"] = dml.SshRemote(host="dml-peer")
        except dml.InvalidStateError:
            pass
        else:
            raise AssertionError("expected InvalidStateError on duplicate remote name")

        # 2. Inspect descriptor metadata (fresh dict copy; repr hides target details)
        origin = repo.remotes["origin"]
        assert isinstance(origin, dml.Remote)
        assert origin.name == "origin"
        assert origin.target.backend == "ssh"
        assert origin.target.target == {"host": "dml-peer"}
        assert "dml-peer" not in repr(origin)

        # 3. External runtime/credential options live ONLY in memory (never in LMDB)
        configured = origin.with_options(
            timeout=30,
            ssh_config="/etc/ssh/dml_config",
            runtime_options={"token": "top-secret"},
        )
        assert configured.options["timeout"] == 30
        assert "top-secret" not in repr(configured)
        assert repo.remotes["origin"].options == {}  # nothing persisted to LMDB

        # Pass None to clear an inherited option; runtime_options replaces wholesale
        trimmed = configured.with_options(ssh_config=None, runtime_options={"scope": "ro"})
        assert "ssh_config" not in trimmed.options
        assert trimmed.options["runtime_options"] == {"scope": "ro"}

        # 4. Lazy RemoteRef selectors mirror repo.refs with zero network IO
        r_head = configured.refs.heads["main"]
        r_tag = configured.refs.tags["main"]
        assert isinstance(r_head, dml.RemoteRef)
        assert (r_head.kind, r_tag.kind) == ("head", "tag")
        assert r_head != r_tag
        assert "top-secret" not in repr(r_tag)
        assert not hasattr(r_tag, "id") and not hasattr(r_tag, "value")

        # Remote ref namespaces support explicit name selection only (not iteration)
        try:
            list(origin.refs.heads)
        except TypeError:
            pass
        else:
            raise AssertionError("remote ref namespace should not be iterable")

        # 5. Remove an unused remote with del or pop()
        removed = repo.remotes.pop("gcs")
        assert removed.target.backend == "gcs"
        assert repo.remotes.pop("missing", None) is None
        del repo.remotes["archive"]
```

## Example 2: Pinned `Remote.delete()` and `Remote.retarget()` with tracking guards

A `Remote` handle is **pinned** to the definition it observed. If tracking rows exist for that remote, neither `del repo.remotes[name]` nor `remote.delete()` / `remote.retarget(...)` will silently wipe them—you must explicitly list every tracking head and tracking tag to prune in the **same atomic transaction**:

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    base = Path(tmp).resolve()
    peer_a, peer_b, local = base / "peer-a", base / "peer-b", base / "local"
    for p in (peer_a, peer_b):
        with dml.open(p, create=True, default_branch=None):
            pass

    with dml.open(local, create=True) as repo:
        head = repo.refs.heads["main"]
        with head.dag("item") as dag:
            dag.commit("v1")
        repo.refs.tags["main"] = head

        repo.remotes["origin"] = dml.FilesystemRemote(str(peer_a))
        origin = repo.remotes["origin"].with_options(timeout=45)

        # Populate both a tracking head and a tracking tag under "origin" (Lesson 10)
        origin.push(head)
        origin.push(repo.refs.tags["main"])
        tracked_head = repo.refs.remotes["origin"].heads["main"]
        tracked_tag = repo.refs.remotes["origin"].tags["main"]

        # 1. Unlisted tracking rows block deletion/retarget and roll back the whole batch
        try:
            origin.delete(expected_tracking=[("main", tracked_head)])  # omits tracked_tag!
        except dml.InvalidStateError:
            # Tracking head was NOT deleted because the transaction rolled back atomically:
            assert repo.refs.remotes["origin"].heads["main"] == tracked_head
        else:
            raise AssertionError("unlisted tracking tag should block deletion")

        # 2. Retarget atomically prunes both kinds, deletes old definition, creates new one
        moved = origin.retarget(
            dml.FilesystemRemote(str(peer_b)),
            expected_tracking=[("main", tracked_head)],
            expected_tracking_tags=[("main", tracked_tag)],
        )
        assert list(repo.refs.remotes) == []
        # Retarget clears in-memory options so credentials never leak to the new endpoint:
        assert moved.options == {}
        assert origin.options == {"timeout": 45}  # old pinned handle unchanged

        # 3. Stale pinned handle rejects mutation with ConflictError (never refreshes)
        try:
            origin.delete()
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("stale Remote handle should raise ConflictError")

        moved.delete()
        assert "origin" not in repo.remotes
```

## Details worth knowing

- **Allowed `with_options` keys**: only `timeout` (exact finite int/float in `(0, 86400]`), `piece_budget` (nonnegative exact `int`), `ssh_config` (nonempty NUL-free `str`/`PathLike`), `manifest_cache` (nonempty NUL-free `str`/`PathLike`, CAS backends only), and `runtime_options` (strict JSON `dict` ≤ 4096 bytes).
- **Obtain handles via lookup**: `Remote` and `RemoteRef` are returned handle types obtained through `repo.remotes[name]` and `remote.refs.heads[name]` / `.tags[name]`, not standalone constructors.
- **No blind pruning**: `del repo.remotes[name]` and `repo.remotes.pop(name)` prune nothing—they succeed only when the remote has zero tracking heads and zero tracking tags.
- **Orphan tracking blocks `repo.remotes[name] = ...`**: if tracking rows already exist under a remote label with no saved definition, creating a remote with that label rejects until those rows are explicitly pruned. Local `repo.refs.index` entries are not tracking rows and do not block these guards; [Lesson 12](12-write-through-durability-and-index.md) demonstrates that separation.

---

Previous: [Lesson 8: Local tags (`repo.refs.tags`) and tag snapshot origin](08-local-tags-and-tag-origin.md) | Next: [Lesson 10: Guarded push, tracking-first fetch, pull, and remote head deletion](10-sync-push-fetch-pull-and-tracking.md)

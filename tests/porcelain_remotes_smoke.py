"""Installed M5-only smoke: target metadata and lazy refs, never synchronization."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core, builtin, calls, remotes, cli


with tempfile.TemporaryDirectory(prefix="dml-remotes-smoke-") as temp:
    directory = Path(temp).resolve(strict=True)
    path = directory / "local"
    missing = directory / "must-not-be-opened"
    with dml.open(path, create=True) as repo:
        for name, descriptor in (
            ("filesystem", dml.FilesystemRemote(str(missing))),
            ("origin", dml.SshRemote(host="dml-peer")),
            ("s3", dml.S3Remote(bucket="sample-bucket", prefix="smoke/repo", region="us-east-1")),
            ("plugin", dml.PluginRemote("not-installed-m5", {"scope": "smoke"})),
        ):
            repo.remotes[name] = descriptor
        origin = repo.remotes["origin"]
        head, tag = origin.refs.heads["same"], origin.refs.tags["same"]
        assert head.kind == "head" and tag.kind == "tag" and head != tag
        assert head.name == tag.name == "same"
        assert list(repo.refs.remotes) == [] and not missing.exists()
        assert all(not hasattr(tag, key) for key in ("id", "value", "dag", "delete"))
        assert callable(tag.fetch)  # M6 adds explicit IO, never eager selection IO.
        secret = "external-smoke-token"
        configured = origin.with_options(timeout=10, runtime_options={"credentials": {"token": secret}})
        assert secret not in repr(configured) and secret not in repr(configured.refs.tags["v0"])
        assert repo.remotes["origin"].options == {}
        assert remotes.get_remote(repo._handle, b"origin") == (b"ssh", {"host": "dml-peer"})
        snapshot = repo.refs.heads["main"].commit
        with repo._transaction(write=True) as tx:
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", snapshot.id, None)
            core.txn_tracking_tag_advance_expected(tx, b"origin", b"same", snapshot.id, None)
        try:
            origin.delete(expected_tracking=[("same", snapshot)])
        except dml.InvalidStateError:
            pass
        else:
            raise AssertionError("unpruned tag must block deletion")
        assert repo.refs.remotes["origin"].heads["same"].id == snapshot.id
        moved = origin.retarget(dml.SshRemote(host="next-peer"), expected_tracking=[("same", snapshot)],
                                expected_tracking_tags=[("same", snapshot)])
        assert list(repo.refs.remotes) == []
        try:
            origin.delete()
        except dml.ConflictError:
            pass
        else:
            raise AssertionError("stale definition must not be refreshed")
        moved.delete()
        assert "origin" not in repo.remotes
    with dml.open(path) as reopened:
        assert list(reopened.remotes) == ["filesystem", "plugin", "s3"]
        assert reopened.remotes["plugin"].options == {}
        assert reopened.remotes["filesystem"].target.target == {"repository": str(missing)}
    assert not missing.exists()

print("M5-only typed descriptors, guarded definition CRUD, external options and lazy refs passed")

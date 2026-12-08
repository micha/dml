"""Installed Spike 2 M2 offline tracking smoke, not full Spike 2 sync acceptance."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core, remotes


def main():
    with tempfile.TemporaryDirectory() as temporary:
        path = Path(temporary) / "repo"
        with dml.open(path, create=True) as repo:
            head = repo.refs.heads["main"]
            base = head.commit
            with head.dag("answer") as dag:
                dag.commit(42)
            repo.refs.tags["local"] = head
            remotes.add_remote(repo._handle, b"origin", b"ssh", {"host": "example.org"})
            tx = core.txn_begin(repo._handle, core.TXN_WRITE)
            try:
                core.txn_tracking_ref_advance_expected(tx, b"origin", b"same", base.id, None)
                core.txn_tracking_tag_advance_expected(tx, b"origin", b"same", head.id, None)
                core.txn_commit(tx)
            finally:
                core.txn_abort(tx)
            origin = repo.refs.remotes["origin"]
            tracked_head, tracked_tag = origin.heads["same"], origin.tags["same"]
            assert tracked_head.id == base.id
            assert tracked_tag["answer"].value == 42
            assert tracked_tag.parents == (base,)
            assert tracked_tag.tag_name is None
            assert repo.refs.tags["local"].tag_name == "local"
            assert not hasattr(tracked_tag, "dag")
            assert list(repo.refs.remotes) == ["origin"]
            assert list(origin.heads) == list(origin.tags) == ["same"]
            try:
                remotes.remove_remote(repo._handle, b"origin", b"ssh", {"host": "example.org"},
                                      expected_tracking=[(b"same", base.id)])
            except core.Error as error:
                assert error.args[0] == "invalid_state"
            else:
                raise AssertionError("unlisted tracking tag did not block whole batch")
            assert origin.heads["same"].id == base.id
            repo.refs.heads["adopted"] = tracked_tag
            assert repo.refs.heads["adopted"].commit.tag_name is None
            origin.heads.delete_expected("same", tracked_head)
            assert origin.tags.pop("same").id == tracked_tag.id
            remotes.remove_remote(repo._handle, b"origin", b"ssh", {"host": "example.org"})
            assert tracked_tag["answer"].value == 42
        with dml.open(path) as reopened:
            assert list(reopened.refs.remotes) == []
            assert reopened.refs.heads["adopted"]["answer"].value == 42
    print("Spike 2 M2 installed offline head/tag tracking smoke passed (no transport)")


if __name__ == "__main__":
    main()

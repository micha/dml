"""Spike 2 M2: offline typed tracking, pinned snapshots and explicit release."""

from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core, remotes
from daggerml._sync_files import SyncError


class PorcelainTrackingTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.main = self.repo.refs.heads["main"]
        self.root = self.main.commit

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def publish(self):
        with self.main.dag("answer") as dag:
            dag.commit(42)
        return self.main.commit

    def advance(self, kind, name, commit, expected=None, remote="origin"):
        fn = core.txn_tracking_tag_advance_expected if kind == "tags" else core.txn_tracking_ref_advance_expected
        with self.repo._transaction(write=True) as tx:
            fn(tx, remote.encode(), name.encode(), commit.id, None if expected is None else expected.id)

    def test_offline_namespaces_order_and_no_public_assignment(self):
        refs = self.repo.refs.remotes
        self.assertEqual(list(refs), [])
        self.assertEqual(list(refs["absent"].heads), [])
        self.assertEqual(list(refs["absent"].tags), [])
        self.assertNotIn("absent", refs)
        self.advance("heads", "same", self.root)
        self.advance("tags", "same", self.root)
        self.advance("tags", "zeta", self.root)
        self.advance("tags", "a", self.root, remote="origin2")
        self.assertEqual(list(refs), ["origin", "origin2"])
        self.assertEqual(len(refs), 2)
        self.assertIn("origin", refs)
        origin = refs["origin"]
        self.assertEqual(list(origin.heads), ["same"])
        self.assertEqual(list(origin.tags), ["same", "zeta"])
        self.assertEqual([k for k, _ in origin.tags.items()], ["same", "zeta"])
        self.assertIsNone(origin.tags.get("missing"))
        self.assertEqual(origin.tags.get("missing", 5), 5)
        self.assertNotIn("missing", origin.tags)
        self.assertEqual(list(self.repo.refs.tags), [])
        self.assertEqual(list(self.repo.refs.heads), ["main"])
        # A deletion-only mapping may report the missing assignment slot as
        # AttributeError (__setitem__) rather than TypeError on CPython.
        with self.assertRaises((TypeError, AttributeError)):
            origin.heads["new"] = self.main
        with self.assertRaises((TypeError, AttributeError)):
            origin.tags["new"] = self.main
        with self.assertRaises(TypeError):
            refs["new"] = origin
        self.assertFalse(hasattr(origin, "fetch"))
        self.assertFalse(hasattr(origin, "push"))
        self.assertFalse(hasattr(origin.tags, "update"))
        # A saved definition alone never manufactures a tracking observation.
        remotes.add_remote(self.repo._handle, b"defined", b"ssh", {"host": "example.org"})
        self.assertNotIn("defined", refs)

    def test_snapshots_are_pinned_and_tracking_is_not_local_tag_origin(self):
        tip = self.publish()
        self.repo.refs.tags["local"] = tip
        self.advance("heads", "same", self.root)
        self.advance("tags", "same", tip)
        origin = self.repo.refs.remotes["origin"]
        head, tag = origin.heads["same"], origin.tags["same"]
        self.assertIsInstance(head, dml.Commit)
        self.assertIsInstance(tag, dml.Commit)
        self.assertIsNone(head.tag_name)
        self.assertIsNone(tag.tag_name)
        self.assertEqual(tag, self.repo.refs.tags["local"])
        self.assertEqual(tag["answer"].value, 42)
        self.assertEqual(tag.parents, (self.root,))
        self.assertIsNone(tag.parents[0].tag_name)
        for snapshot in (head, tag):
            for attr in ("dag", "merge", "delete"):
                self.assertFalse(hasattr(snapshot, attr))
            with self.assertRaises(AttributeError):
                snapshot.id = self.root.id
        self.advance("heads", "same", tip, self.root)
        self.advance("tags", "same", self.root, tip)  # explicit rewind permitted
        self.assertEqual((head.id, tag.id), (self.root.id, tip.id))
        self.assertEqual((origin.heads["same"].id, origin.tags["same"].id), (tip.id, self.root.id))
        self.repo.refs.heads["adopted"] = tag
        self.repo.refs.tags["adopted"] = tag
        self.assertIsNone(self.repo.refs.heads["adopted"].commit.tag_name)
        self.assertEqual(self.repo.refs.tags["adopted"].tag_name, "adopted")
        self.assertIsNone(tag.tag_name)

    def test_expected_delete_is_pinned_and_value_based(self):
        tip = self.publish()
        self.advance("tags", "same", self.root)
        tags = self.repo.refs.remotes["origin"].tags
        observed = tags["same"]
        self.advance("tags", "same", tip, self.root)
        with self.assertRaises(dml.InvalidStateError):
            tags.delete_expected("same", observed)
        self.assertEqual(tags["same"].id, tip.id)
        self.advance("tags", "same", self.root, tip)  # ABA is intentionally not detected
        tags.delete_expected("same", observed)
        self.assertNotIn("same", tags)
        with self.assertRaises(dml.NotFoundError):
            tags.delete_expected("same", observed)
        self.assertEqual(observed.id, self.root.id)

    def test_del_pop_are_typed_atomic_and_defaulted(self):
        for kind in ("heads", "tags"):
            self.advance(kind, "same", self.root)
        origin = self.repo.refs.remotes["origin"]
        removed = origin.tags.pop("same")
        self.assertEqual(removed.id, self.root.id)
        self.assertIsNone(removed.tag_name)
        self.assertEqual(origin.heads["same"].id, self.root.id)
        self.assertEqual(origin.tags.pop("missing", "fallback"), "fallback")
        with self.assertRaises(dml.NotFoundError):
            origin.tags.pop("missing")
        with self.assertRaises(TypeError):
            origin.tags.pop("missing", 1, 2)
        del origin.heads["same"]
        with self.assertRaises(dml.NotFoundError):
            del origin.heads["same"]
        self.assertEqual(list(self.repo.refs.remotes), [])
        self.assertEqual(self.repo.refs.heads["main"].id, self.root.id)

    def test_pop_reads_and_deletes_in_one_write_transaction(self):
        self.advance("tags", "v0", self.root)
        calls = []
        get, delete = core.txn_ref_read_raw, core.txn_tracking_tag_delete_expected
        def observed_get(tx, kind, remote, name):
            calls.append(("get", tx))
            self.assertEqual(kind, core.REF_TAG)
            return get(tx, kind, remote, name)
        def observed_delete(tx, remote, name, expected):
            calls.append(("delete", tx))
            return delete(tx, remote, name, expected)
        with patch.object(core, "txn_ref_read_raw", observed_get), patch.object(
                core, "txn_tracking_tag_delete_expected", observed_delete):
            removed = self.repo.refs.remotes["origin"].tags.pop("v0")
        self.assertEqual([c[0] for c in calls], ["get", "delete"])
        self.assertIs(calls[0][1], calls[1][1])
        self.assertEqual(removed.id, self.root.id)

    def test_names_expected_targets_and_closed_lifetime(self):
        for invalid in ("", "bad/name", "é", "-bad", "x" * 129, 1, b"origin"):
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.remotes[invalid]
            for fn in (lambda: self.repo.refs.remotes["origin"].heads[invalid],
                       lambda: self.repo.refs.remotes["origin"].tags.pop(invalid, None),
                       lambda: self.repo.refs.remotes["origin"].tags.delete_expected(invalid, self.root)):
                with self.assertRaises(dml.InvalidArgumentError):
                    fn()
        tags = self.repo.refs.remotes["origin"].tags
        for value in (None, self.root.id, object(), 1):
            with self.assertRaises(dml.InvalidArgumentError):
                tags.delete_expected("v0", value)
        with dml.open(Path(self.temp.name) / "other", create=True) as other:
            with self.assertRaises(dml.InvalidArgumentError):
                tags.delete_expected("v0", other.refs.heads["main"])
        self.advance("tags", "v0", self.root)
        snapshot = tags["v0"]
        tx = core.txn_begin(self.repo._handle, core.TXN_READ)
        try:
            with self.assertRaises(RuntimeError):
                tags["v0"]
        finally:
            core.txn_abort(tx)
        self.repo.close()
        self.assertEqual(snapshot.id, self.root.id)
        for fn in (lambda: tags["v0"], lambda: len(tags), lambda: list(snapshot),
                   lambda: self.repo.refs.remotes["origin"], lambda: tags.pop("missing", None)):
            with self.assertRaises(dml.InvalidStateError):
                fn()
        with dml.open(self.path) as reopened:
            self.assertEqual(reopened.refs.remotes["origin"].tags["v0"].id, snapshot.id)

    def test_tracking_only_retention_both_kinds_and_release(self):
        tip = self.publish()
        self.advance("heads", "same", tip)
        self.advance("tags", "same", tip)
        origin = self.repo.refs.remotes["origin"]
        snapshot = origin.tags["same"]
        # WIP snapshots are intentionally collectible after terminal publication.
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        del self.repo.refs.heads["main"]
        with self.repo._transaction(write=True) as tx:
            self.assertEqual(core.txn_collect_garbage(tx), 0)
        del origin.heads["same"]
        with self.repo._transaction(write=True) as tx:
            self.assertEqual(core.txn_collect_garbage(tx), 0)
        self.assertEqual(snapshot["answer"].value, 42)
        self.assertEqual(snapshot.parents, (self.root,))
        with self.repo._transaction() as tx:
            stats, report = core.txn_stats(tx), core.txn_check_integrity(tx)
            self.assertEqual((stats["tracking"], stats["heads"], stats["tags"]), (1, 0, 0))
            self.assertEqual((report["refs"], report["broken_refs"], report["intact_unreachable_objects"]), (1, 0, 0))
        origin.tags.delete_expected("same", snapshot)
        with self.repo._transaction(write=True) as tx:
            self.assertGreater(core.txn_collect_garbage(tx), 0)
        with self.assertRaises(dml.NotFoundError):
            list(snapshot)
        self.assertIsNone(snapshot.tag_name)

    def test_removal_and_retarget_require_exact_both_kind_pruning(self):
        raw = self.repo._handle
        old, new = {"host": "example.org"}, {"host": "other.example.org"}
        remotes.add_remote(raw, b"origin", b"ssh", old)
        for kind in ("heads", "tags"):
            self.advance(kind, "same", self.root)
        self.advance("tags", "keep", self.root, remote="origin2")
        expected = [(b"same", self.root.id)]
        for kwargs in ({}, {"expected_tracking": expected}, {"expected_tracking_tags": expected},
                       {"expected_tracking": expected, "expected_tracking_tags": [(b"same", b"z" * 16)]}):
            with self.assertRaises(core.Error):
                remotes.remove_remote(raw, b"origin", b"ssh", old, **kwargs)
            self.assertEqual(remotes.get_remote(raw, b"origin"), (b"ssh", old))
            self.assertEqual(self.repo.refs.remotes["origin"].heads["same"].id, self.root.id)
            self.assertEqual(self.repo.refs.remotes["origin"].tags["same"].id, self.root.id)
        remotes.retarget_remote(raw, b"origin", b"ssh", old, b"ssh", new,
                                expected_tracking=expected, expected_tracking_tags=expected)
        self.assertEqual(remotes.get_remote(raw, b"origin"), (b"ssh", new))
        self.assertEqual(list(self.repo.refs.remotes), ["origin2"])
        self.assertEqual(self.repo.refs.remotes["origin2"].tags["keep"].id, self.root.id)
        remotes.remove_remote(raw, b"origin", b"ssh", new)
        self.assertEqual(list(remotes.list_remotes(raw)), [])

    def test_orphan_tag_namespace_blocks_remote_add_and_bad_lists_do_not_mutate(self):
        raw = self.repo._handle
        self.advance("tags", "only", self.root)
        old = {"host": "example.org"}
        with self.assertRaises(core.Error) as occupied:
            remotes.add_remote(raw, b"origin", b"ssh", old)
        self.assertEqual(occupied.exception.args[0], "invalid_state")
        del self.repo.refs.remotes["origin"].tags["only"]
        remotes.add_remote(raw, b"origin", b"ssh", old)
        for rows in ([(b"x", b"z" * 15)], [(b"x", self.root.id), (b"x", self.root.id)],
                     [(b"bad/name", self.root.id)], [b"x"], None):
            with self.assertRaises(SyncError) as error:
                remotes.remove_remote(raw, b"origin", b"ssh", old, expected_tracking_tags=rows)
            self.assertEqual(getattr(error.exception, "status", ""), "invalid_argument")
            self.assertEqual(remotes.get_remote(raw, b"origin"), (b"ssh", old))


if __name__ == "__main__":
    unittest.main()

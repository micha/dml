"""Spike 2 M1: local tag mappings, explicit origins and native lifetime."""

from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


class PorcelainTagsTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.main = self.repo.refs.heads["main"]
        self.root = self.main.commit

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def publish(self, name="answer", value=42):
        with self.main.dag(name) as dag:
            dag.commit(value)
        return self.main.commit

    def test_mapping_namespace_order_create_only_and_defaults(self):
        tags = self.repo.refs.tags
        self.assertEqual(list(tags), [])
        tags["zeta"] = self.main
        tags["main"] = self.root
        self.assertEqual(list(tags), ["main", "zeta"])
        self.assertEqual(list(tags.keys()), ["main", "zeta"])
        self.assertEqual([name for name, _ in tags.items()], ["main", "zeta"])
        self.assertEqual(len(list(tags.values())), 2)
        self.assertEqual(len(tags), 2)
        self.assertIn("main", tags)
        self.assertNotIn("missing", tags)
        self.assertIsNone(tags.get("missing"))
        self.assertEqual(tags.get("missing", 5), 5)
        self.assertEqual(list(self.repo.refs.heads), ["main"])
        for source in (self.main, self.root):
            with self.assertRaises(dml.InvalidStateError):
                tags["main"] = source
        self.assertEqual(tags.pop("missing", "fallback"), "fallback")
        with self.assertRaises(dml.NotFoundError):
            tags.pop("missing")
        with self.assertRaises(dml.NotFoundError):
            del tags["missing"]
        with self.assertRaises(TypeError):
            tags.pop("main", 1, 2)
        del tags["main"]
        self.assertEqual(list(tags), ["zeta"])
        self.assertEqual(self.repo.refs.heads["main"].id, self.root.id)

    def test_snapshot_origin_is_explicit_and_not_commit_identity(self):
        tags = self.repo.refs.tags
        self.publish()
        tags["v0"] = self.main
        tags["alias"] = self.main.commit
        first, alias = tags["v0"], tags["alias"]
        self.assertIsInstance(first, dml.Commit)
        self.assertEqual((first.tag_name, alias.tag_name), ("v0", "alias"))
        self.assertEqual(first, alias)
        self.assertEqual(len({first, alias, self.main.commit}), 1)
        self.assertIsNone(self.main.commit.tag_name)
        self.assertIsNone(dml.Commit(self.repo, first.id).tag_name)
        self.assertEqual(first.parents, (self.root,))
        self.assertIsNone(first.parents[0].tag_name)
        self.assertFalse(hasattr(first, "dag"))
        self.assertFalse(hasattr(first, "merge"))
        self.assertFalse(hasattr(first, "delete"))
        with self.assertRaises(AttributeError):
            first.tag_name = "alias"
        with self.assertRaises(AttributeError):
            first.id = self.root.id
        self.publish("later", 43)
        self.assertEqual(list(first), ["answer"])
        self.assertEqual(first["answer"].value, 42)
        popped = tags.pop("v0")
        self.assertEqual((popped.id, popped.tag_name), (first.id, "v0"))
        # An origin records the observation; it is not a live tag capability.
        tags["v0"] = self.main
        self.assertNotEqual(tags["v0"].id, first.id)
        self.assertEqual(first.tag_name, "v0")
        self.assertEqual(popped["answer"].value, 42)

    def test_tag_adoption_does_not_leak_origin_to_heads_or_parents(self):
        self.repo.refs.heads["dest"] = self.root
        tip = self.publish()
        self.repo.refs.tags["v0"] = tip
        tagged = self.repo.refs.tags["v0"]
        self.repo.refs.heads["fork"] = tagged
        self.assertIsNone(self.repo.refs.heads["fork"].commit.tag_name)
        dest = self.repo.refs.heads["dest"]
        merged = dest.merge(tagged, ff_only=True)
        self.assertEqual(merged.id, tagged.id)
        self.assertIsNone(merged.tag_name)
        self.assertIsNone(dest.commit.tag_name)
        self.assertEqual(tagged.tag_name, "v0")

    def test_names_targets_missing_native_errors_and_rollback(self):
        tags = self.repo.refs.tags
        for name in ("", "bad/name", "é", "-bad", "x" * 129, 1, b"v0"):
            for action in (lambda: tags[name], lambda: tags.__setitem__(name, self.main),
                           lambda: tags.pop(name, None)):
                with self.assertRaises(dml.InvalidArgumentError):
                    action()
        for target in (1, self.main.id, object(), None):
            with self.assertRaises(dml.InvalidArgumentError):
                tags["bad"] = target
        with dml.open(Path(self.temp.name) / "other", create=True) as other:
            with self.assertRaises(dml.InvalidArgumentError):
                tags["foreign"] = other.refs.heads["main"]
        with self.assertRaises(dml.NotFoundError) as missing:
            tags["bad"] = dml.Commit(self.repo, b"z" * 16)
        self.assertEqual(missing.exception.status, "not_found")
        self.assertIsInstance(missing.exception.native_code, int)
        self.assertTrue(missing.exception.detail)
        self.assertEqual(list(tags), [])
        tags["good"] = self.main
        with patch.object(core, "txn_tag_delete_expected", side_effect=core.Error(
                "invalid_state", 0, "tag changed")):
            with self.assertRaises(dml.InvalidStateError) as conflict:
                tags.pop("good")
        self.assertEqual(conflict.exception.detail, "tag changed")
        self.assertEqual(tags["good"].id, self.main.id)
        # Mapping defaults follow native not_found, not raw-row existence. The
        # real damaged-root/target checks are in native-local-tags, not this mock.
        with patch.object(core, "txn_tag_get", side_effect=core.Error(
                "not_found", 0, "immutable object was not found")):
            self.assertEqual(tags.get("good", "fallback"), "fallback")
            self.assertNotIn("good", tags)
            self.assertEqual(tags.pop("good", "fallback"), "fallback")
        self.assertEqual(tags["good"].id, self.main.id)
        with patch.object(core, "txn_tag_get", side_effect=core.Error(
                "invalid_header", 0, "damaged target")):
            with self.assertRaises(dml.IntegrityError):
                tags.pop("good", "fallback")
        self.assertEqual(tags["good"].id, self.main.id)

    def test_pop_reads_and_deletes_in_one_write_transaction(self):
        self.repo.refs.tags["v0"] = self.main
        calls = []
        get, delete = core.txn_tag_get, core.txn_tag_delete_expected
        def observed_get(tx, name):
            calls.append(("get", tx, name))
            return get(tx, name)
        def observed_delete(tx, name, expected):
            calls.append(("delete", tx, name, expected))
            return delete(tx, name, expected)
        with patch.object(core, "txn_tag_get", observed_get), patch.object(
                core, "txn_tag_delete_expected", observed_delete):
            removed = self.repo.refs.tags.pop("v0")
        self.assertEqual([call[0] for call in calls], ["get", "delete"])
        self.assertIs(calls[0][1], calls[1][1])
        self.assertEqual(calls[1][2:], (b"v0", self.main.id))
        self.assertEqual((removed.id, removed.tag_name), (self.main.id, "v0"))

    def test_tag_only_retention_full_history_and_release(self):
        first = self.publish()
        tip = self.publish("second", [1, 2, 3])
        self.repo.refs.tags["only"] = self.main
        tagged = self.repo.refs.tags["only"]
        # Discard superseded write-through WIP wrappers before isolating the tag.
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        del self.repo.refs.heads["main"]
        with self.repo._transaction(write=True) as tx:
            self.assertEqual(core.txn_collect_garbage(tx), 0)
        self.assertEqual(tagged["answer"].value, 42)
        self.assertEqual(tagged["second"].value, [1, 2, 3])
        self.assertEqual(tagged.parents, (first,))
        self.assertEqual(tagged.parents[0].parents, (self.root,))
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
            self.assertEqual(report["refs"], 1)
            self.assertEqual(report["broken_refs"], 0)
            self.assertEqual(report["intact_unreachable_objects"], 0)
            stats = core.txn_stats(tx)
            self.assertEqual((stats["tags"], stats["heads"], stats["unknown_malformed"]), (1, 0, 0))
        removed = self.repo.refs.tags.pop("only")
        self.assertEqual(removed.id, tip.id)
        with self.repo._transaction(write=True) as tx:
            self.assertGreater(core.txn_collect_garbage(tx), 0)
        with self.assertRaises(dml.NotFoundError):
            list(tagged)
        self.assertEqual(tagged.tag_name, "only")

    def test_close_reopen_and_active_transaction_boundaries(self):
        self.repo.refs.tags["v0"] = self.publish()
        tagged = self.repo.refs.tags["v0"]
        tx = core.txn_begin(self.repo._handle, core.TXN_READ)
        try:
            with self.assertRaises(RuntimeError):
                self.repo.refs.tags["v0"]
        finally:
            core.txn_abort(tx)
        self.repo.close()
        for action in (lambda: len(self.repo.refs.tags), lambda: list(tagged),
                       lambda: self.repo.refs.tags.pop("missing", None)):
            with self.assertRaises(dml.InvalidStateError):
                action()
        self.assertEqual(tagged.tag_name, "v0")
        with dml.open(self.path) as reopened:
            self.assertEqual(reopened.refs.tags["v0"].id, tagged.id)
            self.assertEqual(reopened.refs.tags["v0"].tag_name, "v0")


if __name__ == "__main__":
    unittest.main()

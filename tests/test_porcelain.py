"""Local porcelain lifecycle, guarded publication and iterative history merge."""

from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core
from daggerml import _porcelain as impl
from daggerml._porcelain_errors import translate


def put(head, name, value):
    with head.dag(name) as dag:
        return dag.commit(value)


class PorcelainTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.main = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def fork(self, name="other", source=None):
        self.repo.refs.heads[name] = self.main if source is None else source
        return self.repo.refs.heads[name]

    def test_initial_root_and_reopen(self):
        root = self.main.commit
        self.assertEqual(list(self.repo.refs.heads), ["main"])
        self.assertEqual(list(root), [])
        self.assertEqual(root.parents, ())
        self.assertIsInstance(root.id, bytes)
        self.assertEqual(len(root.id), 16)
        self.assertFalse(hasattr(root, "dag"))
        self.main.delete()
        self.repo.close()
        with dml.open(self.path, create=True) as reopened:
            self.assertEqual(list(reopened.refs.heads), [])
        with dml.open(Path(self.temp.name) / "bare", create=True, default_branch=None) as bare:
            self.assertEqual(list(bare.refs.heads), [])
        with self.assertRaises(dml.DmlError):
            dml.open(Path(self.temp.name) / "missing")

    def test_empty_existing_directory_and_custom_branch(self):
        path = Path(self.temp.name) / "empty"
        path.mkdir()
        with dml.open(path, create=True, default_branch="trunk") as repo:
            self.assertEqual(list(repo.refs.heads), ["trunk"])
            self.assertEqual(repo.refs.heads["trunk"].id, self.main.id)
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            len(self.repo.refs.heads)
        self.repo.close()

    def test_heads_mapping_create_delete_pop(self):
        other = self.fork()
        self.assertEqual(other.commit, self.main.commit)
        self.assertEqual(list(self.repo.refs.heads.keys()), ["main", "other"])
        self.assertEqual(len(list(self.repo.refs.heads.values())), 2)
        self.assertEqual([name for name, _ in self.repo.refs.heads.items()], ["main", "other"])
        self.assertIn("main", self.repo.refs.heads)
        self.assertNotIn("absent", self.repo.refs.heads)
        self.assertIsNone(self.repo.refs.heads.get("absent"))
        with self.assertRaises(dml.InvalidStateError):
            self.repo.refs.heads["other"] = self.main
        put(other, "x", 1)
        self.repo.refs.heads["old"] = other.parents[0]
        self.assertEqual(self.repo.refs.heads["old"].id, self.main.id)
        self.assertEqual(self.repo.refs.heads.pop("other"), other.commit)
        self.assertEqual(self.repo.refs.heads.pop("absent", "fallback"), "fallback")
        with self.assertRaises(KeyError):
            self.repo.refs.heads.pop("absent")
        del self.repo.refs.heads["old"]
        self.assertEqual(len(self.repo.refs.heads), 1)
        with self.assertRaises(TypeError):
            self.repo.refs.heads.pop("main", None, None)

    def test_ref_guard_and_foreign_repository(self):
        stale = self.repo.refs.heads["main"]
        put(self.main, "x", 1)
        with self.assertRaises(dml.ConflictError):
            stale.delete()
        with self.assertRaises(dml.ConflictError):
            put(stale, "bad", 2)
        with self.assertRaises(dml.ConflictError):
            stale.merge(self.main)
        # Even a logically equal/no-op merge must validate the stale ref.
        with self.assertRaises(dml.ConflictError):
            stale.merge(stale.commit)
        self.assertEqual(list(self.repo.refs.heads["main"]), ["x"])
        self.main.delete()
        with self.assertRaises(dml.ConflictError):
            put(self.main, "bad", 1)
        with dml.open(Path(self.temp.name) / "foreign", create=True) as foreign:
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads["foreign"] = foreign.refs.heads["main"]
            with self.assertRaises(dml.InvalidArgumentError):
                self.main.merge(foreign.refs.heads["main"])

    def test_preservation_immutable_snapshots_and_delete(self):
        first = put(self.main, "first", 1)
        second = put(self.main, "second", 2)
        self.assertEqual(second.parents, (first,))
        self.assertEqual(list(first), ["first"])
        self.assertEqual(list(self.main), ["first", "second"])
        del self.main["first"]
        self.assertEqual(self.main.parents, (second,))
        self.assertEqual(list(self.main), ["second"])
        with self.assertRaises(KeyError):
            del self.main["missing"]
        self.assertEqual(len(self.main), 1)
        with self.assertRaises(KeyError):
            first["missing"]

    def test_abort_and_stale_publication_roll_back(self):
        with self.main.dag("aborted") as dag:
            dag["a"] = 42
            # No writer held: reading refs while the scope is active works.
            self.assertEqual(self.repo.refs.heads["main"].id, self.main.id)
        self.assertEqual(list(self.main), [])
        with self.assertRaises(dml.InvalidStateError):
            dag.put(1)
        stale = self.repo.refs.heads["main"]
        put(self.main, "new", 1)
        with self.repo._transaction() as tx:
            before = core.txn_stats(tx)
        with self.assertRaises(dml.ConflictError):
            put(stale, "unpublished", list(range(50)))
        with self.repo._transaction() as tx:
            after = core.txn_stats(tx)
        for key in ("datums", "nodes", "dags", "trees", "commits", "heads"):
            self.assertEqual(before[key], after[key], key)

    def test_fast_forward_and_ancestor_noop(self):
        other = self.fork()
        root = self.main.commit
        tip = put(other, "x", 1)
        self.assertEqual(self.main.merge(other), tip)
        self.assertEqual(self.main.id, tip.id)
        self.assertEqual(self.main.merge(root), tip)
        self.assertEqual(self.main.merge(other), tip)
        self.assertEqual(self.main.parents, (root,))

    def test_clean_three_way_merge(self):
        put(self.main, "delete", 1)
        put(self.main, "update", 1)
        put(self.main, "same", 1)
        other = self.fork()
        base = self.main.commit
        del self.main["delete"]
        put(self.main, "update", 2)
        put(self.main, "same", 3)
        ours = put(self.main, "ours", 10)
        put(other, "same", 3)
        theirs = put(other, "theirs", 20)
        with self.assertRaises(dml.MergeConflictError):
            self.main.merge(other, ff_only=True)
        merged = self.main.merge(other)
        self.assertEqual(merged.parents, (ours, theirs))
        self.assertEqual(list(merged), ["ours", "same", "theirs", "update"])
        self.assertEqual([merged[n].value for n in merged], [10, 3, 20, 2])
        self.assertNotEqual(base.id, merged.id)

    def test_conflicting_update_and_delete(self):
        put(self.main, "x", 0)
        other = self.fork()
        put(self.main, "x", 1)
        put(other, "x", 2)
        tip = self.main.id
        with self.assertRaises(dml.MergeConflictError):
            self.main.merge(other)
        self.assertEqual(self.main.id, tip)
        del other["x"]
        with self.assertRaises(dml.MergeConflictError):
            self.main.merge(other)

    def test_identical_both_side_delete(self):
        put(self.main, "x", 0)
        other = self.fork()
        del self.main["x"]
        put(other, "other", 1)
        del other["x"]
        self.main.merge(other)
        self.assertEqual(list(self.main), ["other"])

    def test_unrelated_and_criss_cross_fail_closed(self):
        with self.repo._transaction(write=True) as tx:
            empty = impl._put(tx, core.REC_TREE)
            # Different empty-history root using a nonempty snapshot.
            tree = impl._write_tree(tx, {})
            root = impl._put(tx, core.REC_COMMIT, tree)
            # C0 already universal: author an unrelated root with a populated tree.
        put(self.main, "x", 1)
        with self.repo._transaction(write=True) as tx:
            snapshot = impl._write_tree(tx, self.main.commit._tree(tx))
            unrelated = impl._put(tx, core.REC_COMMIT, snapshot)
        with self.assertRaises(dml.MergeConflictError):
            self.main.merge(dml.Commit(self.repo, unrelated))
        with self.repo._transaction(write=True) as tx:
            a = impl._put(tx, core.REC_COMMIT, empty, root)
            b = impl._put(tx, core.REC_COMMIT, snapshot, root)
            ab = impl._put(tx, core.REC_COMMIT, empty, a, b)
            ba = impl._put(tx, core.REC_COMMIT, snapshot, b, a)
            core.txn_ref_update(tx, b"main", ab)
        current = self.repo.refs.heads["main"]
        with self.assertRaises(dml.MergeConflictError):
            current.merge(dml.Commit(self.repo, ba))

    def test_iterative_deep_history_and_bound(self):
        root = self.main.commit
        with self.repo._transaction(write=True) as tx:
            tree = impl._put(tx, core.REC_TREE)
            tip = root.id
            for _ in range(1300):
                tip = impl._put(tx, core.REC_COMMIT, tree, tip)
            core.txn_ref_create(tx, b"deep", tip)
        self.main.merge(self.repo.refs.heads["deep"])
        self.assertEqual(self.main.id, tip)
        with patch.object(impl, "_MAX_COMMITS", 10):
            with self.assertRaises(dml.IntegrityError):
                self.main.merge(root)

    def test_graph_cycle_detection_unit(self):
        # Valid content-addressed writes cannot construct a cycle. Exercise the
        # corruption guard independently of native codec/storage validation.
        a, b = b"a" * 16, b"b" * 16
        with patch.object(core, "txn_get_object", side_effect=lambda tx, kind, id: id), \
             patch.object(core, "object_decode", side_effect=lambda id: (id, None, 1)), \
             patch.object(core, "object_view_parent", side_effect=lambda id, i: b if id == a else a):
            with self.assertRaises(dml.IntegrityError):
                impl._commit_graph(None, (a,))

    def test_names_and_error_diagnostics(self):
        for name in ("", "bad/name", "é", "-bad", "x" * 129, 1):
            with self.assertRaises(dml.InvalidArgumentError):
                self.main.dag(name)
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads[name]
        error = translate(core.Error("map_full", 12, "full"))
        self.assertIsInstance(error, dml.MapFullError)
        self.assertEqual((error.status, error.native_code, error.detail), ("map_full", 12, "full"))
        with self.assertRaises(dml.NotFoundError) as raised:
            self.repo.refs.heads["missing"]
        self.assertEqual(raised.exception.status, "not_found")
        self.assertIsInstance(raised.exception.native_code, int)
        with self.assertRaises(dml.InvalidArgumentError):
            self.main.merge(self.main, ff_only=1)


if __name__ == "__main__":
    unittest.main()

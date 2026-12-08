"""M1 local repository lifecycle, refs and immutable read-only snapshots."""

from pathlib import Path
import tempfile
import unittest

import daggerml as dml
from daggerml import core
from daggerml._porcelain_errors import translate


def native_snapshot(repo, branch, name, value):
    """Author a fixture through native plumbing, not a porcelain authoring API."""
    with repo._transaction(write=True) as tx:
        parent = core.txn_ref_get(tx, branch.encode("ascii"))
        _, tree, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, parent))
        view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_TREE, tree))
        entries = {key: dag for dag, key in (core.object_view_entry(view, i) for i in range(count))}
        datum = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, value))
        node = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, datum))
        dag = core.txn_put_object(tx, core.REC_DAG,
                                  core.object_encode(core.REC_DAG, node, b"binding", node))
        entries[name.encode("ascii")] = dag
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(
            core.REC_TREE, *(part for pair in entries.items() for part in pair)))
        commit = core.txn_put_object(tx, core.REC_COMMIT,
                                     core.object_encode(core.REC_COMMIT, tree, parent))
        core.txn_ref_update(tx, branch.encode("ascii"), commit)
    return commit


class PorcelainFoundationsTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.main = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def test_initial_root_and_reopen_without_resurrection(self):
        root = self.main.commit
        self.assertEqual(list(self.repo.refs.heads), ["main"])
        self.assertEqual(list(root), [])
        self.assertEqual(root.parents, ())
        self.assertIsInstance(root.id, bytes)
        self.assertEqual(len(root.id), 16)
        self.main.delete()
        self.repo.close()
        with dml.open(self.path, create=True) as reopened:
            self.assertEqual(list(reopened.refs.heads), [])
        with self.assertRaises(dml.DmlError):
            dml.open(Path(self.temp.name) / "missing")

    def test_empty_directory_custom_branch_and_universal_root(self):
        path = Path(self.temp.name) / "empty"
        path.mkdir()
        with dml.open(path, create=True, default_branch="trunk") as repo:
            self.assertEqual(list(repo.refs.heads), ["trunk"])
            self.assertEqual(repo.refs.heads["trunk"].id, self.main.id)
        with dml.open(Path(self.temp.name) / "bare", create=True, default_branch=None) as bare:
            self.assertEqual(list(bare.refs.heads), [])
            with bare._transaction() as tx:
                self.assertEqual(core.txn_stats(tx)["commits"], 0)

    def test_existing_native_refless_repository_stays_refless(self):
        path = Path(self.temp.name) / "native"
        handle = core.repo_open(path, True)
        core.repo_close(handle)
        with dml.open(path, create=True) as repo:
            self.assertEqual(list(repo.refs.heads), [])
        # Creating a ref-less repository without a default never bootstraps later.
        path = Path(self.temp.name) / "no-default"
        dml.open(path, create=True, default_branch=None).close()
        with dml.open(path, create=True) as repo:
            self.assertEqual(list(repo.refs.heads), [])

    def test_context_close_lifetime_and_idempotence(self):
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            len(self.repo.refs.heads)
        self.repo.close()
        with dml.open(self.path) as repo:
            head = repo.refs.heads["main"]
            self.assertEqual(head.id, self.main.id)
        with self.assertRaises(dml.InvalidStateError):
            list(head)
        with self.assertRaises(dml.InvalidStateError):
            repo.__enter__()

    def test_heads_mapping_create_delete_and_pop(self):
        self.repo.refs.heads["other"] = self.main
        other = self.repo.refs.heads["other"]
        self.assertEqual(other.commit, self.main.commit)
        self.assertEqual(list(self.repo.refs.heads.keys()), ["main", "other"])
        self.assertEqual(len(list(self.repo.refs.heads.values())), 2)
        self.assertEqual([name for name, _ in self.repo.refs.heads.items()], ["main", "other"])
        self.assertIn("main", self.repo.refs.heads)
        self.assertNotIn("absent", self.repo.refs.heads)
        self.assertIsNone(self.repo.refs.heads.get("absent"))
        with self.assertRaises(dml.InvalidStateError):
            self.repo.refs.heads["other"] = self.main
        native_snapshot(self.repo, "other", "x", 1)
        other = self.repo.refs.heads["other"]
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

    def test_pinned_head_delete_cas_and_missing_branch(self):
        stale = self.main
        tip = native_snapshot(self.repo, "main", "x", 1)
        with self.assertRaises(dml.ConflictError):
            stale.delete()
        current = self.repo.refs.heads["main"]
        self.assertEqual(current.id, tip)
        self.assertEqual(list(stale), [])
        self.assertEqual(list(current), ["x"])
        current.delete()
        with self.assertRaises(dml.ConflictError):
            current.delete()
        self.assertEqual(len(self.repo.refs.heads), 0)

    def test_snapshot_mapping_parents_identity_and_no_mutation_api(self):
        root = self.main.commit
        first_id = native_snapshot(self.repo, "main", "first", 1)
        first = self.repo.refs.heads["main"].commit
        second_id = native_snapshot(self.repo, "main", "second", 2)
        current = self.repo.refs.heads["main"]
        self.assertEqual(first.id, first_id)
        self.assertEqual(current.id, second_id)
        self.assertEqual(first.parents, (root,))
        self.assertEqual(current.parents, (first,))
        self.assertEqual(list(first), ["first"])
        self.assertEqual(list(current), ["first", "second"])
        self.assertEqual(current["second"].value, 2)
        self.assertEqual(current["second"].dag["binding"].value, 2)
        self.assertEqual(len(first), 1)
        self.assertEqual(len({first, current.parents[0]}), 1)
        # Native histories can have any ordered parent list; reading one does
        # not turn immutable Commit snapshots into authoring targets.
        with self.repo._transaction(write=True) as tx:
            _, tree_id, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, second_id))
            native_id = core.txn_put_object(tx, core.REC_COMMIT,
                core.object_encode(core.REC_COMMIT, tree_id, second_id, first_id))
        self.assertEqual(dml.Commit(self.repo, native_id).parents, (current.commit, first))
        with self.assertRaises(dml.NotFoundError):
            first["missing"]
        for snapshot in (root, first):
            self.assertFalse(hasattr(snapshot, "dag"))
        for snapshot in (root, first):
            self.assertFalse(hasattr(snapshot, "merge"))
        self.assertTrue(callable(current.dag))
        self.assertTrue(callable(current.merge))
        with self.assertRaises(TypeError):
            del first["first"]
        with self.assertRaises(AttributeError):
            first.id = root.id
        self.assertTrue(issubclass(dml.MergeConflictError, dml.ConflictError))

    def test_foreign_repository_and_invalid_ref_targets(self):
        with dml.open(Path(self.temp.name) / "foreign", create=True) as foreign:
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads["foreign"] = foreign.refs.heads["main"]
        for target in (1, self.main.id, object()):
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads["bad"] = target
        with self.assertRaises(dml.NotFoundError):
            self.repo.refs.heads["missing-target"] = dml.Commit(self.repo, b"z" * 16)
        self.assertEqual(list(self.repo.refs.heads), ["main"])

    def test_names_argument_guards_and_error_diagnostics(self):
        for name in ("", "bad/name", "é", "-bad", "x" * 129, 1):
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads[name]
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.refs.heads[name] = self.main
            with self.assertRaises(dml.InvalidArgumentError):
                self.main[name]
        for options in ({"create": 1}, {"map_size": True}, {"map_size": -1},
                        {"default_branch": "bad/name"}):
            with self.assertRaises(dml.InvalidArgumentError):
                dml.open(Path(self.temp.name) / "invalid", **options)
        with self.assertRaises(dml.NotFoundError) as raised:
            self.repo.refs.heads["missing"]
        self.assertEqual(raised.exception.status, "not_found")
        self.assertIsInstance(raised.exception.native_code, int)
        self.assertTrue(raised.exception.detail)
        for status, cls in (("map_full", dml.MapFullError), ("storage_error", dml.StorageError),
                            ("invalid_header", dml.IntegrityError),
                            ("invalid_payload", dml.InvalidArgumentError),
                            ("out_of_memory", dml.DmlError)):
            error = translate(core.Error(status, 12, "native detail"))
            self.assertIsInstance(error, cls)
            self.assertEqual((error.status, error.native_code, error.detail),
                             (status, 12, "native detail"))


if __name__ == "__main__":
    unittest.main()

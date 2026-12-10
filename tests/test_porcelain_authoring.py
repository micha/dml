"""M2 short-transaction DAG authoring and exact direct-Node preservation."""

from pathlib import Path
import tempfile
import unittest

import daggerml as dml
from daggerml import core, builtin, calls, remotes, cli


def stats(repo):
    with repo._transaction() as tx:
        return core.txn_stats(tx)


def native_dag(repo, node):
    with repo._transaction() as tx:
        view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, node.dag._id))
        bindings = {name.decode(): identifier for identifier, name in
                    (core.object_view_binding(view, i) for i in range(count))}
    return root, bindings


class AuthoringTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def test_bindings_reassignment_alias_and_anonymous_reachability(self):
        parent = self.head.commit
        before = stats(self.repo)
        with self.head.dag("greeting") as dag:
            original = dag.put("first")
            dag["z"] = original
            dag["a"] = original
            self.assertIs(dag["z"], original)
            dag["z"] = "replacement"
            unused = dag.put("unreachable")
            self.assertEqual(original.value, "first")
            self.assertIsNone(original.dag)
            self.assertEqual(list(dag), ["a", "z"])
            self.assertEqual(stats(self.repo), before)
            # Explicit native transactions remain available inside user Python.
            with self.repo._transaction(write=True):
                pass
            result = dag.commit(original)
            self.assertEqual(result, self.head.commit)
            for operation in (lambda: dag.put(1), lambda: dag.commit(1), lambda: len(dag)):
                with self.assertRaises(dml.InvalidStateError):
                    operation()
        self.assertEqual(result.parents, (parent,))
        self.assertEqual(original.value, "first")  # Promoted only after commit.
        self.assertEqual(self.head["greeting"].value, "first")
        self.assertEqual(self.head["greeting"].dag["z"].value, "replacement")
        root, bindings = native_dag(self.repo, self.head["greeting"])
        self.assertEqual(root, bindings["a"])
        self.assertEqual(root, original._id)
        with self.assertRaises(dml.InvalidStateError):
            _ = unused.value
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx, True)
            self.assertEqual(report[1], [])  # Anonymous unused literal never written.

    def test_abort_exception_and_single_use_context(self):
        before = stats(self.repo)
        parent = self.head.id
        builder = self.head.dag("aborted")
        with self.assertRaises(dml.InvalidStateError):
            builder.put(1)
        with builder as dag:
            node = dag.put([1, 2])
            dag["a"] = node
        self.assertEqual(self.head.id, parent)
        self.assertEqual(stats(self.repo), before)
        with self.assertRaises(dml.InvalidStateError):
            builder.__enter__()
        with self.assertRaises(dml.InvalidStateError):
            _ = node.value
        with self.assertRaisesRegex(RuntimeError, "user failure"):
            with self.head.dag("error") as dag:
                dag["a"] = 2
                raise RuntimeError("user failure")
        self.assertEqual(stats(self.repo), before)

    def test_tree_preservation_replacement_and_entry_delete(self):
        with self.head.dag("one") as dag:
            dag.commit(1)
        first = self.head.commit
        with self.head.dag("two") as dag:
            dag.commit(2)
        second = self.head.commit
        with self.head.dag("one") as dag:
            dag.commit(3)
        self.assertEqual(list(self.head), ["one", "two"])
        self.assertEqual(self.head["two"].value, 2)
        self.assertEqual(self.head.parents, (second,))
        self.assertEqual(first["one"].value, 1)
        previous = self.head.commit
        del self.head["one"]
        self.assertEqual(self.head.parents, (previous,))
        self.assertEqual(list(self.head), ["two"])
        before = stats(self.repo)
        with self.assertRaises(dml.NotFoundError):
            del self.head["missing"]
        self.assertEqual(stats(self.repo), before)

    def test_stale_publish_and_delete_are_atomic(self):
        stale = self.repo.refs.heads["main"]
        with stale.dag("stale") as dag:
            staged = dag.put("never written")
            with self.head.dag("winner") as winner:
                winner.commit("published")
            before = stats(self.repo)
            with self.assertRaises(dml.ConflictError):
                dag.commit(staged)
            self.assertEqual(stats(self.repo), before)
        self.assertNotEqual(stale.id, self.head.id)
        with self.assertRaises(dml.ConflictError):
            del stale["winner"]
        self.assertEqual(stats(self.repo), before)
        self.assertEqual(list(self.repo.refs.heads["main"]), ["winner"])

    def test_same_head_interleaving_keeps_builder_parent_pinned(self):
        with self.head.dag("outer") as outer:
            outer["a"] = 1
            with self.head.dag("inner") as inner:
                inner.commit(2)
            winner = self.head.commit
            before = stats(self.repo)
            with self.assertRaises(dml.ConflictError):
                outer.commit(3)
            self.assertEqual(self.head.commit, winner)
            self.assertEqual(stats(self.repo), before)

    def test_deleted_branch_conflicts(self):
        with self.head.dag("new") as dag:
            del self.repo.refs.heads["main"]
            before = stats(self.repo)
            with self.assertRaises(dml.ConflictError):
                dag.commit(1)
            self.assertEqual(stats(self.repo), before)

    def test_alias_keeps_literal_node_and_complete_subdag_identity(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("original") as dag:
            dag["hidden"] = "retained binding"
            dag.commit("root")
        whole = source["original"]
        literal = whole.dag["hidden"]
        with self.head.dag("alias") as dag:
            dag["literal"] = literal
            dag["whole"] = whole
            self.assertIs(dag["literal"], literal)
            self.assertIs(dag.put(whole), whole)
            dag.commit(whole)
        root, bindings = native_dag(self.repo, self.head["alias"])
        self.assertEqual(bindings["literal"], literal._id)
        self.assertEqual(root, bindings["whole"])
        with self.repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, whole.dag._id)
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(self.head["alias"].value, "root")
        self.assertEqual(self.head["alias"].dag["whole"].dag["hidden"].value, "retained binding")
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
            self.assertEqual(report["broken_reachable_edges"], 0)

    def test_failed_root_rejects_atomically_but_binding_and_error_data_succeed(self):
        with self.repo._transaction(write=True) as tx:
            payload = core.txn_put_datum(tx, core.datum_encode(core.DATUM_STRING, b"native failure"))
            error_id = core.txn_put_datum(tx, core.datum_encode(core.DATUM_ERROR, payload))
            failed_id = core.txn_put_object(tx, core.REC_NODE,
                                           core.object_encode(core.REC_NODE, core.NODE_ERROR, error_id))
        failed = dml.Node(self.repo, failed_id)
        old = self.head.commit
        before = stats(self.repo)
        with self.head.dag("recovery") as dag:
            dag["failed"] = failed
            self.assertIs(dag.put(failed), failed)
            dag["completed"] = "staged"
            with self.assertRaises(dml.DagExecutionError) as raised:
                dag.commit(failed)
            self.assertEqual(raised.exception.error.payload, "native failure")
            self.assertEqual(self.head.commit, old)
            self.assertEqual(stats(self.repo), before)
            self.assertEqual(dag["completed"].value, "staged")
            result = dag.commit(dml.Error("example.Result", "failure as data"))
        self.assertEqual(result["recovery"].value, dml.Error("example.Result", "failure as data"))
        self.assertIsNone(result["recovery"].error)
        self.assertEqual(result["recovery"].dag["failed"].error.payload, "native failure")
        # M3 does not add staging refs or terminal/lifecycle behavior from M4.
        self.assertFalse(hasattr(self.repo.refs, "index"))
        self.assertFalse(hasattr(dag, "fail"))
        self.assertFalse(hasattr(dag, "abort"))
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_index_list(tx), [])

    def test_foreign_inactive_and_other_active_builder_nodes_rejected(self):
        with self.head.dag("aborted") as abandoned:
            inactive = abandoned.put(1)
        with dml.open(Path(self.directory.name) / "foreign", create=True) as foreign:
            other = foreign.refs.heads["main"]
            with other.dag("x") as dag:
                dag.commit(1)
            with self.head.dag("local") as dag:
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(other["x"])
                with self.assertRaises(dml.InvalidStateError):
                    dag.put(inactive)
                active_node = dag.put(2)
                with self.head.dag("nested") as nested:
                    with self.assertRaises(dml.InvalidStateError):
                        nested.put(active_node)

    def test_missing_alias_rolls_back_prior_staged_writes_and_head(self):
        missing = dml.Node(self.repo, b"x" * 16)
        old = self.head.commit
        with self.head.dag("failure") as dag:
            root = dag.put([1, "staged"])
            dag["a"] = "written before failure"
            dag["z"] = missing
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                dag.commit(root)
            self.assertEqual(self.head.commit, old)
            self.assertEqual(stats(self.repo), before)
            self.assertIsNotNone(root._owner)  # Not promoted on transaction failure.
        with self.assertRaises(dml.InvalidStateError):
            _ = root.value

    def test_real_map_full_rolls_back_without_promoting_nodes(self):
        with dml.open(Path(self.directory.name) / "small", create=True, map_size=1 << 20) as repo:
            head = repo.refs.heads["main"]
            old = head.commit
            with head.dag("too-large") as dag:
                node = dag.put(b"x" * (2 << 20))
                before = stats(repo)
                with self.assertRaises(dml.MapFullError):
                    dag.commit(node)
                self.assertEqual(head.commit, old)
                self.assertEqual(stats(repo), before)
                self.assertIsNotNone(node._owner)
            with self.assertRaises(dml.InvalidStateError):
                _ = node.value

    def test_freeze_immediate_validation_and_mixed_node_staging(self):
        with self.head.dag("literal") as dag:
            value = {"a": [1]}
            node = dag.put(value)
            value["a"].append(2)
            self.assertEqual(node.value, {"a": [1]})
            fresh = node.value
            fresh["a"].append(3)
            self.assertEqual(node.value, {"a": [1]})
            for mixed in ([node], {"a": [node]}, dml.Set([node]), dml.Map([(node, 1)])):
                staged = dag.put(mixed)
                self.assertIsNotNone(staged._op)
            for name in ("", "bad/name", 1):
                with self.assertRaises(dml.InvalidArgumentError):
                    dag[name] = 1
            with self.assertRaises(dml.NotFoundError):
                dag["missing"]
            dag.commit(node)
        self.assertEqual(self.head["literal"].value, {"a": [1]})
        self.assertEqual([key.value for key in node], ["a"])
        self.assertEqual([(key.value, value.value) for key, value in node.items()], [("a", [1])])
        self.assertTrue(callable(self.head.merge))

    def test_closed_repository_guards_builder_and_staged_nodes(self):
        with self.head.dag("closed") as dag:
            node = dag.put(1)
            self.repo.close()
            for operation in (lambda: node.value, lambda: node.dag,
                              lambda: dag.put(1), lambda: dag.commit(1)):
                with self.assertRaises(dml.InvalidStateError):
                    operation()
        with self.assertRaises(dml.InvalidStateError):
            self.head.dag("closed")


if __name__ == "__main__":
    unittest.main()

"""Real-storage checks for the local porcelain's datum and DAG boundary."""

import math
from pathlib import Path
import tempfile
import unittest

import daggerml as dml
from daggerml import core


class PorcelainNodesTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def record(self, value, name="value"):
        with self.head.dag(name) as dag:
            dag.commit(value)
        return self.head[name]

    def test_acceptance_and_user_dag_boundary(self):
        self.repo.refs.heads["exp"] = self.head
        branch = self.repo.refs.heads["exp"]
        with branch.dag("greeting") as dag:
            dag["a"] = "hello"
            b = dag.put("world")
            dag["alias"] = b
            self.assertIs(dag["alias"], b)
            dag["c"] = [dag["a"], "dml", b]
            dag.commit([*dag["c"], "!"])
            with self.assertRaises(dml.InvalidStateError):
                dag.put(1)
            with self.assertRaises(dml.InvalidStateError):
                dag.commit(2)
        g = branch["greeting"]
        self.assertEqual(g.value, ["hello", "dml", "world", "!"])
        self.assertEqual(list(g.dag), ["a", "alias", "c"])
        self.assertEqual(g.dag["c"][0].value, "hello")
        self.assertIsNone(g.dag["c"].dag)
        self.assertIsNone(g.dag["a"].dag)
        with self.assertRaises(AttributeError):
            _ = g.dag.value
        with self.head.dag("loud") as dag:
            dag.commit([*g, "!!"])
        self.assertEqual(self.head["loud"].value, ["hello", "dml", "world", "!", "!!"])
        merged = self.head.merge(branch)
        self.assertEqual(len(merged.parents), 2)
        self.assertEqual(set(self.head), {"greeting", "loud"})

    def test_reassignment_abort_and_no_transaction_during_authoring(self):
        original = self.head.id
        with self.head.dag("aborted") as dag:
            abandoned = dag.put(1)
            # A real native read can begin: authoring holds no transaction.
            with self.repo._transaction() as tx:
                self.assertEqual(core.txn_ref_get(tx, b"main"), original)
        self.assertEqual(self.head.id, original)
        self.assertNotIn("aborted", self.head)
        with self.head.dag("retained") as dag:
            with self.assertRaises(dml.InvalidStateError):
                dag.commit(abandoned)
            dag["a"] = "old"
            prior = dag["a"]
            dag["a"] = "new"
            dag.commit([prior, dag["a"]])
        self.assertEqual(self.head["retained"].value, ["old", "new"])
        self.assertEqual(self.head["retained"].dag["a"].value, "new")
        self.record(10, "second")
        self.assertEqual(set(self.head), {"retained", "second"})

    def test_all_ten_kinds_and_fresh_values(self):
        uri = dml.Uri("HTTP://EXAMPLE.com/a/../b%7e")
        self.assertEqual(uri.text, "http://example.com/b~")
        self.assertNotEqual(uri, uri.text)
        with self.assertRaises(dml.InvalidArgumentError):
            dml.Set(1)
        with self.assertRaises(dml.InvalidArgumentError):
            dml.Map([1])
        values = [None, True, -(1 << 63), 1.25, b"\x00bytes", "e\u0301", uri,
                  (1, 2), frozenset({"a", "b"}), {"a": [1]}]
        expected = [None, True, -(1 << 63), 1.25, b"\x00bytes", "é", uri,
                    [1, 2], {"a", "b"}, {"a": [1]}]
        for index, (value, result) in enumerate(zip(values, expected)):
            with self.subTest(value=value):
                self.assertEqual(self.record(value, f"kind{index}").value, result)
        value = self.head["kind9"].value
        value["a"].append(2)
        self.assertEqual(self.head["kind9"].value, {"a": [1]})
        self.assertEqual(math.copysign(1, self.record(-0.0).value), 1)
        self.assertTrue(math.isnan(self.record(float("nan")).value))
        with self.head.dag("strict") as dag:
            for invalid in (1 << 63, -(1 << 63) - 1, object(), bytearray(b"x")):
                with self.subTest(invalid=invalid), self.assertRaises(dml.InvalidArgumentError):
                    dag.put(invalid)
            class IntSubclass(int):
                pass
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(IntSubclass(1))
            cyclic = []
            cyclic.append(cyclic)
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(cyclic)
            # bool remains BOOL, never implicitly coerced to I64.
            dag.commit(dml.Map([(True, "bool"), (1, "int")]))
        kinds = set()
        for key, _ in self.head["strict"].items():
            kinds.add(type(key.value))
        self.assertEqual(kinds, {bool, int})

    def test_duplicate_canonical_values_reject_immediately(self):
        with self.head.dag("duplicates") as dag:
            a = dag.put("é")
            b = dag.put("e\u0301")
            self.assertIsNot(a, b)
            self.assertNotEqual(a, "é")
            self.assertEqual(len({a, b}), 2)
            for value in (dml.Set([a, b]), dml.Map([(a, 1), (b, 2)]),
                          dml.Map([("é", 1), ("e\u0301", 2)]),
                          dml.Set([0.0, -0.0]), dml.Set([float("nan"), float("nan")])):
                with self.subTest(value=value), self.assertRaises(dml.InvalidArgumentError):
                    dag.put(value)
            dag.commit([a, b])
        committed = self.head["duplicates"]
        with self.head.dag("committed-duplicates") as dag:
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(dml.Set([committed[0], committed[1]]))

    def test_lossless_python_collisions_and_unhashable_collections(self):
        for value in (dml.Set([1, True, 1.0]), dml.Set([[1], {"x": 2}]),
                      dml.Map([(1, "int"), (True, "bool"), (1.0, "float")]),
                      dml.Map([([1], "list"), (dml.Set([2]), "set")])):
            with self.subTest(value=value):
                node = self.record(value)
                with self.assertRaises(ValueError):
                    _ = node.value
                if isinstance(value, dml.Set):
                    self.assertEqual(len(list(node)), len(value.items))
                    with self.head.dag("copy") as dag:
                        dag.commit(dml.Set(list(node)))
                    self.assertEqual(len(list(self.head["copy"])), len(value.items))
                else:
                    pairs = list(node.items())
                    self.assertEqual(len(pairs), len(value.pairs))
                    with self.head.dag("copy") as dag:
                        dag.commit(dml.Map(pairs))
                    self.assertEqual(len(list(self.head["copy"].items())), len(value.pairs))
        node = self.record(dml.Map([([1], "unhashable"), (True, "boolean"), (1, "integer")]))
        self.assertEqual(node[[1]].value, "unhashable")
        self.assertEqual(node[True].value, "boolean")
        self.assertEqual(node[1].value, "integer")

    def test_provenance_edges_gc_integrity_and_more_than_16_members(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("source") as dag:
            dag["named"] = "keep"
            dag.commit([dag["named"], *range(50)])
        source_node = source["source"]
        source_dag = source_node.dag._id
        with self.head.dag("copied") as dag:
            dag["original"] = source_node
            dag["fifty"] = [dag.put(i) for i in range(50)]
            dag.commit([*dag["fifty"], source_node[0]])
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
            for field in ("broken_refs", "invalid_entries", "invalid_objects",
                          "broken_reachable_edges", "broken_unreachable_edges"):
                self.assertEqual(report[field], 0, field)
            core.txn_get_object(tx, core.REC_DAG, source_dag)
        original = self.head["copied"].dag["original"]
        self.assertEqual(original.dag._id, source_dag)
        fifty = self.head["copied"].dag["fifty"]
        self.assertIsNone(fifty.dag)
        with self.repo._transaction() as tx:
            view, operation, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, fifty._id))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, operation))
            bindings = {name: identifier for identifier, name in
                        (core.object_view_binding(view, i) for i in range(count))}
            self.assertEqual(count, 52)
            self.assertEqual(bindings[b"value"], root)
            self.assertIn(b"item-49", bindings)
        self.assertEqual(self.head["copied"].value, [*range(50), "keep"])

    def test_exact_native_collection_and_projection_edges(self):
        with self.head.dag("edges") as dag:
            a = dag.put("a")
            dag["list"] = [a, "b"]
            dag["map"] = {a: 10}
            dag["picked"] = dag["list"][0]
            dag["found"] = dag["map"][a]
            dag.commit(dag["picked"])
        scope = self.head["edges"].dag
        nodes = {name: scope[name] for name in scope}
        with self.repo._transaction() as tx:
            for selected, container, selector, role, expected in (
                    ("picked", "list", b"index", b"dml-porcelain-list-get-v1", "a"),
                    ("found", "map", b"key", b"dml-porcelain-map-get-v1", 10)):
                view, operation, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE,
                                                                           nodes[selected]._id))
                self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
                view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, operation))
                bindings = {name: identifier for identifier, name in
                            (core.object_view_binding(view, i) for i in range(count))}
                self.assertEqual(set(bindings), {b"role", b"value", b"container", selector})
                self.assertEqual(bindings[b"container"], nodes[container]._id)
                self.assertEqual(bindings[b"value"], root)
                _, role_datum, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE,
                                                                         bindings[b"role"]))
                self.assertEqual(core.datum_decode(core.txn_get_datum(tx, role_datum))[0], role)
                if selector == b"key":
                    self.assertEqual(bindings[selector], a._id)
        self.assertEqual(nodes["picked"].value, "a")
        self.assertEqual(nodes["found"].value, 10)
        self.assertIsNone(nodes["picked"].dag)
        self.assertIsNone(nodes["found"].dag)

    def test_projection_alone_retains_source_dag_not_source_commit(self):
        self.repo.refs.heads["projection-source"] = self.head
        source = self.repo.refs.heads["projection-source"]
        with source.dag("unique-source") as dag:
            dag["binding"] = "unique-value"
            dag.commit([dag["binding"], "other"])
        original = source["unique-source"]
        source_dag = original.dag._id
        source_commit = source.id
        with self.head.dag("projection") as dag:
            dag.commit(original[0])  # No independent binding/link to the source.
        del self.repo.refs.heads["projection-source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        destination_dag = self.head["projection"].dag._id
        with self.repo._transaction() as tx:
            with self.assertRaises(core.Error) as missing:
                core.txn_get_object(tx, core.REC_COMMIT, source_commit)
            self.assertEqual(missing.exception.args[0], "not_found")
            core.txn_get_object(tx, core.REC_DAG, source_dag)
            _, root, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, destination_dag))
            _, operation, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            container = core.txn_lookup_node(tx, operation, b"container")
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, container))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, source_dag)
            report = core.txn_check_integrity(tx)
            self.assertEqual(report["broken_reachable_edges"], 0)
            self.assertEqual(report["invalid_objects"], 0)
        self.assertEqual(self.head["projection"].value, "unique-value")

    def test_committed_staged_node_reuse_and_gc_missing_target_rollback(self):
        with self.head.dag("first") as dag:
            reusable = dag.put([1, 2])
            unreachable = dag.put("unreachable-temporary")
            dag.commit(reusable)
        with self.head.dag("second") as dag:
            with self.assertRaises(dml.InvalidStateError):
                dag.put(unreachable)
            dag["alias"] = reusable
            self.assertIs(dag["alias"], reusable)
            dag.commit(reusable)
        self.assertEqual(self.head["second"].value, [1, 2])
        self.repo.refs.heads["orphan"] = self.head
        orphan = self.repo.refs.heads["orphan"]
        with orphan.dag("gone") as dag:
            dag.commit("orphaned")
        missing = orphan["gone"]
        self.assertEqual(missing.value, "orphaned")  # Populate the read cache.
        del self.repo.refs.heads["orphan"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        with self.repo._transaction() as tx:
            before = core.txn_stats(tx)
        tip = self.head.id
        with self.head.dag("failed") as dag:
            with self.assertRaises(dml.NotFoundError):
                dag.commit(["new-object", missing])
        self.assertEqual(self.head.id, tip)
        with self.repo._transaction() as tx:
            after = core.txn_stats(tx)
        for field in ("datums", "nodes", "dags", "trees", "commits", "heads"):
            self.assertEqual(before[field], after[field], field)

    def test_deep_datums_and_provenance_do_not_use_python_recursion(self):
        depth = 1300
        value = 7
        for _ in range(depth):
            value = [value]
        node = self.record(value, "deep-literal")
        decoded = node.value
        for _ in range(depth):
            decoded = decoded[0]
        self.assertEqual(decoded, 7)
        with self.head.dag("deep-provenance") as dag:
            result = dag.put(8)
            for _ in range(depth):
                result = dag.put([result])
            dag.commit(result)
        node = self.head["deep-provenance"]
        for _ in range(depth):
            node = next(iter(node))
        self.assertEqual(node.value, 8)
        # Deep canonical keys compare iteratively, including duplicate rejection.
        with self.head.dag("deep-duplicates") as dag:
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(dml.Set([value, self.head["deep-literal"]]))
        # Read an externally-authored chain of native sub-DAG roots as well.
        with self.repo._transaction(write=True) as tx:
            datum = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, 9))
            root = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, datum))
            for _ in range(depth):
                subdag = core.txn_put_object(tx, core.REC_DAG, core.object_encode(core.REC_DAG, root))
                root = core.txn_put_object(tx, core.REC_NODE,
                                           core.object_encode(core.REC_NODE, core.NODE_SUBDAG, subdag))
        self.assertEqual(dml.Node(self.repo, root).value, 9)

    def test_foreign_repository_and_other_active_builder_nodes_rejected(self):
        with dml.open(Path(self.directory.name) / "other", create=True) as other:
            with other.refs.heads["main"].dag("foreign") as dag:
                dag.commit(1)
            foreign = other.refs.heads["main"]["foreign"]
            with self.head.dag("local") as dag:
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(foreign)
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put([foreign])
        with self.head.dag("outer") as outer:
            local = outer.put(1)
            with self.head.dag("inner") as inner:
                with self.assertRaises(dml.InvalidStateError):
                    inner.put(local)
            outer.commit(local)


if __name__ == "__main__":
    unittest.main()

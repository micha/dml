"""M1 read-only porcelain checks over fixtures authored with daggerml.core."""

from dataclasses import FrozenInstanceError
import math
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


def put_object(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def put_datum(tx, kind, value):
    return core.txn_put_datum(tx, core.datum_encode(kind, value))


def literal(tx, kind, value):
    return put_object(tx, core.REC_NODE, put_datum(tx, kind, value))


class PorcelainNodesTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def publish(self, tx, dag_id, name="existing"):
        tree = put_object(tx, core.REC_TREE, name.encode("ascii"), dag_id)
        commit = put_object(tx, core.REC_COMMIT, tree, self.head.id)
        core.txn_ref_update(tx, b"main", commit)

    def test_native_dag_snapshot_and_binding_mappings(self):
        with self.repo._transaction(write=True) as tx:
            a = literal(tx, core.DATUM_STRING, b"hello")
            b = literal(tx, core.DATUM_I64, 42)
            inner = put_object(tx, core.REC_DAG, b, b"named", b)
            nested = put_object(tx, core.REC_NODE, core.NODE_SUBDAG, inner)
            outer = put_object(tx, core.REC_DAG, a, b"z", nested, b"a", a)
            self.publish(tx, outer)
        self.head = self.repo.refs.heads["main"]
        node = self.head["existing"]
        self.assertEqual(node.value, "hello")
        self.assertIsInstance(node, dml.Node)
        self.assertNotEqual(node, "hello")
        self.assertEqual(len({node, node}), 1)
        dag = node.dag
        self.assertIsInstance(dag, dml.Dag)
        self.assertEqual(list(dag), ["a", "z"])
        self.assertEqual(len(dag), 2)
        self.assertEqual(list(dag.keys()), ["a", "z"])
        self.assertEqual([value.value for value in dag.values()], ["hello", 42])
        self.assertEqual([(name, value.value) for name, value in dag.items()], [("a", "hello"), ("z", 42)])
        self.assertEqual(dag["a"].value, "hello")
        self.assertIsNone(dag["a"].dag)
        self.assertEqual(dag["z"].value, 42)
        self.assertEqual(list(dag["z"].dag), ["named"])
        self.assertEqual(dag["z"].dag["named"].value, 42)
        self.assertNotIn("missing", dag)
        self.assertIsNone(dag.get("missing"))
        with self.assertRaises(dml.NotFoundError):
            dag["missing"]
        with self.assertRaises(AttributeError):
            _ = dag.value
        with self.assertRaises(TypeError):
            dag["a"] = node
        with self.assertRaises(AttributeError):
            node.value = "new"
        with self.assertRaises(TypeError):
            _ = node[0]

    def test_read_existing_native_scalars_and_collections(self):
        with self.repo._transaction(write=True) as tx:
            ids = {
                "null": put_datum(tx, core.DATUM_NULL, None),
                "bool": put_datum(tx, core.DATUM_BOOL, True),
                "int": put_datum(tx, core.DATUM_I64, -(1 << 63)),
                "float": put_datum(tx, core.DATUM_F64, 1.25),
                "bytes": put_datum(tx, core.DATUM_BYTES, b"\x00data"),
                "string": put_datum(tx, core.DATUM_STRING, "e\u0301".encode()),
                "uri": put_datum(tx, core.DATUM_URI, b"http://example.com/resource"),
            }
            ids["list"] = put_datum(tx, core.DATUM_LIST, (ids["int"], ids["string"]))
            ids["set"] = put_datum(tx, core.DATUM_SET, (ids["string"], ids["int"]))
            ids["map"] = put_datum(tx, core.DATUM_MAP, ((ids["string"], ids["list"]),))
            nodes = {name: put_object(tx, core.REC_NODE, identifier) for name, identifier in ids.items()}
            dag_id = put_object(tx, core.REC_DAG, nodes["map"],
                                *(part for name, identifier in nodes.items()
                                  for part in (name.encode("ascii"), identifier)))
            self.publish(tx, dag_id)
        self.head = self.repo.refs.heads["main"]
        dag = self.head["existing"].dag
        expected = {
            "null": None, "bool": True, "int": -(1 << 63), "float": 1.25,
            "bytes": b"\x00data", "string": "é", "uri": dml.Uri("http://example.com/resource"),
            "list": [-(1 << 63), "é"], "set": {"é", -(1 << 63)}, "map": {"é": [-(1 << 63), "é"]},
        }
        with self.repo._transaction() as tx:
            before = core.txn_stats(tx)
        for name, value in expected.items():
            with self.subTest(name=name):
                self.assertEqual(dag[name].value, value)
        first = dag["map"].value
        first["é"].append("changed")
        self.assertEqual(dag["map"].value, expected["map"])
        self.assertEqual(type(dag["bool"].value), bool)
        self.assertEqual(type(dag["int"].value), int)
        self.assertIsInstance(dag["uri"].value, dml.Uri)
        self.assertNotEqual(dag["uri"].value, "http://example.com/resource")
        with self.repo._transaction() as tx:
            self.assertEqual(before, core.txn_stats(tx))

    def test_native_error_nodes_and_nested_boundaries(self):
        with self.repo._transaction(write=True) as tx:
            payload = put_datum(tx, core.DATUM_MAP, tuple(
                (put_datum(tx, core.DATUM_STRING, key.encode()),
                 put_datum(tx, core.DATUM_STRING, value.encode()))
                for key, value in (("type", "builtins.ValueError"), ("message", "bad input"),
                                   ("traceback", "recorded traceback"))))
            error_id = put_datum(tx, core.DATUM_ERROR, payload)
            failed = put_object(tx, core.REC_NODE, core.NODE_ERROR, error_id)
            successful = put_object(tx, core.REC_NODE, core.NODE_LITERAL, error_id)
            hidden = literal(tx, core.DATUM_STRING, b"completed")
            inner = put_object(tx, core.REC_DAG, failed, b"step", hidden, b"error", failed)
            nested = put_object(tx, core.REC_NODE, core.NODE_SUBDAG, inner)
            outer = put_object(tx, core.REC_DAG, nested, b"nested", nested, b"literal", successful)
            self.publish(tx, outer)
        node = self.repo.refs.heads["main"]["existing"]
        expected = dml.Error("builtins.ValueError", "bad input", "recorded traceback")
        self.assertEqual(node.error, expected)
        self.assertEqual(node.dag["nested"].dag["step"].value, "completed")
        self.assertIsNone(dml.Node(self.repo, failed).dag)
        self.assertEqual(node.dag["literal"].value, expected)
        self.assertIsNone(node.dag["literal"].error)
        before = None
        with self.repo._transaction() as tx:
            before = core.txn_stats(tx)
        for failed_node in (node, node.dag["nested"], dml.Node(self.repo, failed)):
            for operation in (lambda: failed_node.value, lambda: failed_node[0],
                              lambda: len(failed_node), lambda: iter(failed_node),
                              failed_node.keys, failed_node.items):
                with self.subTest(operation=operation), self.assertRaises(dml.DagExecutionError) as raised:
                    operation()
                self.assertEqual(raised.exception.error, expected)
                self.assertIsInstance(raised.exception, dml.DmlError)
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_stats(tx), before)
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            _ = node.error

    def test_root_resolution_delegates_cycle_diagnostics_to_native(self):
        # Real corrupt-cycle fixtures live in the native profile boundary suite.
        # This check only verifies that the wrapper preserves native diagnostics.
        from daggerml._porcelain_profiles import _resolve_node
        identifier = b"n" * 16
        with self.repo._transaction() as tx, patch.object(core, "profile_resolve",
                side_effect=core.Error("integrity_error", 0, "native dependency cycle")) as query:
            with self.assertRaises(core.Error) as caught:
                _resolve_node(tx, identifier)
            self.assertEqual(caught.exception.args, ("integrity_error", 0, "native dependency cycle"))
            query.assert_called_once_with(tx, core.REC_NODE, identifier)

    def test_deep_native_error_root_chain(self):
        with self.repo._transaction(write=True) as tx:
            payload = put_datum(tx, core.DATUM_LIST, ())
            error_id = put_datum(tx, core.DATUM_ERROR, payload)
            root = put_object(tx, core.REC_NODE, core.NODE_ERROR, error_id)
            for _ in range(1300):
                root = put_object(tx, core.REC_NODE, core.NODE_SUBDAG,
                                  put_object(tx, core.REC_DAG, root))
        node = dml.Node(self.repo, root)
        self.assertEqual(node.error.payload, [])
        with self.assertRaises(dml.DagExecutionError) as raised:
            _ = node.value
        self.assertEqual(raised.exception.error.payload, [])
        self.assertIsInstance(node.dag, dml.Dag)

    def test_unrepresentable_native_set_and_map_fail_loudly(self):
        with self.repo._transaction(write=True) as tx:
            one = put_datum(tx, core.DATUM_I64, 1)
            true = put_datum(tx, core.DATUM_BOOL, True)
            floating = put_datum(tx, core.DATUM_F64, 1.0)
            unhashable = put_datum(tx, core.DATUM_LIST, (one,))
            values = (
                put_datum(tx, core.DATUM_SET, (one, true, floating)),
                put_datum(tx, core.DATUM_SET, (unhashable,)),
                put_datum(tx, core.DATUM_MAP, ((one, one), (true, one), (floating, one))),
                put_datum(tx, core.DATUM_MAP, ((unhashable, one),)),
            )
            nodes = [put_object(tx, core.REC_NODE, value) for value in values]
        for identifier in nodes:
            with self.subTest(identifier=identifier), self.assertRaises(ValueError):
                _ = dml.Node(self.repo, identifier).value

    def test_uri_scalar_and_native_float_normalization(self):
        uri = dml.Uri("HTTP://EXAMPLE.com/a/../b%7e")
        self.assertEqual(uri.text, "http://example.com/b~")
        self.assertEqual(str(uri), uri.text)
        self.assertNotEqual(uri, uri.text)
        with self.assertRaises(FrozenInstanceError):
            uri.text = "other"
        with self.assertRaises(dml.InvalidArgumentError):
            dml.Uri(1)
        with self.assertRaises(dml.InvalidArgumentError):
            dml.Uri("relative/path")
        with self.repo._transaction(write=True) as tx:
            zero = literal(tx, core.DATUM_F64, -0.0)
            nan = literal(tx, core.DATUM_F64, float("nan"))
        self.assertEqual(math.copysign(1, dml.Node(self.repo, zero).value), 1)
        self.assertTrue(math.isnan(dml.Node(self.repo, nan).value))

    def test_lifetime_and_missing_native_objects(self):
        with self.repo._transaction(write=True) as tx:
            root = literal(tx, core.DATUM_I64, 1)
            dag_id = put_object(tx, core.REC_DAG, root, b"binding", root)
        node = dml.Node(self.repo, root)
        dag = dml.Dag(self.repo, dag_id)
        self.assertEqual(node.value, 1)
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        with self.assertRaises(dml.NotFoundError):
            _ = node.value
        with self.assertRaises(dml.NotFoundError):
            len(dag)
        self.repo.close()
        for operation in (lambda: node.value, lambda: node.dag, lambda: len(dag)):
            with self.assertRaises(dml.InvalidStateError):
                operation()
        for bad in (None, b"short", "0" * 16):
            with self.assertRaises(dml.InvalidArgumentError):
                dml.Node(self.repo, bad)
            with self.assertRaises(dml.InvalidArgumentError):
                dml.Dag(self.repo, bad)

    def test_deep_native_values_and_subdag_roots_read_iteratively(self):
        depth = 1300
        with self.repo._transaction(write=True) as tx:
            datum = put_datum(tx, core.DATUM_I64, 7)
            for _ in range(depth):
                datum = put_datum(tx, core.DATUM_LIST, (datum,))
            collection_root = put_object(tx, core.REC_NODE, datum)
            root = literal(tx, core.DATUM_I64, 9)
            for _ in range(depth):
                dag_id = put_object(tx, core.REC_DAG, root)
                root = put_object(tx, core.REC_NODE, core.NODE_SUBDAG, dag_id)
        value = dml.Node(self.repo, collection_root).value
        for _ in range(depth):
            value = value[0]
        self.assertEqual(value, 7)
        self.assertEqual(dml.Node(self.repo, root).value, 9)


if __name__ == "__main__":
    unittest.main()

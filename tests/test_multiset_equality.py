"""Typed, read-only MULTISET equality over literal and mixed Node operands."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


class MultisetEqualityTests(unittest.TestCase):
    def setUp(self):
        self.directory = TemporaryDirectory()
        self.path = Path(self.directory.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.head = self.repo.refs.heads["main"]
        with self.head.dag("values") as dag:
            for name, value in (("integer", 42), ("boolean", True), ("float", 1.0),
                                ("list", [1, 2]), ("uri", dml.Uri("dml://example/value")),
                                ("nan", float("nan")), ("negative_zero", -0.0)):
                dag[name] = value
            dag.commit(None)
        self.values = self.head["values"].dag

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def test_mixed_reflexivity_permutation_and_typed_multiplicity(self):
        integer, boolean = self.values["integer"], self.values["boolean"]
        mixed = dml.Multiset([integer, 3, integer])
        self.assertEqual(mixed, mixed)
        self.assertEqual(mixed, dml.Multiset([42, integer, 3]))
        self.assertNotEqual(mixed, dml.Multiset([42, 3]))
        self.assertEqual(dml.Multiset([boolean, 1, self.values["float"]]),
                         dml.Multiset([1.0, True, 1]))
        self.assertNotEqual(dml.Multiset([boolean, 1]), dml.Multiset([1, 1]))
        self.assertNotEqual(dml.Multiset([self.values["float"]]), dml.Multiset([1]))
        self.assertNotEqual(dml.Multiset([self.values["uri"]]),
                            dml.Multiset(["dml://example/value"]))
        self.assertEqual(dml.Multiset([self.values["nan"]]), dml.Multiset([float("nan")]))
        self.assertEqual(dml.Multiset([self.values["negative_zero"]]), dml.Multiset([0.0]))
        self.assertNotEqual(mixed, [42, 3, 42])
        with self.assertRaises(TypeError):
            hash(mixed)

    def test_nested_wrappers_use_native_datum_identity_without_python_collapse(self):
        boolean, integer, sequence = (self.values[name] for name in ("boolean", "integer", "list"))
        mixed = dml.Multiset([
            dml.Map([(boolean, dml.Multiset([integer, 42])),
                     (1, dml.Set([sequence, boolean]))]),
            {"nested": [integer, dml.Multiset([boolean, 1])]},
        ])
        literal = dml.Multiset([
            {"nested": [42, dml.Multiset([1, True])]},
            dml.Map([(1, dml.Set([True, [1, 2]])),
                     (True, dml.Multiset([42, 42]))]),
        ])
        self.assertEqual(mixed, literal)
        with self.head.dag("bag") as dag:
            stored = dag.put(mixed)
            self.assertEqual(dml.Multiset([stored]), dml.Multiset([mixed]))
            dag.commit(stored)
        self.assertEqual(dml.Multiset([self.head["bag"]]), dml.Multiset([literal]))
        deep_mixed, deep_literal = integer, 42
        for _ in range(1301):
            deep_mixed, deep_literal = [deep_mixed], [deep_literal]
        self.assertEqual(dml.Multiset([deep_mixed]), dml.Multiset([deep_literal]))

    def test_equal_values_ignore_source_boundaries_and_preserve_error_as_data(self):
        for name in ("a", "b"):
            with self.head.dag(name) as dag:
                dag["hidden"] = name
                dag.commit(42)
        a, b = self.head["a"], self.head["b"]
        self.assertNotEqual(a._dag_id, b._dag_id)
        self.assertEqual(dml.Multiset([a, 3]), dml.Multiset([3, b]))
        error = dml.Error("example.Failure", "same datum")
        with self.head.dag("failure") as dag:
            dag.fail(error)
        failed = self.head["failure"]
        with self.assertRaises(dml.DagExecutionError):
            _ = failed.value
        self.assertEqual(dml.Multiset([failed, {"nested": [failed]}]),
                         dml.Multiset([error, {"nested": [error]}]))
        self.assertNotEqual(dml.Multiset([failed]), dml.Multiset([error.payload]))

    def test_read_only_equality_never_authors_and_revalidates_each_operation(self):
        self.repo.close()
        self.repo = dml.open(self.path, read_only=True)
        node = self.repo.refs.heads["main"]["values"].dag["integer"]
        value = dml.Multiset([node, [node], dml.Multiset([node, 3])])
        expected = dml.Multiset([42, [42], dml.Multiset([3, 42])])
        with self.repo._transaction() as tx:
            before = core.txn_stats(tx)
        begin = core.txn_begin
        def read_begin(repo, mode):
            self.assertEqual(mode, core.TXN_READ)
            return begin(repo, mode)
        with patch.object(core, "txn_begin", side_effect=read_begin), \
             patch.object(core, "author_nodes_write", side_effect=AssertionError("equality authored nodes")), \
             patch.object(core, "author_profile", side_effect=AssertionError("equality authored profile")), \
             patch.object(core, "author_plan_write", side_effect=AssertionError("equality wrote datums")), \
             patch.object(core, "profile_resolve", wraps=core.profile_resolve) as resolves:
            self.assertEqual(value, expected)
            self.assertEqual(value, expected)
            self.assertEqual(resolves.call_count, 2)
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_stats(tx), before)

    def test_equality_does_not_cache_collected_or_closed_node_values(self):
        with self.head.dag("temporary") as dag:
            node = dag.put(99)
            value = dml.Multiset([node, 3])
            self.assertEqual(value, dml.Multiset([99, 3]))
            dag.abort()
        self.assertGreater(self.repo.gc(), 0)
        with self.assertRaises(dml.NotFoundError):
            _ = value == dml.Multiset([99, 3])
        live = dml.Multiset([self.values["integer"]])
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            _ = live == dml.Multiset([42])

    def test_invalid_nested_values_reject_without_writes(self):
        cyclic = []
        cyclic.append(cyclic)
        with self.assertRaises(dml.InvalidArgumentError):
            _ = dml.Multiset([cyclic]) == dml.Multiset([cyclic])
        with self.assertRaises(dml.InvalidArgumentError):
            _ = dml.Multiset([object()]) == dml.Multiset([object()])


if __name__ == "__main__":
    unittest.main()

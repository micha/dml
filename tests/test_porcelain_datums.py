"""M2 exact datum input, native canonicalization and lossless-write checks."""

from dataclasses import FrozenInstanceError
from enum import IntEnum
import math
from pathlib import Path
import struct
import tempfile
import unittest

import daggerml as dml
from daggerml import core


class PorcelainDatumsTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def put(self, value, name="result"):
        with self.head.dag(name) as dag:
            node = dag.put(value)
            dag.commit(node)
        return self.head[name]

    def packed(self, node):
        with self.repo._transaction() as tx:
            _, root, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, node._dag_id))
            view, datum, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_LITERAL)
            return core.txn_get_datum(tx, datum)

    def stats(self):
        with self.repo._transaction() as tx:
            return core.txn_stats(tx)

    def test_all_ten_kinds_and_fresh_python_values(self):
        cases = (
            (None, core.DATUM_NULL, None),
            (True, core.DATUM_BOOL, True),
            (-(1 << 63), core.DATUM_I64, -(1 << 63)),
            ((1 << 63) - 1, core.DATUM_I64, (1 << 63) - 1),
            (1.25, core.DATUM_F64, 1.25),
            (b"\x00bytes", core.DATUM_BYTES, b"\x00bytes"),
            ("e\u0301", core.DATUM_STRING, "é"),
            (dml.Uri("HTTP://EXAMPLE.com/a/../b%7e"), core.DATUM_URI,
             dml.Uri("http://example.com/b~")),
            ([1, "a"], core.DATUM_LIST, [1, "a"]),
            ((1, "a"), core.DATUM_LIST, [1, "a"]),
            ({1, "a"}, core.DATUM_SET, {1, "a"}),
            (frozenset((1, "a")), core.DATUM_SET, {1, "a"}),
            ({"a": [1]}, core.DATUM_MAP, {"a": [1]}),
            (dml.Set([1, "a"]), core.DATUM_SET, {1, "a"}),
            (dml.Map([("a", [1])]), core.DATUM_MAP, {"a": [1]}),
        )
        for value, kind, expected in cases:
            with self.subTest(kind=kind, input_type=type(value).__name__):
                node = self.put(value)
                self.assertEqual(core.datum_decode(self.packed(node))[1], kind)
                self.assertEqual(node.value, expected)
                self.assertIs(type(node.value), type(expected))
        node = self.put({"a": [{"b": {1, 2}}]})
        first = node.value
        first["a"][0]["b"].add(3)
        self.assertEqual(node.value, {"a": [{"b": {1, 2}}]})
        self.assertNotEqual(node, node.value)
        self.assertEqual(len({node, node}), 1)
        before = self.stats()
        _ = node.value
        self.assertEqual(self.stats(), before)

    def test_scalar_canonicalization_and_exact_bool_int_kinds(self):
        negative = self.packed(self.put(-0.0))
        positive = self.packed(self.put(0.0))
        self.assertEqual(negative, positive)
        self.assertEqual(math.copysign(1, self.head["result"].value), 1)
        first_nan = self.packed(self.put(float("nan")))
        alternate_nan = struct.unpack("<d", bytes.fromhex("010000000000f0ff"))[0]
        self.assertEqual(first_nan, self.packed(self.put(alternate_nan)))
        self.assertTrue(math.isnan(self.head["result"].value))
        self.assertEqual(core.datum_decode(first_nan)[0], bytes.fromhex("000000000000f87f"))
        self.assertEqual(self.packed(self.put("e\u0301")), self.packed(self.put("é")))
        for value in (False, True):
            self.assertEqual(core.datum_decode(self.packed(self.put(value)))[1], core.DATUM_BOOL)
        for value in (0, 1):
            self.assertEqual(core.datum_decode(self.packed(self.put(value)))[1], core.DATUM_I64)
        for value in (float("inf"), float("-inf")):
            self.assertEqual(self.put(value).value, value)

    def test_strict_types_bounds_and_invalid_text_reject_without_writes(self):
        class Number(IntEnum):
            ONE = 1

        class Coercible:
            def __int__(self):
                return 1

            def __float__(self):
                return 1.0

        values = [-(1 << 63) - 1, 1 << 63, "\ud800", bytearray(b"data"),
                  memoryview(b"data"), object(), complex(1), Number.ONE, Coercible()]
        for base, argument in ((int, 1), (float, 1), (str, "x"), (bytes, b"x"),
                               (list, [1]), (tuple, [1]), (set, [1]),
                               (frozenset, [1]), (dict, {"x": 1}),
                               (dml.Uri, "http://example.com"),
                               (dml.Map, [("x", 1)]), (dml.Set, [1])):
            values.append(type("Subclass", (base,), {})(argument))
        tip = self.head.id
        with self.head.dag("invalid") as dag:
            before = self.stats()
            for value in values:
                with self.subTest(input_type=type(value).__name__):
                    with self.assertRaises(dml.InvalidArgumentError):
                        dag.put(value)
                    with self.assertRaises(dml.InvalidArgumentError):
                        dag["bad"] = value
                    self.assertNotIn("bad", dag)
            self.assertEqual(self.stats(), before)
            dag.abort()
        self.assertEqual(self.head.id, tip)

    def test_python_input_is_frozen_at_put_and_assignment(self):
        shared = ["before"]
        source = {"list": [shared, shared], "set": {"before"}}
        with self.head.dag("frozen") as dag:
            node = dag.put(source)
            dag["named"] = source
            source["new"] = 9
            shared.append("after")
            source["set"].add("after")
            expected = {"list": [["before"], ["before"]], "set": {"before"}}
            self.assertEqual(node.value, expected)
            decoded = node.value
            decoded["list"][0].append("changed")
            self.assertEqual(node.value, expected)
            dag.commit(node)
        self.assertEqual(self.head["frozen"].value, expected)
        self.assertEqual(self.head["frozen"].dag["named"].value, expected)

    def test_explicit_wrappers_snapshot_outer_iterables_and_validate_shape(self):
        pairs = [["x", 1]]
        explicit_map = dml.Map(iter(pairs))
        pairs[0][1] = 2
        pairs.append(["y", 3])
        self.assertEqual(self.put(explicit_map).value, {"x": 1})
        items = [1, 2]
        explicit_set = dml.Set(iter(items))
        items.append(3)
        self.assertEqual(self.put(explicit_set).value, {1, 2})
        for wrapper, attribute in ((explicit_map, "pairs"), (explicit_set, "items")):
            with self.assertRaises(FrozenInstanceError):
                setattr(wrapper, attribute, ())
        for bad in (None, 1, [1], [(1,)], [(1, 2, 3)]):
            with self.assertRaises(dml.InvalidArgumentError):
                dml.Map(bad)
        for bad in (None, 1):
            with self.assertRaises(dml.InvalidArgumentError):
                dml.Set(bad)

    def test_duplicate_canonical_members_and_keys_fail_immediately(self):
        values = (
            dml.Set([1, 1]), dml.Set(["é", "e\u0301"]), {"é", "e\u0301"},
            dml.Set([-0.0, 0.0]), dml.Set([float("nan"), float("nan")]),
            dml.Set([[1], (1,)]),
            dml.Set([dml.Set([1, 2]), dml.Set([2, 1])]),
            dml.Set([dml.Map([(1, 2), (3, 4)]), dml.Map([(3, 4), (1, 2)])]),
            dml.Map([("é", 1), ("e\u0301", 2)]), {"é": 1, "e\u0301": 2},
            dml.Map([([1], "a"), ((1,), "b")]),
            dml.Map([(dml.Set([1, 2]), "a"), (frozenset([2, 1]), "b")]),
            [dml.Set([1, 1])], {"nested": dml.Map([(1, 2), (1, 3)])},
        )
        with self.head.dag("duplicates") as dag:
            before = self.stats()
            for value in values:
                with self.subTest(input_type=type(value).__name__), self.assertRaises(dml.InvalidArgumentError):
                    dag.put(value)
            self.assertEqual(self.stats(), before)
            dag.abort()
        # LIST duplicates are valid; equality across datum kinds is not a duplicate.
        self.assertEqual(self.put([1, 1, "é", "e\u0301"]).value, [1, 1, "é", "é"])

    def test_python_colliding_and_unhashable_collections_publish_losslessly(self):
        values = (
            (dml.Set([True, 1, 1.0]), core.DATUM_SET, 3),
            (dml.Map([(True, "bool"), (1, "int"), (1.0, "float")]), core.DATUM_MAP, 3),
            (dml.Set([[1], {"a": 2}, dml.Set([3])]), core.DATUM_SET, 3),
            (dml.Map([([1], "list"), ({"a": 2}, "map"), (dml.Set([3]), "set")]), core.DATUM_MAP, 3),
        )
        for index, (value, kind, count) in enumerate(values):
            with self.subTest(kind=kind, index=index):
                node = self.put(value, f"lossless{index}")
                packed = self.packed(node)
                self.assertEqual(core.datum_decode(packed)[1], kind)
                members = core.datum_members(packed)
                self.assertEqual(len(members), count)
                self.assertEqual(len(set(pair[0] if kind == core.DATUM_MAP else pair for pair in members)), count)
                with self.assertRaises(ValueError):
                    _ = node.value
        with self.repo._transaction() as tx:
            report = core.txn_check_integrity(tx)
            for counter in ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges"):
                self.assertEqual(report[counter], 0)

    def test_unordered_collection_identity_is_native_canonical(self):
        for first, second in ((dml.Set([1, "a", [2]]), dml.Set([[2], "a", 1])),
                              (dml.Map([([1], "a"), ("b", 2)]), dml.Map([("b", 2), ((1,), "a")]))):
            self.assertEqual(self.packed(self.put(first)), self.packed(self.put(second)))
        self.assertNotEqual(self.packed(self.put([1, 2])), self.packed(self.put([2, 1])))
        for value, kind in ((list(range(50)), core.DATUM_LIST),
                            (set(range(50)), core.DATUM_SET),
                            (dml.Map((item, str(item)) for item in range(50)), core.DATUM_MAP)):
            node = self.put(value)
            packed = self.packed(node)
            self.assertEqual(core.datum_decode(packed)[1], kind)
            self.assertEqual(len(core.datum_members(packed)), 50)
            self.assertEqual(len(node.value), 50)
        for value, kind in (([], core.DATUM_LIST), ((), core.DATUM_LIST),
                            (set(), core.DATUM_SET), (dml.Set([]), core.DATUM_SET),
                            ({}, core.DATUM_MAP), (dml.Map([]), core.DATUM_MAP)):
            packed = self.packed(self.put(value))
            self.assertEqual(core.datum_decode(packed)[1], kind)
            self.assertEqual(core.datum_members(packed), ())

    def test_deep_values_repeated_subgraphs_and_cycles(self):
        depth = 1300
        value = 7
        for _ in range(depth):
            value = [value]
        decoded = self.put(value).value
        for _ in range(depth):
            decoded = decoded[0]
        self.assertEqual(decoded, 7)
        equivalent = 7
        for _ in range(depth):
            equivalent = (equivalent,)
        with self.head.dag("deep-duplicate") as dag:
            before = self.stats()
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(dml.Set([value, equivalent]))
            self.assertEqual(self.stats(), before)
            dag.abort()
        cycle = []
        cycle.append(cycle)
        mapping = {}
        mapping["self"] = mapping
        indirect = []
        wrapped = dml.Map([("x", indirect)])
        indirect.append(wrapped)
        for cyclic in (cycle, mapping, wrapped):
            with self.head.dag("cycle") as dag:
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(cyclic)
                dag.abort()
        shared = ["same"]
        self.assertEqual(self.put([shared, shared]).value, [["same"], ["same"]])

    def test_error_values_are_frozen_canonical_and_distinct_from_maps(self):
        cause = dml.Error("builtins.ValueError", "bad input")
        context = dml.Error("builtins.KeyError", "missing")
        value = dml.Error("example.Failure", "e\u0301", "trace", cause, context)
        node = self.put(value)
        decoded = node.value
        self.assertIs(type(decoded), dml.Error)
        self.assertEqual(decoded, value)
        self.assertEqual(decoded.message, "é")
        self.assertEqual(decoded.cause, cause)
        self.assertEqual(decoded.context, context)
        self.assertEqual(decoded.traceback, "trace")
        self.assertIsNone(node.error)
        self.assertNotEqual(decoded, decoded.payload)
        self.assertEqual(hash(decoded), hash(value))
        with self.assertRaises(FrozenInstanceError):
            decoded.message = "changed"
        payload = decoded.payload
        payload["type"] = "changed"
        self.assertEqual(decoded.type, "example.Failure")
        self.assertEqual(decoded.payload["type"], "example.Failure")
        packed = self.packed(node)
        with self.repo._transaction() as tx:
            target, kind = core.datum_decode(packed)
            self.assertEqual(kind, core.DATUM_ERROR)
            self.assertEqual(core.datum_members(packed), (target,))
            fields = core.datum_members(core.txn_get_datum(tx, target))
            native = {core.datum_decode(core.txn_get_datum(tx, key))[0].decode():
                      core.datum_decode(core.txn_get_datum(tx, item))[1] for key, item in fields}
        self.assertEqual(native, {"type": core.DATUM_STRING, "message": core.DATUM_STRING,
                                  "traceback": core.DATUM_STRING, "cause": core.DATUM_ERROR,
                                  "context": core.DATUM_ERROR})
        plain = self.put(dml.Error("example.Simple", "message")).value
        self.assertEqual(plain.payload, {"type": "example.Simple", "message": "message", "traceback": ""})

    def test_error_constructor_rejects_invalid_fields_and_subclasses(self):
        for arguments in ((1, "message"), ("type", 1), ("type", "message", None),
                          ("type", "message", "", ValueError("cause")),
                          ("type", "message", "", None, "context")):
            with self.subTest(arguments=arguments), self.assertRaises(dml.InvalidArgumentError):
                dml.Error(*arguments)
        with self.head.dag("invalid-errors") as dag:
            before = self.stats()
            for value in (dml.Error("type", "\ud800"),
                          type("Subclass", (dml.Error,), {})("type", "message")):
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(value)
            self.assertEqual(self.stats(), before)
            dag.abort()
        for value in (None, "failure", object()):
            with self.assertRaises(dml.InvalidArgumentError):
                dml.Error.from_exception(value)

    def test_error_hash_handles_shared_chains_and_rejects_forced_cycles(self):
        shared = dml.Error("root", "message")
        for _ in range(30):
            shared = dml.Error("outer", "message", cause=shared, context=shared)
        self.assertIsInstance(hash(shared), int)
        cyclic = dml.Error("type", "message")
        object.__setattr__(cyclic, "cause", cyclic)
        with self.assertRaises(dml.InvalidArgumentError):
            hash(cyclic)
        with self.head.dag("cyclic-error") as dag:
            before = self.stats()
            with self.assertRaises(dml.InvalidArgumentError):
                dag.put(cyclic)
            self.assertEqual(self.stats(), before)
            dag.abort()

    def test_error_exception_capture_chains_tracebacks_and_cycles(self):
        class LocalFailure(Exception):
            pass

        try:
            try:
                raise ValueError("root cause")
            except ValueError as cause:
                raise LocalFailure("outer") from cause
        except LocalFailure as exc:
            value = dml.Error.from_exception(exc)
        self.assertEqual(value.type, f"{LocalFailure.__module__}.{LocalFailure.__qualname__}")
        self.assertEqual(value.message, "outer")
        self.assertIn("raise LocalFailure", value.traceback)
        self.assertNotIn("direct cause", value.traceback)
        self.assertEqual(value.cause.type, "builtins.ValueError")
        self.assertEqual(value.cause.message, "root cause")
        self.assertIn("raise ValueError", value.cause.traceback)
        self.assertIsNone(value.context)
        self.assertEqual(self.put(value).value, value)
        try:
            try:
                raise KeyError("implicit")
            except KeyError:
                raise RuntimeError("outer")
        except RuntimeError as exc:
            implicit = dml.Error.from_exception(exc)
            exc.__suppress_context__ = True
            suppressed = dml.Error.from_exception(exc)
        self.assertEqual(implicit.context.type, "builtins.KeyError")
        self.assertIsNone(suppressed.context)
        cause, context = ValueError("cause"), KeyError("context")
        outer = RuntimeError("both")
        outer.__cause__, outer.__context__, outer.__suppress_context__ = cause, context, False
        both = dml.Error.from_exception(outer)
        self.assertEqual(both.cause.message, "cause")
        self.assertEqual(both.context.message, "'context'")
        cause.__cause__ = outer
        cyclic = dml.Error.from_exception(outer)
        self.assertIsNone(cyclic.cause.cause)
        self.assertEqual(self.put(cyclic).value, cyclic)
        shared = ValueError("shared")
        left, right = RuntimeError("left"), LookupError("right")
        left.__cause__ = right.__cause__ = shared
        outer.__cause__, outer.__context__, outer.__suppress_context__ = left, right, False
        acyclic = dml.Error.from_exception(outer)
        self.assertIs(acyclic.cause.cause, acyclic.context.cause)
        self.assertEqual(acyclic.cause.cause.message, "shared")
        self.assertEqual(self.put(acyclic).value, acyclic)
        for exc in (KeyboardInterrupt("stop"), SystemExit(7)):
            self.assertEqual(dml.Error.from_exception(exc).message, str(exc))

    def test_error_values_in_collections_and_canonical_duplicate_detection(self):
        first = dml.Error("example.Type", "e\u0301")
        equivalent = dml.Error("example.Type", "é")
        other = dml.Error("example.Other", "é")
        values = ([first, other], {first, other}, {first: other},
                  dml.Map([(first, [other])]), {"nested": [dml.Set([first, other])]})
        for value in values:
            with self.subTest(value=value):
                node = self.put(value)
                self.assertIsNone(node.error)
                self.assertEqual(self.put(node.value).value, node.value)
        with self.head.dag("duplicate-errors") as dag:
            before = self.stats()
            for value in (dml.Set([first, equivalent]), dml.Map([(first, 1), (equivalent, 2)]),
                          dml.Set([dml.Error("type", "outer", cause=first),
                                   dml.Error("type", "outer", cause=equivalent)])):
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(value)
            self.assertEqual(self.stats(), before)
            dag.abort()
        self.assertNotEqual(self.packed(self.put(first)), self.packed(self.put(first.payload)))
        many = [dml.Error("example.Type", str(index)) for index in range(100)]
        self.assertEqual([error.message for error in self.put(many).value],
                         [str(index) for index in range(100)])

    def raw_error(self, payload):
        """Wrap an independently stored native payload in DATUM_ERROR."""
        source = self.put(payload)
        payload_packed = self.packed(source)
        with self.repo._transaction(write=True) as tx:
            payload_id = core.txn_put_datum(tx, payload_packed)
            packed = core.datum_encode(core.DATUM_ERROR, payload_id)
            target = core.txn_put_datum(tx, packed)
            node_id = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, target))
        return dml.Node(self.repo, node_id), packed

    def test_native_noncanonical_error_payloads_preserve_shape_and_republish(self):
        payloads = (None, "raw failure", 7, [1, {"nested": [2]}],
                    {"type": "missing fields"},
                    {"type": "type", "message": "message", "traceback": "", "extra": 1},
                    {"type": "type", "message": "message", "traceback": "", "cause": None},
                    {"type": 1, "message": "message", "traceback": ""},
                    dml.Set([[1], [2]]), dml.Set([True, 1, 1.0]),
                    dml.Map([([1], "unhashable")]), dml.Map([(True, "bool"), (1, "int")]))
        for index, payload in enumerate(payloads):
            with self.subTest(index=index):
                source, target = self.raw_error(payload)
                value = source.value
                self.assertIs(type(value), dml.Error)
                self.assertIsNone(source.error)
                self.assertIsNone(value.type)
                self.assertIsNone(value.message)
                self.assertEqual(value.traceback, "")
                self.assertIsNone(value.cause)
                self.assertIsNone(value.context)
                self.assertEqual(self.packed(self.put(value)), target)
                if type(value.payload) is list:
                    value.payload.append("changed")
                    self.assertEqual(value.payload, payload)
                if type(value.payload) is dict:
                    value.payload["changed"] = True
                    self.assertNotIn("changed", value.payload)
                if type(payload) in (dml.Set, dml.Map):
                    self.assertIs(type(value.payload), type(payload))
                else:
                    self.assertEqual(value.payload, payload)
        wrapped, _ = self.raw_error(dml.Error("type", "inner"))
        self.assertEqual(wrapped.value.payload, dml.Error("type", "inner"))
        self.assertIsNone(wrapped.value.type)

    def test_noncanonical_unhashable_error_payloads_reject_lossy_set_map_values(self):
        for payload in ([1], {"raw": 1}, dml.Set([1, 2]), dml.Map([([1], 2)])):
            raw, _ = self.raw_error(payload)
            error = raw.value
            with self.assertRaises(TypeError):
                hash(error)
            for collection in (dml.Set([error]), dml.Map([(error, "value")])):
                result = self.put(collection)
                with self.assertRaises(ValueError):
                    _ = result.value
            self.assertEqual(self.put([error]).value, [error])
        raw, _ = self.raw_error("hashable")
        error = raw.value
        self.assertEqual(self.put(dml.Set([error])).value, {error})
        self.assertEqual(self.put(dml.Map([(error, "value")])).value, {error: "value"})

    def test_nested_raw_error_hash_checks_retain_temporary_payloads(self):
        raw, _ = self.raw_error([1])
        for _ in range(20):
            raw, _ = self.raw_error(raw.value)
        value = raw.value
        for error in (value, dml.Error("outer", "message", cause=value)):
            with self.assertRaises(TypeError):
                hash(error)
            for collection in (dml.Set([error]), dml.Map([(error, "value")])):
                node = self.put(collection)
                with self.assertRaises(ValueError):
                    _ = node.value
            self.assertEqual(self.put([error]).value, [error])
        raw, _ = self.raw_error(dml.Error("inner", "hashable"))
        for _ in range(20):
            raw, _ = self.raw_error(raw.value)
        self.assertIsInstance(hash(raw.value), int)
        self.assertEqual(self.put(dml.Set([raw.value])).value, {raw.value})

    def test_deep_error_chains_use_iterative_datum_traversal(self):
        value = dml.Error("root", "leaf")
        exc = ValueError("leaf")
        for _ in range(1100):
            value = dml.Error("outer", "message", cause=value)
            parent = RuntimeError("message")
            parent.__cause__ = exc
            exc = parent
        decoded = self.put(value).value
        self.assertEqual(decoded, value)
        self.assertEqual(hash(decoded), hash(value))
        captured = dml.Error.from_exception(exc)
        for _ in range(1100):
            decoded, captured = decoded.cause, captured.cause
        self.assertEqual(decoded.type, "root")
        self.assertEqual(captured.type, "builtins.ValueError")

    def test_mixed_node_collections_persist_native_provenance_immediately(self):
        committed = self.put("committed")
        with self.head.dag("mixed") as dag:
            persisted = dag.put("persisted")
            for node in (committed, persisted):
                for value in ([node], {node}, {"value": node}, {node: 1},
                              dml.Set([node]), dml.Map([(node, 1)]),
                              [dml.Map([("nested", [node])])]):
                    with self.subTest(input_type=type(value).__name__):
                        mixed = dag.put(value)
                        self.assertEqual(len(mixed._id), 16)
                        self.assertFalse(hasattr(mixed, "_op"))
                        self.assertFalse(hasattr(mixed, "_datum"))
                        self.assertIsNone(mixed.dag)
                        with self.repo._transaction() as tx:
                            view, _, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, mixed._id))
                            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(persisted.value, "persisted")
            dag.abort()


if __name__ == "__main__":
    unittest.main()

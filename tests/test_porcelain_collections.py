"""M3 native-edge collection/projection profiles and lossless traversal."""

from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


def put(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def datum(tx, kind, value):
    return core.txn_put_datum(tx, core.datum_encode(kind, value))


def literal(tx, kind, value):
    return put(tx, core.REC_NODE, datum(tx, kind, value))


def stats(repo):
    with repo._transaction() as tx:
        return core.txn_stats(tx)


def fields(tx, identifier):
    view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    return root, {name.decode(): node for node, name in
                  (core.object_view_binding(view, index) for index in range(count))}


def operation(tx, node):
    view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, node._id))
    if core.object_view_info(view)[1] != core.NODE_SUBDAG:
        raise AssertionError("expected a real native NODE_SUBDAG")
    return fields(tx, target)


class CollectionTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.repo = dml.open(Path(self.directory.name) / "repo", create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def check_integrity(self):
        with self.repo._transaction() as tx:
            report, _ = core.txn_check_integrity(tx, True)
            for field in ("broken_refs", "invalid_entries", "invalid_objects",
                          "broken_reachable_edges", "broken_unreachable_edges",
                          "broken_unreachable_objects"):
                self.assertEqual(report[field], 0, report)

    def test_acceptance_reassignment_alias_and_real_member_edges(self):
        with self.head.dag("greeting") as dag:
            dag["a"] = "hello"
            first = dag["a"]
            b = dag.put("world")
            dag["c"] = [first, "dml", b]
            collection = dag["c"]
            dag["a"] = "replacement"
            dag["alias"] = collection
            dag.commit([*collection, "!"])
        greeting = self.head["greeting"]
        self.assertEqual(greeting.value, ["hello", "dml", "world", "!"])
        self.assertEqual(greeting.dag["a"].value, "replacement")
        self.assertIsNone(greeting.dag["c"].dag)
        with self.repo._transaction() as tx:
            _, exported = fields(tx, greeting.dag._id)
            self.assertEqual(exported["c"], exported["alias"])
            _, members = operation(tx, collection)
            self.assertEqual(members["member.0"], first._id)
            self.assertEqual(members["member.2"], b._id)
            self.assertIn("role", members)
        self.check_integrity()

    def test_pure_literal_and_nested_mixed_nodes_do_not_flatten(self):
        with self.head.dag("nested") as dag:
            leaf = dag.put(7)
            pure = dag.put([[7]])
            mixed = dag.put({"nested": [[leaf]], "literal": [1, 2]})
            dag["pure"], dag["mixed"] = pure, mixed
            dag.commit(mixed)
        self.assertEqual(mixed.value, {"nested": [[7]], "literal": [1, 2]})
        self.assertIsNone(pure.dag)
        self.assertIsNone(mixed.dag)
        with self.repo._transaction() as tx:
            view, _, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, pure._id))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_LITERAL)
            _, bindings = operation(tx, mixed)
            self.assertEqual(len(bindings), 6)
        self.check_integrity()

    def test_lossless_map_set_unhashable_and_python_colliding_values(self):
        with self.head.dag("lossless") as dag:
            truth = dag.put(True)
            mapping = dag.put(dml.Map([(truth, "bool"), (1, "int"), (1.0, "float"), ([1], "list")]))
            members = dag.put(dml.Set([truth, 1, 1.0, [1]]))
            dag["map"], dag["set"] = mapping, members
            for node in (mapping, members):
                with self.assertRaises(ValueError):
                    _ = node.value
            self.assertCountEqual([value.value for key, value in mapping.items()], ["bool", "int", "float", "list"])
            self.assertEqual(mapping[[1]].value, "list")
            dag.commit(mapping)
        for node in (mapping, members):
            with self.assertRaises(ValueError):
                _ = node.value
            self.assertEqual(len(node), 4)
            traversed = list(node)
            self.assertEqual(len(traversed), 4)
            self.assertEqual({type(item.value) for item in traversed}, {bool, int, float, list})
            self.assertEqual(len(set(traversed)), 4)  # identity, never datum/Python equality
        self.assertEqual(mapping[True].value, "bool")
        self.assertEqual(mapping[1].value, "int")
        self.assertEqual(mapping[1.0].value, "float")
        self.assertEqual(mapping[[1]].value, "list")
        self.assertEqual(len(list(mapping.keys())), 4)
        self.assertEqual(len(list(mapping.items())), 4)
        with self.assertRaises(dml.NotFoundError):
            mapping[False]
        self.check_integrity()

    def test_native_authored_collections_are_lossless_without_writes(self):
        with self.repo._transaction(write=True) as tx:
            truth = datum(tx, core.DATUM_BOOL, True)
            one = datum(tx, core.DATUM_I64, 1)
            unhashable = datum(tx, core.DATUM_LIST, (one,))
            mapping = put(tx, core.REC_NODE, datum(tx, core.DATUM_MAP,
                                                  ((truth, one), (one, truth), (unhashable, one))))
            members = put(tx, core.REC_NODE, datum(tx, core.DATUM_SET, (truth, one, unhashable)))
        before = stats(self.repo)
        mapping, members = dml.Node(self.repo, mapping), dml.Node(self.repo, members)
        for node in (mapping, members):
            with self.assertRaises(ValueError):
                _ = node.value
            self.assertEqual(len(list(node)), 3)
        self.assertEqual(len(list(mapping.items())), 3)
        self.assertEqual(mapping[[1]].value, 1)
        self.assertEqual(mapping[True].value, 1)
        self.assertIs(mapping[1].value, True)
        self.assertEqual(stats(self.repo), before)

    def test_failed_members_preserve_control_flow_edges_and_gc_retention(self):
        self.repo.refs.heads["source"] = self.head
        with self.repo._transaction(write=True) as tx:
            payload = datum(tx, core.DATUM_MAP, tuple(
                (datum(tx, core.DATUM_STRING, key.encode()),
                 datum(tx, core.DATUM_STRING, value.encode()))
                for key, value in (("type", "builtins.ValueError"), ("message", "failed"),
                                   ("traceback", ""))))
            error_id = datum(tx, core.DATUM_ERROR, payload)
            error_node = put(tx, core.REC_NODE, core.NODE_ERROR, error_id)
            hidden = literal(tx, core.DATUM_STRING, b"before failure")
            failed_dag = put(tx, core.REC_DAG, error_node, b"hidden", hidden)
            tree = put(tx, core.REC_TREE, b"failed", failed_dag)
            commit = put(tx, core.REC_COMMIT, tree, self.head.id)
            core.txn_ref_update(tx, b"source", commit)
        failed = self.repo.refs.heads["source"]["failed"]
        expected = dml.Error("builtins.ValueError", "failed")
        with self.head.dag("batch") as dag:
            ok = dag.put("ok")
            sequence = dag.put([ok, failed])
            mapping = dag.put(dml.Map([("failed", failed), (failed, "key")]))
            members = dag.put(dml.Set([ok, failed]))
            literal_error = dag.put([expected])
            nested = dag.put([[failed]])
            self.assertEqual(sequence.value, ["ok", expected])
            self.assertEqual(sequence[0].value, "ok")
            self.assertEqual(literal_error[0].value, expected)
            self.assertIsNone(literal_error[0].error)
            projections = [sequence[1], mapping["failed"], nested[0][0],
                           next(node for node in members if node.error is not None),
                           next(node for node in mapping.keys() if node.error is not None)]
            for node in projections:
                self.assertEqual(node.error, expected)
                with self.assertRaises(dml.DagExecutionError):
                    _ = node.value
            dag["map"], dag["set"], dag["nested"] = mapping, members, nested
            dag["projected"] = projections[0]
            dag["prev"] = failed
            self.assertIs(dag.put(failed), failed)
            for duplicate in (dml.Set([failed, expected]),
                              dml.Map([(failed, 1), (expected, 2)])):
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put(duplicate)
            with self.assertRaises(dml.DagExecutionError):
                dag.commit(failed)
            with self.assertRaises(dml.DagExecutionError):
                dag.commit(projections[0])
            dag.commit(sequence)
        self.assertEqual(self.head["batch"].value, ["ok", expected])
        for node in (sequence[1], self.head["batch"][1], self.head["batch"].dag["projected"],
                     mapping["failed"], nested[0][0]):
            self.assertEqual(node.error, expected)
            self.assertIsNone(node.dag)
            with self.assertRaises(dml.DagExecutionError):
                _ = node.value
        self.assertEqual(mapping.value, {"failed": expected, expected: "key"})
        self.assertEqual(members.value, {"ok", expected})
        batch_dag_id = self.head["batch"].dag._id
        with self.repo._transaction() as tx:
            _, edges = operation(tx, sequence)
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, edges["member.1"]))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, failed_dag)
            _, literal_id, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, fields(tx, target)[0]))
            self.assertEqual(literal_id, error_id)
            _, batch_fields = fields(tx, batch_dag_id)
            self.assertEqual(batch_fields["prev"], edges["member.1"])
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(failed.dag["hidden"].value, "before failure")
        self.assertEqual(self.head["batch"].value, ["ok", expected])
        self.check_integrity()
        # Recovered provenance also survives nested ownerless projections.
        outside = self.head["batch"].dag["nested"][0][0]
        self.assertEqual(outside.error, expected)
        with self.head.dag("again") as dag:
            dag.commit([outside])
        with self.assertRaises(dml.DagExecutionError):
            _ = self.head["again"][0].value

    def test_canonical_duplicate_nodes_reject_immediately(self):
        with self.head.dag("source") as dag:
            dag.commit("é")
        whole = self.head["source"]
        with self.head.dag("duplicates") as dag:
            decomposed = dag.put("e\u0301")
            for value in (dml.Set([decomposed, whole]), dml.Set([decomposed, "é"]),
                          dml.Map([(decomposed, 1), (whole, 2)]),
                          dml.Map([(decomposed, 1), ("é", 2)])):
                with self.subTest(value=value), self.assertRaises(dml.InvalidArgumentError):
                    dag.put(value)
            colliding = dag.put(dml.Set([True, dag.put(1), 1.0]))
            with self.assertRaises(ValueError):
                _ = colliding.value
            self.assertEqual(len(list(colliding)), 3)
            dag.abort()
        self.assertEqual(len(self.repo.refs.index), 0)

    def test_canonical_duplicate_node_collection_datums_ignore_unordered_input_order(self):
        with self.head.dag("set-source") as dag:
            dag.commit(dml.Set([1, [2]]))
        set_node = self.head["set-source"]
        with self.head.dag("map-source") as dag:
            dag.commit(dml.Map([(1, "one"), ([2], "two")]))
        map_node = self.head["map-source"]
        with self.head.dag("duplicates") as dag:
            before = stats(self.repo)
            pairs = ((set_node, dml.Set([[2], 1])),
                     (map_node, dml.Map([([2], "two"), (1, "one")])))
            for node, raw in pairs:
                for value in (dml.Set([node, raw]), dml.Map([(node, 1), (raw, 2)])):
                    with self.assertRaises(dml.InvalidArgumentError):
                        dag.put(value)
            self.assertEqual(stats(self.repo), before)
            dag.abort()

    def test_active_list_map_set_projections_record_source_selector_edges(self):
        with self.head.dag("source") as dag:
            dag["map"] = dml.Map([([1], "x"), (True, "bool"), (1, "int")])
            dag["set"] = dml.Set([[1], True, 1])
            dag.commit([10, 20])
        source = self.head["source"]
        with self.head.dag("project") as dag:
            index = dag.put(-1)
            last = source[index]
            mapping, members = source.dag["map"], source.dag["set"]
            key = dag.put([1])
            found = mapping[key]
            map_keys = list(mapping)
            set_members = list(members)
            dag["last"], dag["found"] = last, found
            dag["keys"], dag["members"] = map_keys, set_members
            dag.commit(last)
        self.assertEqual(last.value, 20)
        self.assertEqual(found.value, "x")
        for node in [last, found, *map_keys, *set_members]:
            self.assertIsNone(node.dag)
            self.assertIsNone(node._owner)
        with self.repo._transaction() as tx:
            _, edge = operation(tx, last)
            self.assertEqual(edge["index"], index._id)
            _, map_edge = operation(tx, found)
            self.assertEqual(map_edge["key"], key._id)
            for member in set_members:
                _, edge = operation(tx, member)
                self.assertIn("key", edge)
                self.assertNotIn("index", edge)
        self.check_integrity()

    def test_outside_projection_read_only_and_later_binding_retains_source(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("original") as dag:
            dag["hidden"] = "full boundary"
            dag.commit([["chosen", "other"]])
        before = stats(self.repo)
        source_node = source["original"]
        outside = source_node[0][0]
        self.assertEqual(outside.value, "chosen")
        self.assertIsNone(outside.dag)
        self.assertEqual(stats(self.repo), before)
        with self.head.dag("destination") as dag:
            self.assertIs(dag.put(outside), outside)
            dag.commit(outside)
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(self.head["destination"].value, "chosen")
        # Prove the source's unselected binding, not just selected datum, survived.
        self.assertEqual(source_node.dag["hidden"].value, "full boundary")
        self.check_integrity()

    def test_cross_branch_map_key_value_and_set_member_keep_whole_source_dags(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("key") as dag:
            dag["hidden"] = "key boundary"
            dag.commit([1])
        with source.dag("value") as dag:
            dag["hidden"] = "value boundary"
            dag.commit("chosen")
        key, value = source["key"], source["value"]
        with self.head.dag("retained") as dag:
            mapping = dag.put(dml.Map([(key, value)]))
            members = dag.put(dml.Set([key]))
            projected_key = next(iter(mapping))
            projected_member = next(iter(members))
            selected = mapping[key]
            dag.commit({"map": selected, "key": projected_key, "set": projected_member})
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(self.head["retained"].value,
                         {"map": "chosen", "key": [1], "set": [1]})
        self.assertEqual(key.dag["hidden"].value, "key boundary")
        self.assertEqual(value.dag["hidden"].value, "value boundary")
        self.assertIsNone(mapping.dag)
        self.assertIsNone(members.dag)
        self.assertIsNone(projected_key.dag)
        self.assertIsNone(projected_member.dag)
        self.check_integrity()

    def test_unretained_outside_projection_observes_gc_and_close(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("temporary") as dag:
            dag.commit([1])
        projected = source["temporary"][0]
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        for read in (lambda: projected.value, lambda: projected.dag):
            with self.assertRaises(dml.NotFoundError):
                read()
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            _ = projected.value

    def test_lazy_projections_survive_abort_and_restore_nested_context(self):
        from daggerml._porcelain_nodes import _ACTIVE_BUILDER
        with self.head.dag("literal") as dag:
            dag.commit([1, 2])
        source = self.head["literal"]
        with self.head.dag("outer") as outer:
            persisted = outer.put([3, 4])
            with self.head.dag("inner") as inner:
                self.assertEqual(persisted[0].value, 3)
                projected = source[0]
                self.assertIsNone(projected._owner)
                self.assertIsNone(projected._id)
                self.assertIs(_ACTIVE_BUILDER.get(), inner)
                inner.abort()
            self.assertEqual(projected.value, 1)
            self.assertIs(_ACTIVE_BUILDER.get(), outer)
            restored = source[1]
            outer.abort()
        self.assertEqual(restored.value, 2)
        self.assertIsNone(_ACTIVE_BUILDER.get())
        # A sealed nested context still shadows its outer until __exit__.
        self.repo.refs.heads["other"] = self.head
        with self.head.dag("suspended") as outer:
            with self.repo.refs.heads["other"].dag("inner") as inner:
                inner.commit(0)
                self.assertIsNone(source[0]._id)
                self.assertIs(_ACTIVE_BUILDER.get(), inner)
            self.assertIs(_ACTIVE_BUILDER.get(), outer)
            outer.abort()

    def test_nested_foreign_nodes_reject_but_aborted_persisted_nodes_work(self):
        with self.head.dag("aborted") as dag:
            persisted = dag.put(1)
            dag.abort()
        with dml.open(Path(self.directory.name) / "foreign", create=True) as repo:
            with repo.refs.heads["main"].dag("x") as dag:
                dag.commit([1])
            foreign = repo.refs.heads["main"]["x"]
            with self.head.dag("local") as dag:
                with self.assertRaises(dml.InvalidArgumentError):
                    dag.put([foreign])
                local = dag.put({1: 2})
                with self.assertRaises(dml.InvalidArgumentError):
                    local[foreign]
                self.assertEqual(local[persisted].value, 2)
                dag.commit({"nested": [persisted]})

    def test_lazy_unpacking_flushes_in_one_real_write_transaction(self):
        with self.head.dag("source") as dag:
            dag["map"] = {str(index): index for index in range(32)}
            dag.commit(list(range(128)))
        source = self.head["source"]
        real_begin = core.txn_begin
        writes = []

        def counted(handle, flags):
            if flags == core.TXN_WRITE:
                writes.append(flags)
            return real_begin(handle, flags)

        for method in ("bind", "put", "commit"):
            with self.subTest(method=method):
                builder = self.head.dag(method)
                with patch.object(core, "txn_begin", counted):
                    before = len(writes)
                    projections = [*source]
                    pairs = list(source.dag["map"].items())
                    self.assertEqual(len(writes), before)
                    self.assertTrue(all(node._id is None for node in projections))
                    value = [projections, dml.Map(pairs)]
                    if method == "bind":
                        builder["expanded"] = value
                    elif method == "put":
                        result = builder.put(value)
                        self.assertEqual(len(result._id), 16)
                    else:
                        builder.commit(value)
                    self.assertEqual(len(writes), before + 1)
                    self.assertTrue(all(len(node._id) == 16 for node in projections))
                if method != "commit":
                    builder.abort()
        self.assertEqual(self.head["commit"].value,
                         [list(range(128)), {str(i): i for i in range(32)}])

    def test_wide_collection_and_projection_profiles_have_no_sixteen_item_cap(self):
        with self.head.dag("wide") as dag:
            members = [dag.put(index) for index in range(65)]
            source = dag.put(members)
            expanded = dag.put([*source])
            mapping = dag.put(dml.Map([(node, node) for node in members]))
            unordered = dag.put(dml.Set(members))
            dag["map"], dag["expanded"], dag["set"] = mapping, expanded, unordered
            dag.commit(source)
        self.assertEqual(self.head["wide"].value, list(range(65)))
        self.assertEqual(expanded.value, list(range(65)))
        self.assertIsNone(mapping.dag)
        self.assertEqual(len(list(mapping.items())), 65)
        self.assertIsNone(unordered.dag)
        self.assertEqual({node.value for node in unordered}, set(range(65)))
        with self.repo._transaction() as tx:
            _, bindings = operation(tx, source)
            self.assertEqual(len(bindings), 67)
            _, bindings = operation(tx, mapping)
            self.assertEqual(len(bindings), 132)
            _, bindings = operation(tx, unordered)
            self.assertEqual(len(bindings), 67)
        self.check_integrity()

    def test_native_profile_recognition_is_exact_and_tree_boundary_survives(self):
        with self.repo._transaction(write=True) as tx:
            one = literal(tx, core.DATUM_I64, 1)
            two = literal(tx, core.DATUM_I64, 2)
            _, one_datum, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, one))
            root = literal(tx, core.DATUM_LIST, (one_datum,))
            role = literal(tx, core.DATUM_STRING, b"dml-porcelain-list-v1")
            valid = put(tx, core.REC_DAG, root, b"role", role, b"value", root, b"member.0", one)
            malformed = [
                put(tx, core.REC_DAG, root, b"role", role, b"value", root),
                put(tx, core.REC_DAG, root, b"role", role, b"value", root, b"member.0", two),
                put(tx, core.REC_DAG, root, b"role", role, b"value", root,
                    b"member.0", one, b"extra", one),
                put(tx, core.REC_DAG, root, b"role", role, b"value", one, b"member.0", one),
                put(tx, core.REC_DAG, root, b"role", role, b"value", root, b"member.1", one),
            ]
            builtin = put(tx, core.REC_NODE, core.NODE_SUBDAG, valid)
            ordinary = [put(tx, core.REC_NODE, core.NODE_SUBDAG, identifier) for identifier in malformed]
            tree = put(tx, core.REC_TREE, b"profile-shaped", valid)
            commit = put(tx, core.REC_COMMIT, tree, self.head.id)
            core.txn_ref_update(tx, b"main", commit)
        self.assertIsNone(dml.Node(self.repo, builtin).dag)
        for identifier in ordinary:
            node = dml.Node(self.repo, identifier)
            self.assertIsInstance(node.dag, dml.Dag)
            self.assertEqual(node.value, [1])
        selected = self.repo.refs.heads["main"]["profile-shaped"]
        self.assertIsInstance(selected.dag, dml.Dag)
        self.assertEqual(selected.dag["member.0"].value, 1)
        self.assertEqual(selected.value, [1])

    def test_native_set_map_and_projection_profiles_validate_exact_values(self):
        with self.repo._transaction(write=True) as tx:
            one, two = literal(tx, core.DATUM_I64, 1), literal(tx, core.DATUM_I64, 2)
            _, first, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, one))
            _, second, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, two))
            sequence = literal(tx, core.DATUM_LIST, (first, second))
            members = literal(tx, core.DATUM_SET, (first, second))
            mapping = literal(tx, core.DATUM_MAP, ((first, second), (second, first)))
            minus_one = literal(tx, core.DATUM_I64, -1)
            truth = literal(tx, core.DATUM_BOOL, True)

            def profile(role, root, edges):
                role_node = literal(tx, core.DATUM_STRING, role.encode())
                identifier = put(tx, core.REC_DAG, root, b"role", role_node, b"value", root,
                                 *(part for name, node in edges for part in (name.encode(), node)))
                return put(tx, core.REC_NODE, core.NODE_SUBDAG, identifier)

            valid = [
                profile("dml-porcelain-set-v1", members, [("member.0", two), ("member.1", one)]),
                profile("dml-porcelain-map-v1", mapping,
                        [("key.0", two), ("item.0", one), ("key.1", one), ("item.1", two)]),
                profile("dml-porcelain-list-get-v1", two, [("container", sequence), ("index", minus_one)]),
                profile("dml-porcelain-set-get-v1", one, [("container", members), ("key", one)]),
                profile("dml-porcelain-map-get-v1", two, [("container", mapping), ("key", one)]),
                profile("dml-porcelain-map-key-v1", one, [("container", mapping), ("key", one)]),
            ]
            invalid = [
                profile("dml-porcelain-set-v1", members, [("member.0", one), ("member.1", one)]),
                profile("dml-porcelain-map-v1", mapping,
                        [("key.0", two), ("item.0", two), ("key.1", one), ("item.1", one)]),
                profile("dml-porcelain-list-get-v1", one, [("container", sequence), ("index", minus_one)]),
                profile("dml-porcelain-list-get-v1", one, [("container", sequence), ("index", truth)]),
                profile("dml-porcelain-set-get-v1", two, [("container", members), ("key", one)]),
                profile("dml-porcelain-map-get-v1", one, [("container", mapping), ("key", one)]),
                profile("dml-porcelain-map-key-v1", two, [("container", mapping), ("key", one)]),
            ]
        for identifier in valid:
            with self.subTest(valid=identifier):
                self.assertIsNone(dml.Node(self.repo, identifier).dag)
        for identifier in invalid:
            with self.subTest(invalid=identifier):
                self.assertIsInstance(dml.Node(self.repo, identifier).dag, dml.Dag)

    def test_exact_profile_with_unfinished_member_is_not_an_ordinary_dag(self):
        builder = self.head.dag("unfinished")
        try:
            unfinished = self.repo.refs.index[builder.index_name]["unfinished"]
            with self.repo._transaction(write=True) as tx:
                null = datum(tx, core.DATUM_NULL, None)
                root = literal(tx, core.DATUM_LIST, (null,))
                role = literal(tx, core.DATUM_STRING, b"dml-porcelain-list-v1")
                member = put(tx, core.REC_NODE, core.NODE_SUBDAG, unfinished.dag._id)
                profile = put(tx, core.REC_DAG, root, b"role", role, b"value", root,
                              b"member.0", member)
                source = dml.Node(self.repo, put(tx, core.REC_NODE, core.NODE_SUBDAG, profile))
            for query in (lambda: source.dag, source._operation, lambda: source[0]):
                with self.assertRaisesRegex(dml.InvalidStateError, "in progress"):
                    query()
        finally:
            builder.abort()

    def test_selection_resource_bounds_are_not_reported_as_index_errors(self):
        from daggerml._porcelain_datums import _encode
        from daggerml._porcelain_nodes import _select
        error = core.Error("invalid_bounds", 0, "selection packed record ceiling exceeded")
        error.stage, error.cause = "profile.bounds", "invalid_bounds"
        with patch.object(core, "profile_select", side_effect=error):
            with self.assertRaises(dml.InvalidArgumentError) as caught:
                _select(_encode([1]), _encode(0))
        self.assertEqual(caught.exception.status, "invalid_bounds")
        self.assertEqual(caught.exception.stage, "profile.bounds")

    def test_final_native_provenance_kind_avoids_selected_source_data_reread(self):
        expected = dml.Error("builtins.ValueError", "failed")
        with self.head.dag("failed") as dag:
            dag["hidden"] = "complete failed boundary"
            dag.fail(expected)
        failed = self.head["failed"]
        with self.head.dag("members") as dag:
            source = dag.put([failed, expected])
            dag.commit(source)
        with self.repo._transaction() as tx:
            _, edges = operation(tx, source)
            association = edges["member.0"]
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, association))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, failed.dag._id)
        before = stats(self.repo)
        reads = []
        real_data = dml.Node._data

        def observed(node, **options):
            if node._id == association:
                reads.append(node)
            return real_data(node, **options)

        with patch.object(dml.Node, "_data", observed):
            projected, literal_error = source[0], source[1]
        self.assertEqual(reads, [])
        self.assertEqual(projected._source._id, association)
        # The operation consumes copied metadata, not a newly seeded wrapper cache.
        self.assertEqual(projected._source._kind, core.NODE_LITERAL)
        self.assertEqual(projected.error, expected)
        with self.assertRaises(dml.DagExecutionError):
            _ = projected.value
        self.assertEqual(literal_error.value, expected)
        self.assertIsNone(literal_error.error)
        self.assertIsNone(projected.dag)
        self.assertEqual(stats(self.repo), before)
        self.check_integrity()

    def test_only_final_native_selector_supplies_failed_member_kind(self):
        from daggerml._porcelain_datums import _encode
        from daggerml._porcelain_profiles import PROJECTION_ROLES
        expected = dml.Error("builtins.ValueError", "nested failure")
        with self.head.dag("failed") as dag:
            dag.fail(expected)
        with self.head.dag("nested") as dag:
            nested = dag.put([[self.head["failed"]]])
            dag.commit(nested)
        selector = dml.Node._view(self.repo, _encode(0))
        role = PROJECTION_ROLES[core.DATUM_LIST]
        # Host topology has no recovered source shortcut: provenance must cross
        # one native collection with a selector still pending, then its member.
        host = dml.Node._view(self.repo, _encode([expected]),
                              (role, (("container", nested), ("index", selector))))
        observations = []
        real_provenance = core.profile_provenance

        def observed(*args):
            result = real_provenance(*args)
            observations.append((result["classification"], result["node_kind"]))
            return result

        with patch.object(core, "profile_provenance", observed):
            projected = host[0]
        self.assertEqual(observations, [("ordinary", core.NODE_LITERAL),
                                        ("failed", core.NODE_ERROR)])
        self.assertEqual(projected.error, expected)
        with self.assertRaises(dml.DagExecutionError):
            _ = projected.value
        self.check_integrity()

    def test_staged_member_source_fallback_refreshes_stale_wrapper_kind(self):
        expected = dml.Error("builtins.ValueError", "staged failure")
        with self.head.dag("failed") as dag:
            dag.fail(expected)
        failed = self.head["failed"]
        real_data = dml.Node._data
        reads = []

        def observed(node, **options):
            if node is failed:
                reads.append(options)
            return real_data(node, **options)

        with self.head.dag("staged") as builder:
            staged = builder._prepare([failed])
            self.assertIs(staged._owner, builder)
            self.assertIsNone(staged._id)
            failed._kind = core.NODE_LITERAL
            before = stats(self.repo)
            with patch.object(dml.Node, "_data", observed):
                projected = staged[0]
            self.assertEqual(reads, [{"allow_error": True}])
            self.assertEqual(projected.error, expected)
            with self.assertRaises(dml.DagExecutionError):
                _ = projected.value
            self.assertEqual(stats(self.repo), before)
            builder.abort()
        with self.assertRaises(dml.InvalidStateError):
            _ = projected.value

    def test_detached_projection_rejects_collected_source_when_member_survives(self):
        self.repo.refs.heads["source"] = self.head
        source_head = self.repo.refs.heads["source"]
        with source_head.dag("temporary") as dag:
            member = dag.put(7)
            dag["hidden"] = "unselected boundary"
            dag.commit([member])
        source = source_head["temporary"]
        projected = source[0]
        self.assertEqual(projected.value, 7)
        with self.head.dag("keep-member") as dag:
            dag.commit(member)
        del self.repo.refs.heads["source"]
        self.repo.gc()
        self.assertEqual(member.value, 7)
        self.assertEqual(self.head["keep-member"].value, 7)
        for read in (lambda: projected.value, lambda: projected.dag,
                     lambda: source[0]):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as builder:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                builder.put(projected)
            self.assertEqual(stats(self.repo), before)
            builder.abort()
        self.check_integrity()

    def test_projection_refreshes_persisted_selector_after_gc(self):
        with self.head.dag("source") as dag:
            member = dag.put(11)
            dag.commit([member, 22])
        source = self.head["source"]
        self.repo.refs.heads["selector"] = self.head
        selector_head = self.repo.refs.heads["selector"]
        with selector_head.dag("index") as dag:
            dag.commit(-1)
        selector = selector_head["index"]
        projected = source[selector]
        self.assertEqual(projected.value, 22)
        self.assertIsNone(projected.dag)
        del self.repo.refs.heads["selector"]
        self.repo.gc()
        self.assertEqual(source[-1].value, 22)
        for read in (lambda: projected.value, lambda: projected.dag,
                     lambda: source[selector]):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as builder:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                builder.put(projected)
            self.assertEqual(stats(self.repo), before)
            builder.abort()
        self.check_integrity()

    def test_completed_provenance_observation_does_not_pin_source_against_gc(self):
        from contextlib import contextmanager
        self.repo.refs.heads["source"] = self.head
        source_head = self.repo.refs.heads["source"]
        with source_head.dag("member") as dag:
            dag["hidden"] = "collect selected source boundary"
            dag.commit(7)
        member = source_head["member"]
        with source_head.dag("temporary") as dag:
            dag["hidden"] = "collect outer boundary"
            dag.commit([member])
        source = source_head["temporary"]
        with self.head.dag("keep-member") as dag:
            # Retain the same terminal datum/node, not its complete user DAG.
            dag.commit(7)
        real_provenance = core.profile_provenance
        real_transaction = self.repo._transaction
        state = {"pending": False, "collected": None}

        def observed(*args):
            result = real_provenance(*args)
            self.assertNotEqual(result["node_id"], bytes(16))
            state["pending"] = True
            return result

        @contextmanager
        def transaction(write=False):
            with real_transaction(write=write) as tx:
                yield tx
            if state["pending"]:
                # Only after the real provenance read transaction has closed.
                state["pending"] = False
                del self.repo.refs.heads["source"]
                state["collected"] = self.repo.gc()

        with patch.object(core, "profile_provenance", observed), \
                patch.object(self.repo, "_transaction", transaction):
            projected = source[0]
        self.assertGreater(state["collected"], 0)
        self.assertEqual(self.head["keep-member"].value, 7)
        for read in (lambda: projected.value, lambda: projected.dag):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as builder:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                builder.put(projected)
            self.assertEqual(stats(self.repo), before)
            builder.abort()
        self.check_integrity()

    def test_provenance_checks_incomplete_and_empty_before_kind_metadata(self):
        with self.head.dag("source") as dag:
            source = dag.put([1])
            dag.commit(source)
        real_provenance = core.profile_provenance

        def empty(*args):
            result = real_provenance(*args)
            self.assertEqual(result["classification"], "ordinary")
            self.assertEqual(result["node_id"], bytes(16))
            del result["node_kind"]
            return result

        with patch.object(core, "profile_provenance", empty):
            projected = source[0]
        self.assertIsNone(projected._source)
        self.assertEqual(projected.value, 1)

        def incomplete(*args):
            real_provenance(*args)
            return {"classification": "incomplete"}

        with patch.object(core, "profile_provenance", incomplete):
            with self.assertRaisesRegex(dml.InvalidStateError, "in progress"):
                source[0]
        self.check_integrity()

    def test_retained_native_provenance_resource_errors_propagate(self):
        with self.head.dag("source") as dag:
            member = dag.put(1)
            source = dag.put([member])
            dag.commit(source)
        error = core.Error("resource_error", 12, "profile scratch allocation failed")
        error.stage, error.cause = "profile.result", "out_of_memory"
        before = stats(self.repo)
        real_provenance = core.profile_provenance

        def fail_result(*args):
            real_provenance(*args)
            raise error

        with patch.object(core, "profile_provenance", fail_result):
            with self.assertRaises(dml.DmlError) as caught:
                source[0]
        self.assertEqual(caught.exception.status, "resource_error")
        self.assertEqual(caught.exception.stage, "profile.result")
        self.assertEqual(caught.exception.cause, "out_of_memory")
        self.assertEqual(caught.exception.native_code, 12)
        self.assertEqual(stats(self.repo), before)
        self.assertEqual(source[0].value, 1)
        self.check_integrity()

    def test_native_flush_revalidates_source_and_selector_after_plan_gc(self):
        for dependency in ("source", "selector"):
            with self.subTest(dependency=dependency):
                self.repo.refs.heads["detached"] = self.head
                detached = self.repo.refs.heads["detached"]
                if dependency == "source":
                    with detached.dag("temporary") as dag:
                        member = dag.put(7)
                        dag["hidden"] = "unselected source boundary"
                        dag.commit([member])
                    source, selector = detached["temporary"], 0
                    with self.head.dag("keep-member") as dag:
                        dag.commit(member)
                else:
                    with self.head.dag("stable-source") as dag:
                        member = dag.put(17)
                        dag.commit([member, 23])
                    source = self.head["stable-source"]
                    with detached.dag("index") as dag:
                        dag.commit(-1)
                    selector = detached["index"]
                projected = source[selector]
                self.assertEqual(projected.value, 7 if dependency == "source" else 23)
                with self.head.dag("reject-" + dependency) as builder:
                    real_plan = builder._plan_node
                    capture, wip, head_id = builder._capture, builder._wip_id, self.head.id
                    capture_info = core.author_capture_info(capture)
                    observed = {}

                    def collect_after_plan(node):
                        plan = real_plan(node)
                        del self.repo.refs.heads["detached"]
                        observed["removed"] = self.repo.gc()
                        observed["stats"] = stats(self.repo)
                        return plan

                    with patch.object(builder, "_plan_node", collect_after_plan):
                        with self.assertRaises(dml.NotFoundError):
                            builder.put(projected)
                    self.assertGreater(observed["removed"], 0)
                    self.assertEqual(stats(self.repo), observed["stats"])
                    self.assertEqual(self.head.id, head_id)
                    self.assertIs(builder._capture, capture)
                    self.assertEqual(core.author_capture_info(capture), capture_info)
                    self.assertEqual(builder._wip_id, wip)
                    self.assertEqual(self.repo.refs.index[builder.index_name].id, wip)
                    self.assertTrue(builder._active)
                    self.assertEqual(dict(builder), {})
                    self.assertIsNone(projected._id)
                    builder.abort()
                self.check_integrity()

    def test_deep_mixed_publication_and_read_only_projection_chain_are_iterative(self):
        depth = 1301
        with self.head.dag("deep") as dag:
            leaf = dag.put(7)
            value = leaf
            for _ in range(depth):
                value = [value]
            mixed = dag.put(value)
            dag.commit(mixed)
        decoded = mixed.value
        for _ in range(depth):
            decoded = decoded[0]
        self.assertEqual(decoded, 7)
        before = stats(self.repo)
        projected = mixed
        for _ in range(depth):
            projected = projected[0]
        self.assertEqual(projected.value, 7)
        self.assertIsNone(projected.dag)
        self.assertEqual(stats(self.repo), before)
        self.check_integrity()

    def test_index_errors_scalar_protocol_and_exact_key_kinds(self):
        with self.head.dag("x") as dag:
            source = dag.put([1, 2])
            self.assertEqual(source[-1].value, 2)
            for index in (True, 1.0, "0", slice(None)):
                with self.assertRaises((TypeError, dml.InvalidArgumentError)):
                    source[index]
            for index in (-3, 2):
                with self.assertRaises(IndexError):
                    source[index]
            scalar = dag.put(1)
            for operation in (lambda: scalar[0], lambda: iter(scalar), lambda: len(scalar),
                              lambda: scalar.items(), lambda: scalar.keys(), lambda: source.items()):
                with self.assertRaises(TypeError):
                    operation()
            dag.commit(source)
        self.assertTrue(callable(self.head.merge))


if __name__ == "__main__":
    unittest.main()

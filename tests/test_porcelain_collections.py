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


def member_source(node):
    role, links = node._operation()
    links = dict(links)
    selector = next(value for name, value in links.items() if name != "container")
    from daggerml._porcelain_profiles import MAP_KEY_ROLE
    return links["container"]._member_source(selector._data(), map_key=role == MAP_KEY_ROLE)[0]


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
            _, exported = fields(tx, greeting._dag_id)
            self.assertEqual(exported["c"], exported["alias"])
            _, members = operation(tx, collection)
            self.assertEqual(members["member.0"], first._id)
            self.assertEqual(members["member.2"], b._id)
            self.assertIn("role", members)
        self.check_integrity()

    def test_intrinsic_list_uri_node_roundtrip_and_canonical_member_edges(self):
        with self.head.dag("functions") as dag:
            dag.commit({"list": dml.Uri("dml://builtin/list")})
        listfy = self.head["functions"]["list"]
        self.assertEqual(listfy.value, dml.Uri("dml://builtin/list"))
        with self.head.dag("intrinsic") as dag:
            member = dag.put(1)
            result = listfy(member, 2, 3)
            self.assertIs(type(result._id), bytes)
            self.assertEqual(result.value, [1, 2, 3])
            self.assertIsNone(result.dag)
            canonical = dag.put([member, 2, 3])
            self.assertIs(dag.put(result), result)
            self.assertEqual(result._id, canonical._id)
            with self.repo._transaction() as tx:
                _, edges = operation(tx, result)
                self.assertEqual(set(edges), {"role", "value", "member.0", "member.1", "member.2"})
                self.assertEqual(edges["member.0"], member._id)
            self.assertEqual(dml.Node(self.repo, edges["role"]).value, "dml-porcelain-list-v1")
            dag.commit(result)
        self.assertEqual(self.head["intrinsic"].value, [1, 2, 3])
        self.check_integrity()

    def test_intrinsic_raw_and_empty_calls_remain_expressions_not_literal_puts(self):
        with self.head.dag("intrinsic") as dag:
            listfy = dag.put(dml.Uri("dml://builtin/list"))
            for arguments in ((), (1, 2, 3)):
                with self.subTest(arguments=arguments):
                    expression = listfy(*arguments)
                    literal_list = dag.put(list(arguments))
                    literal_tuple = dag.put(arguments)
                    self.assertEqual(expression.value, list(arguments))
                    self.assertIs(type(expression._id), bytes)
                    self.assertEqual(literal_list._id, literal_tuple._id)
                    dag.put(expression)
                    self.assertNotEqual(expression._id, literal_list._id)
                    with self.repo._transaction() as tx:
                        _, edges = operation(tx, expression)
                        self.assertEqual(len(edges), len(arguments) + 2)
                        view, _, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, literal_list._id))
                        self.assertEqual(core.object_view_info(view)[1], core.NODE_LITERAL)
            dag.commit(expression)
        self.check_integrity()

    def test_calls_and_projections_are_stored_before_return_and_inspection_is_read_only(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        real_begin, writes = core.txn_begin, []
        def counted(handle, mode):
            if mode == core.TXN_WRITE:
                writes.append(mode)
            return real_begin(handle, mode)
        with patch.object(core, "txn_begin", counted):
            outside = listfy(1, [2], {"key": 3})
            self.assertEqual(len(writes), 1)
            self.assertIs(type(outside._id), bytes)
            selected = outside[1]
            self.assertEqual(len(writes), 2)
            self.assertIs(type(selected._id), bytes)
            before = len(writes)
            self.assertEqual(outside.value[1][0], 2)
            self.assertIsNone(outside.error)
            self.assertIsNone(outside.dag)
            self.assertEqual(len(outside), 3)
            self.assertEqual(len(writes), before)
            members = list(outside)
            self.assertEqual(len(writes), before + 1)
            self.assertTrue(all(type(node._id) is bytes for node in members))
        self.assertEqual([node.value for node in members], [1, [2], {"key": 3}])
        with self.repo._transaction() as tx:
            _, edges = operation(tx, outside)
            self.assertNotIn("callee", edges)
            core.txn_get_object(tx, core.REC_NODE, selected._id)
        self.check_integrity()

    def test_intrinsic_dispatch_requires_the_exact_uri_and_positional_arguments(self):
        with self.head.dag("dispatch") as dag:
            for value in ("dml://builtin/list", b"dml://builtin/list", 1, [],
                          dml.Uri("dml://builtin/list/get"), dml.Uri("dml://builtin/list/"),
                          dml.Uri("dml://builtin/list?x=1"), dml.Uri("dml://builtin/other")):
                with self.subTest(value=value):
                    node = dag.put(value)
                    before = stats(self.repo)
                    with self.assertRaises(TypeError):
                        node(1)
                    self.assertEqual(stats(self.repo), before)
            listfy = dag.put(dml.Uri("dml://builtin/list"))
            before = stats(self.repo)
            with self.assertRaises(TypeError):
                listfy(value=1)
            cyclic = []
            cyclic.append(cyclic)
            for value in (object(), 1 << 63, cyclic):
                with self.subTest(value=type(value)), self.assertRaises(dml.InvalidArgumentError):
                    listfy(value)
            self.assertEqual(stats(self.repo), before)
            dag.abort()

    def test_intrinsic_arguments_snapshot_literals_and_preserve_failed_member_edges(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        with self.head.dag("failure") as dag:
            dag["hidden"] = "failed boundary"
            dag.fail("failure")
        failed = self.head["failure"]
        with self.assertRaises(dml.DagExecutionError):
            failed(1)
        mutable = [1]
        expression = listfy(mutable, failed, dml.Error("literal", "data"))
        mutable.append(2)
        self.assertEqual(expression.value, [[1], failed.error, dml.Error("literal", "data")])
        self.assertEqual(expression[1].error, failed.error)
        self.assertIsNone(expression[2].error)
        with self.assertRaises(dml.DagExecutionError):
            _ = expression[1].value
        with self.head.dag("retained") as dag:
            selected = expression[1]
            dag["expression"] = expression
            with self.assertRaises(dml.DagExecutionError):
                dag.commit(selected)
            dag.commit(expression)
        selected = self.head["retained"][1]
        self.assertEqual(selected.error, failed.error)
        with self.assertRaises(dml.DagExecutionError):
            _ = selected.value
        with self.repo._transaction() as tx:
            _, edges = operation(tx, expression)
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, edges["member.1"]))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, failed._dag_id)
        self.check_integrity()

    def test_intrinsic_nested_mixed_maps_sets_and_lists_keep_canonical_topology(self):
        with self.head.dag("nested-intrinsic") as dag:
            listfy = dag.put(dml.Uri("dml://builtin/list"))
            member = dag.put(7)
            arguments = ({"key": [member]}, dml.Set([member, 8]),
                         dml.Map([([member], member)]))
            expression = listfy(*arguments)
            self.assertEqual(expression[0]["key"][0].value, 7)
            self.assertEqual({node.value for node in expression[1]}, {7, 8})
            self.assertEqual(expression[2][[7]].value, 7)
            canonical = dag.put(list(arguments))
            dag.put(expression)
            self.assertEqual(expression._id, canonical._id)
            dag.commit(expression)
        self.assertEqual(self.head["nested-intrinsic"][0]["key"].value, [7])
        self.check_integrity()

    def test_intrinsic_stored_result_retains_whole_argument_boundaries(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("argument") as dag:
            dag["hidden"] = "whole source"
            dag.commit([[7, 8]])
        argument = source["argument"]
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        expression = self.head["function"](argument[0][0], argument)
        with self.head.dag("retained") as dag:
            dag.commit(expression)
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(expression.value, [7, [[7, 8]]])
        self.assertEqual(argument.dag["hidden"].value, "whole source")
        self.check_integrity()

    def test_detached_intrinsic_rejects_collected_identity_and_close(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("argument") as dag:
            dag.commit([7])
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        expression = listfy(source["argument"][0])
        self.assertEqual(expression.value, [7])
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        for read in (lambda: expression.value, lambda: expression.dag, lambda: expression[0]):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as dag:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                dag.put(expression)
            self.assertEqual(stats(self.repo), before)
            dag.abort()
        self.repo.close()
        for read in (lambda: expression.value, lambda: listfy(1)):
            with self.assertRaises(dml.InvalidStateError):
                read()

    def test_intrinsic_foreign_arguments_reject_without_writes(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        with dml.open(Path(self.directory.name) / "foreign", create=True) as foreign:
            with foreign.refs.heads["main"].dag("source") as dag:
                dag.commit(1)
            node = foreign.refs.heads["main"]["source"]
            before = stats(self.repo)
            for value in (node, [node], {"nested": node}, dml.Map([(node, 1)])):
                with self.subTest(value=type(value)), self.assertRaises(dml.InvalidArgumentError):
                    listfy(value)
            self.assertEqual(stats(self.repo), before)
        with self.head.dag("aborted") as dag:
            stored = dag.put(3)
            expression = listfy(stored)
            dag.abort()
        self.assertEqual(expression.value, [3])

    def test_nested_builder_context_retains_immediate_calls_and_restores_outer(self):
        from daggerml._porcelain_nodes import _ACTIVE_BUILDER
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        with self.head.dag("outer") as outer:
            member = outer.put(7)
            with self.head.dag("inner") as inner:
                expression = listfy(member, 8)
                selected = expression[0]
                self.assertTrue({expression._id, selected._id} <= inner._pins)
                self.assertNotIn(expression._id, outer._pins)
                inner.abort()
            self.assertIs(_ACTIVE_BUILDER.get(), outer)
            self.assertEqual(selected.value, 7)
            resumed = listfy(member)
            self.assertIn(resumed._id, outer._pins)
            self.repo.gc()
            with self.assertRaises(dml.NotFoundError):
                _ = expression.value
            self.assertEqual(resumed.value, [7])
            outer.abort()
        self.assertIsNone(_ACTIVE_BUILDER.get())

    def test_immediate_call_and_projection_conflicts_roll_back_without_result(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        expression = listfy(1, listfy(2))
        with self.head.dag("stale") as stale:
            with self.head.dag("advance") as dag:
                dag.commit(0)
            before, capture = stats(self.repo), stale._capture
            for author in (lambda: listfy(99), lambda: expression[0],
                           lambda: list(expression), lambda: stale.put(expression)):
                with self.assertRaises(dml.ConflictError):
                    author()
                self.assertEqual(stats(self.repo), before)
                self.assertIs(stale._capture, capture)
            stale.abort()
        self.assertEqual(expression.value, [1, [2]])
        self.check_integrity()

    def test_read_only_rejects_calls_and_every_projection_but_allows_inspection(self):
        with self.head.dag("function") as dag:
            dag["list"] = dml.Uri("dml://builtin/list")
            dag.commit({"list": [1, 2], "map": {"key": 3}, "set": dml.Set([1])})
        # Select retained binding references without creating projections.
        selected = self.head["function"]
        function_id = selected.dag["list"]._id
        path = Path(self.directory.name) / "repo"
        self.repo.close()
        self.repo = dml.open(path, read_only=True)
        node = self.repo.refs.heads["main"]["function"]
        listfy = dml.Node(self.repo, function_id)
        before = stats(self.repo)
        self.assertEqual(node.value["list"][0], 1)
        self.assertEqual(len(node), 3)
        self.assertIsNone(node.error)
        self.assertEqual(list(node.dag), ["list"])
        for author in (lambda: listfy(), lambda: listfy(1), lambda: node["list"],
                       lambda: iter(node), lambda: node.keys(), lambda: node.items()):
            with self.assertRaises(dml.InvalidStateError):
                author()
        self.assertEqual(stats(self.repo), before)

    def collection_functions(self):
        names = ("list", "set", "map", "list/get", "set/get", "map/get", "map/key",
                 "map/empty", "map/insert")
        with self.head.dag("functions") as dag:
            mapping = dag.put({name: dml.Uri("dml://builtin/" + name) for name in names})
            functions = {name: mapping[name] for name in names}
            for name, function in functions.items():
                dag[name.replace("/", "-")] = function
            dag.commit(mapping)
        return functions

    def test_remaining_intrinsic_constructors_match_mixed_profiles_losslessly(self):
        funcs = self.collection_functions()
        with self.head.dag("construct") as dag:
            truth = dag.put(True)
            pairs = ((truth, "bool"), (1, "int"), (1.0, "float"), ([1], "list"))
            mapping = funcs["map"](*pairs)
            members = funcs["set"](truth, 1, 1.0, [1])
            for expression, canonical in ((mapping, dag.put(dml.Map(pairs))),
                                          (members, dag.put(dml.Set([truth, 1, 1.0, [1]])))):
                self.assertIs(type(expression._id), bytes)
                with self.assertRaises(ValueError):
                    _ = expression.value
                self.assertEqual(len(expression), 4)
                self.assert_native_traversal(expression)
                dag.put(expression)
                self.assertEqual(expression._id, canonical._id)
                with self.repo._transaction() as tx:
                    _, edges = operation(tx, expression)
                    self.assertNotIn("callee", edges)
                    self.assertEqual(edges["key.0" if expression is mapping else "member.0"], truth._id)
            for key, expected in ((True, "bool"), (1, "int"), (1.0, "float"), ([1], "list")):
                self.assertEqual(funcs["map/get"](mapping, key).value, expected)
            empty = funcs["map/empty"]()
            plain_empty = funcs["map"]()
            for expression in (empty, plain_empty, funcs["set"]()):
                self.assertIs(type(expression._id), bytes)
                literal_empty = dag.put({} if expression._data().kind == core.DATUM_MAP else dml.Set([]))
                dag.put(expression)
                self.assertNotEqual(expression._id, literal_empty._id)
            self.assertEqual(empty._id, plain_empty._id)
            dag.commit(mapping)
        self.assertEqual(len(self.head["construct"]), 4)
        self.check_integrity()

    def test_remaining_intrinsic_map_list_node_pairs_keep_whole_pair_sources(self):
        funcs = self.collection_functions()
        with self.head.dag("pair") as dag:
            dag["hidden"] = "pair boundary"
            dag.commit([[1], [2]])
        pair = self.head["pair"]
        expression = funcs["map"](pair, (True, "bool"), (1, "int"))
        self.assertEqual(expression[[1]].value, [2])
        with self.head.dag("mapping") as dag:
            canonical = dag.put(dml.Map([(pair[0], pair[1]), (True, "bool"), (1, "int")]))
            dag.put(expression)
            self.assertEqual(expression._id, canonical._id)
            dag.commit(expression)
        self.assertEqual(self.head["mapping"][[1]].value, [2])
        self.assertEqual(pair.dag["hidden"].value, "pair boundary")
        self.check_integrity()

    def test_remaining_intrinsic_getters_match_porcelain_exact_ids_and_edges(self):
        funcs = self.collection_functions()
        with self.head.dag("projections") as dag:
            member = dag.put(7)
            sequence = dag.put([1, member])
            mapping = dag.put(dml.Map([([member], member), (True, "bool"), (1, "int")]))
            members = dag.put(dml.Set([[member], True, 1]))
            index, key = dag.put(-1), dag.put([7])
            set_member = next(node for node in members if node._data().kind == core.DATUM_LIST)
            map_key = next(node for node in mapping if node._data().kind == core.DATUM_LIST)
            cases = (("list/get", sequence, index, sequence[index]),
                     ("map/get", mapping, key, mapping[key]),
                     ("set/get", members, key, set_member),
                     ("map/key", mapping, key, map_key))
            for name, container, selector, canonical in cases:
                expression = funcs[name](container, selector)
                self.assertIs(type(expression._id), bytes)
                self.assertEqual(expression.value, canonical.value)
                dag.put(canonical)
                dag.put(expression)
                self.assertEqual(expression._id, canonical._id)
                with self.repo._transaction() as tx:
                    _, edges = operation(tx, expression)
                    self.assertEqual(set(edges), {"role", "value", "container",
                                                 "index" if name == "list/get" else "key"})
                    self.assertEqual(edges["container"], container._id)
                    self.assertEqual(edges["index" if name == "list/get" else "key"], selector._id)
            self.assertEqual(funcs["list/get"]([1, 2], -1).value, 2)
            self.assertEqual(funcs["map/get"](dml.Map([([member], 9)]), [7]).value, 9)
            self.assertEqual(funcs["set/get"](dml.Set([[1], True, 1]), [1]).value, [1])
            self.assertIs(funcs["map/key"](dml.Map([(True, 1), (1, 2)]), True).value, True)
            dag.commit(mapping)
        self.check_integrity()

    def test_remaining_intrinsic_insert_is_immutable_and_preserves_empty_boundary(self):
        funcs = self.collection_functions()
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("empty") as dag:
            dag["hidden"] = "original empty map"
            dag.commit({})
        original = source["empty"]
        expression = funcs["map/insert"](original, [1], [2])
        self.assertEqual(len(original), 0)
        self.assertEqual(expression[[1]].value, [2])
        with self.head.dag("inserted") as dag:
            dag.commit(expression)
        original_dag = original.dag._id
        with self.repo._transaction() as tx:
            _, edges = operation(tx, expression)
            self.assertEqual(set(edges), {"role", "value", "container", "key", "item"})
            _, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, edges["container"]))
            self.assertEqual(target, original_dag)
        self.assertEqual(dml.Node(self.repo, edges["role"]).value, "dml-porcelain-map-insert-v1")
        del self.repo.refs.heads["source"]
        self.repo.gc()
        self.assertEqual(original.dag["hidden"].value, "original empty map")
        restored = self.head["inserted"]
        self.assertEqual(restored[[1]].value, [2])
        updated = funcs["map/insert"](restored, True, 3)
        self.assertEqual(len(restored), 1)
        self.assertEqual(updated[True].value, 3)
        self.assertEqual(updated[[1]].value, [2])
        before = stats(self.repo)
        for key in ([1],):
            with self.assertRaises(dml.InvalidArgumentError):
                funcs["map/insert"](restored, key, 4)
        with self.assertRaises(dml.InvalidArgumentError):
            funcs["map/insert"]({"é": 1}, "e\u0301", 2)
        self.assertEqual(stats(self.repo), before)
        self.check_integrity()

    def test_remaining_intrinsic_failed_and_literal_error_provenance_nested(self):
        funcs = self.collection_functions()
        error = dml.Error("failure", "same datum, distinct control flow")
        with self.head.dag("failed") as dag:
            dag["hidden"] = "failed boundary"
            dag.fail(error)
        failed = self.head["failed"]
        expression = funcs["map/insert"](
            funcs["map"](("old", funcs["list"](failed)), ("literal", error)),
            failed, funcs["list"](failed))
        members = funcs["set"](failed, 1)

        def check(mapping, collection):
            selected = funcs["map/get"](mapping, error)
            nodes = (funcs["map/get"](mapping, "old")[0], selected[0],
                     funcs["map/key"](mapping, error), funcs["set/get"](collection, error))
            for node in nodes:
                self.assertEqual(node.error, error)
                with self.assertRaises(dml.DagExecutionError):
                    _ = node.value
            self.assertIsNone(funcs["map/get"](mapping, "literal").error)
            self.assertEqual(funcs["map/get"](mapping, "literal").value, error)

        check(expression, members)
        with self.head.dag("errors") as dag:
            dag["set"] = members
            dag.commit(expression)
        check(self.head["errors"], self.head["errors"].dag["set"])
        self.check_integrity()

    def test_raw_mixed_getter_operands_preserve_failure_and_literal_error(self):
        funcs = self.collection_functions()
        error = dml.Error("example.Failure", "same typed datum")
        with self.head.dag("failed") as dag:
            dag["hidden"] = "whole failure"
            dag.fail(error)
        failed = self.head["failed"]
        for name, args in (("list/get", ([failed], 0)),
                           ("set/get", (dml.Set([failed]), error)),
                           ("map/get", ({"x": failed}, "x")),
                           ("map/key", (dml.Map([(failed, 1)]), error))):
            with self.subTest(name=name):
                projected = funcs[name](*args)
                self.assertIs(type(projected._id), bytes)
                self.assertEqual(projected.error, error)
                with self.assertRaises(dml.DagExecutionError):
                    _ = projected.value
        for name, args in (("list/get", ([error], 0)),
                           ("set/get", (dml.Set([error]), error)),
                           ("map/get", ({"x": error}, "x")),
                           ("map/key", (dml.Map([(error, 1)]), error))):
            with self.subTest(name=name):
                projected = funcs[name](*args)
                self.assertIsNone(projected.error)
                self.assertEqual(projected.value, error)
        self.check_integrity()

    def test_immediate_authoring_result_conversion_failure_rolls_back_builder_and_detached(self):
        import daggerml._porcelain_builder as builders
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        with self.head.dag("guarded") as dag:
            before, capture, index = stats(self.repo), dag._capture, dag._wip_id
            with patch.object(builders, "frozenset", side_effect=MemoryError("pins"), create=True):
                with self.assertRaises(MemoryError):
                    listfy(987654321)
            self.assertEqual(stats(self.repo), before)
            self.assertIs(dag._capture, capture)
            self.assertEqual(dag._wip_id, index)
            self.assertEqual(self.repo.refs.index[dag.index_name].id, index)
            self.assertEqual(dict(dag), {})
            dag.abort()
        before = stats(self.repo)
        write = core.author_nodes_write
        def fail_after_write(tx, plan):
            write(tx, plan)
            raise MemoryError("converted result")
        with patch.object(core, "author_nodes_write", fail_after_write):
            with self.assertRaises(MemoryError):
                listfy(987654321)
        self.assertEqual(stats(self.repo), before)

    def test_foreign_top_context_does_not_retain_in_suspended_same_repo_builder(self):
        from daggerml._porcelain_nodes import _ACTIVE_BUILDER
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        with dml.open(Path(self.directory.name) / "other", create=True) as other:
            with self.head.dag("outer") as outer:
                with other.refs.heads["main"].dag("inner") as inner:
                    expression = listfy(321)
                    self.assertIs(_ACTIVE_BUILDER.get(), inner)
                    self.assertNotIn(expression._id, outer._pins)
                    self.assertEqual(expression.value, [321])
                    self.repo.gc()
                    with self.assertRaises(dml.NotFoundError):
                        _ = expression.value
                    inner.abort()
                resumed = listfy(654)
                self.assertIn(resumed._id, outer._pins)
                self.repo.gc()
                self.assertEqual(resumed.value, [654])
                outer.abort()

    def test_all_intrinsics_allocate_immediately_and_reject_read_only(self):
        funcs = self.collection_functions()
        real_begin, writes = core.txn_begin, []
        def counted(handle, mode):
            if mode == core.TXN_WRITE:
                writes.append(mode)
            return real_begin(handle, mode)
        with patch.object(core, "txn_begin", counted):
            mapping = funcs["map"](([1], funcs["set"](True, 1)))
            inserted = funcs["map/insert"](mapping, "new", funcs["list"](2, 3))
            selected = funcs["list/get"](funcs["map/get"](inserted, "new"), -1)
            self.assertEqual(len(writes), 6)
            self.assertEqual(selected.value, 3)
            self.assertIs(type(selected._id), bytes)
        with self.head.dag("consume") as dag:
            dag.commit(selected)
        ids = {name: func._id for name, func in funcs.items()}
        path = Path(self.directory.name) / "repo"
        self.repo.close()
        self.repo = dml.open(path, read_only=True)
        before = stats(self.repo)
        for name, args in (("list", ()), ("set", (1,)), ("map", ()),
                           ("map/empty", ()), ("map/insert", ({}, "k", 1)),
                           ("list/get", ([1], 0)), ("set/get", (dml.Set([1]), 1)),
                           ("map/get", ({"k": 1}, "k")), ("map/key", ({"k": 1}, "k"))):
            with self.subTest(name=name), self.assertRaises(dml.InvalidStateError):
                dml.Node(self.repo, ids[name])(*args)
        self.assertEqual(stats(self.repo), before)

    def test_remaining_intrinsic_invalid_operands_and_exact_dispatch_do_not_write(self):
        funcs = self.collection_functions()
        before = stats(self.repo)
        for name, args in (("list/get", ([],)), ("set/get", (dml.Set([]),)),
                           ("map/get", ({},)), ("map/key", ({},)),
                           ("map/insert", ({}, "key")), ("map/empty", (1,)),
                           ("map", (1,)), ("map", ((1, 2, 3),)), ("map", ({1: 2},)),
                           ("list/get", ({}, 0)), ("map/get", ([], 0)),
                           ("set/get", ([], 0)), ("map/key", ([], 0)),
                           ("map/insert", ([], "key", 1)), ("list/get", ([1], True))):
            with self.subTest(name=name, args=args), self.assertRaises(TypeError):
                funcs[name](*args)
        for name, args in (("map", (("é", 1), ("e\u0301", 2))),
                           ("set", ("é", "e\u0301")), ("set", (object(),)),
                           ("map/insert", ({}, "key", 1 << 63))):
            with self.subTest(name=name), self.assertRaises(dml.InvalidArgumentError):
                funcs[name](*args)
        for name, args in (("map/get", ({}, "absent")), ("map/key", ({}, "absent")),
                           ("set/get", (dml.Set([]), "absent"))):
            with self.assertRaises(dml.NotFoundError):
                funcs[name](*args)
        for index in (-3, 2):
            with self.assertRaises(IndexError):
                funcs["list/get"]([1, 2], index)
        for name in funcs:
            with self.assertRaises(TypeError):
                funcs[name](value=1)
        self.assertEqual(stats(self.repo), before)
        with self.head.dag("near") as dag:
            for uri in ("dml://builtin/set/", "dml://builtin/map?x=1", "dml://builtin/map/key#x"):
                with self.assertRaises(TypeError):
                    dag.put(dml.Uri(uri))()
            dag.abort()

    def test_remaining_intrinsic_sources_revalidate_without_retaining_callee(self):
        self.repo.refs.heads["callee"] = self.head
        callee = self.repo.refs.heads["callee"]
        with callee.dag("insert") as dag:
            dag["hidden"] = "not a dependency"
            dag.commit(dml.Uri("dml://builtin/map/insert"))
        function = callee["insert"]
        expression = function({}, "new", 1)
        with self.head.dag("keep-result") as dag:
            dag.commit(expression)
        del self.repo.refs.heads["callee"]
        self.repo.gc()
        self.assertEqual(expression.value, {"new": 1})
        with self.assertRaises(dml.NotFoundError):
            _ = function.value
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("map") as dag:
            dag.commit({})
        funcs = self.collection_functions()
        expired = funcs["map/insert"](source["map"], "new", 1)
        self.assertEqual(expired.value, {"new": 1})
        del self.repo.refs.heads["source"]
        self.repo.gc()
        for read in (lambda: expired.value, lambda: expired.dag, lambda: expired["new"]):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as dag:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                dag.put(expired)
            self.assertEqual(stats(self.repo), before)
            dag.abort()

    def test_foreign_operands_reject_and_stored_nodes_cross_nested_builders(self):
        funcs = self.collection_functions()
        with dml.open(Path(self.directory.name) / "foreign", create=True) as foreign:
            with foreign.refs.heads["main"].dag("source") as dag:
                node = dag.put(1)
                dag.commit(node)
            before = stats(self.repo)
            for name, args in (("set", (node,)), ("map", (("key", [node]),)),
                               ("map", (node,)), ("list/get", ([node], 0)),
                               ("map/get", ({}, node)), ("map/insert", ({}, "key", node))):
                with self.subTest(name=name), self.assertRaises(dml.InvalidArgumentError):
                    funcs[name](*args)
            self.assertEqual(stats(self.repo), before)
        with self.head.dag("owner") as owner:
            stored = owner.put({})
            with self.head.dag("inner") as inner:
                expression = funcs["map/insert"](stored, "key", 1)
                self.assertIn(expression._id, inner._pins)
                inner.abort()
            self.assertEqual(expression.value, {"key": 1})
            owner.abort()

    def test_stored_reads_use_lmdb_without_datum_or_plan_caches(self):
        funcs = self.collection_functions()
        expression = funcs["map"](("first", {"nested": [1]}))
        self.assertEqual(set(dml.Node.__slots__), {"_repo", "_id", "_dag_id"})
        with patch.object(core, "author_plan", wraps=core.author_plan) as plans, \
             patch.object(core, "profile_datums", wraps=core.profile_datums) as reads:
            first = expression.value
            first["first"]["nested"].append(2)
            self.assertEqual(expression.value, {"first": {"nested": [1]}})
            self.assertEqual(plans.call_count, 0)
            self.assertEqual(reads.call_count, 2)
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

    def test_native_authored_collection_traversal_stores_real_projections(self):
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
        self.assertGreater(stats(self.repo)["entries"], before["entries"])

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
            self.assertFalse(hasattr(node, "_owner"))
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

    def test_outside_projection_allocates_and_later_binding_retains_source(self):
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
        self.assertGreater(stats(self.repo)["entries"], before["entries"])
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

    def test_stored_projections_survive_abort_until_gc_and_restore_nested_context(self):
        from daggerml._porcelain_nodes import _ACTIVE_BUILDER
        with self.head.dag("literal") as dag:
            dag.commit([1, 2])
        source = self.head["literal"]
        with self.head.dag("outer") as outer:
            persisted = outer.put([3, 4])
            with self.head.dag("inner") as inner:
                self.assertEqual(persisted[0].value, 3)
                projected = source[0]
                self.assertFalse(hasattr(projected, "_owner"))
                self.assertIs(type(projected._id), bytes)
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
                self.assertIs(type(source[0]._id), bytes)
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

    def test_unpacking_and_items_each_author_one_atomic_native_batch(self):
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
                    self.assertEqual(len(writes), before + 2)
                    self.assertTrue(all(type(node._id) is bytes for node in projections))
                    value = [projections, dml.Map(pairs)]
                    if method == "bind":
                        builder["expanded"] = value
                    elif method == "put":
                        result = builder.put(value)
                        self.assertEqual(len(result._id), 16)
                    else:
                        builder.commit(value)
                    self.assertEqual(len(writes), before + 3)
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
                member = put(tx, core.REC_NODE, core.NODE_SUBDAG, unfinished._dag_id)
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
            self.assertEqual(target, failed._dag_id)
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
        self.assertEqual(member_source(projected)._id, association)
        # The operation consumes copied metadata, not a newly seeded wrapper cache.
        self.assertEqual(member_source(projected)._resolved()[0], core.NODE_ERROR)
        self.assertEqual(projected.error, expected)
        with self.assertRaises(dml.DagExecutionError):
            _ = projected.value
        self.assertEqual(literal_error.value, expected)
        self.assertIsNone(literal_error.error)
        self.assertIsNone(projected.dag)
        self.assertGreater(stats(self.repo)["entries"], before["entries"])
        self.check_integrity()

    def test_nested_projection_uses_exact_failed_source_kind(self):
        with self.head.dag("failure") as dag:
            dag.fail("nested")
        failed = self.head["failure"]
        with self.head.dag("nested") as dag:
            container = dag.put([[failed, failed.error]])
            selected = container[0]
            actual, literal_error = list(selected)
            self.assertEqual(actual.error, failed.error)
            with self.assertRaises(dml.DagExecutionError):
                _ = actual.value
            self.assertIsNone(literal_error.error)
            self.assertEqual(literal_error.value, failed.error)
            dag.commit(container)

    def test_no_staged_public_nodes_escape_an_operation(self):
        with self.head.dag("values") as dag:
            a = dag.put(7)
            expression = dag.put([[a], {"x": a}])
            selected = expression[0][0]
            for node in (a, expression, selected):
                self.assertIs(type(node._id), bytes)
                self.assertFalse(hasattr(node, "_datum"))
                self.assertFalse(hasattr(node, "_op"))
                self.assertFalse(hasattr(node, "_owner"))
            dag.commit(expression)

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

    def test_provenance_observation_does_not_pin_or_recreate_detached_node(self):
        with self.head.dag("source") as dag:
            dag.commit([42])
        source = self.head["source"]
        selected = source[0]
        identifier = selected._id
        self.assertEqual(selected.value, 42)
        self.assertEqual(selected.value, 42)
        self.assertGreater(self.repo.gc(), 0)
        # Source and datum are retained, only the projection was detached.
        self.assertEqual(source.value, [42])
        surviving_datum = source._data().members[0].key
        with self.repo._transaction() as tx:
            core.txn_get_datum(tx, surviving_datum)
        for read in (lambda: selected.value, lambda: selected.error, lambda: selected.dag):
            with self.assertRaises(dml.NotFoundError):
                read()
        self.assertEqual(selected._id, identifier)
        replacement = source[0]
        self.assertEqual(replacement._id, identifier)
        self.assertEqual(replacement.value, 42)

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
        self.assertIsNone(member_source(projected))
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
                    self.assertIs(type(projected._id), bytes)
                    builder.abort()
                self.check_integrity()

    def test_deep_mixed_authoring_and_inspection_are_iterative(self):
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
        self.assertIs(type(mixed.value[0]), list)
        self.assertEqual(stats(self.repo), before)
        projected = mixed[0]
        decoded = projected.value
        for _ in range(depth - 1):
            decoded = decoded[0]
        self.assertEqual(decoded, 7)
        self.assertIsNone(projected.dag)
        self.assertIs(type(projected._id), bytes)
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

    def assert_native_traversal(self, node):
        """Compare lossless traversal with native packed order, not host equality."""
        data = node._data()
        expected = core.datum_members(data._native_packed)

        def identity(member):
            return member._data(allow_error=True).key

        if data.kind == core.DATUM_MAP:
            keys = [key for key, _ in expected]
            self.assertEqual([identity(key) for key in node], keys)
            self.assertEqual([identity(key) for key in node.keys()], keys)
            self.assertEqual([(identity(key), identity(value)) for key, value in node.items()],
                             list(expected))
        else:
            self.assertEqual(data.kind, core.DATUM_SET)
            self.assertEqual([identity(member) for member in node], list(expected))
        return expected

    def test_intrinsic_raw_nested_map_set_traversal_follows_native_order(self):
        from daggerml._porcelain_datums import _encode

        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        key_values = ("alpha", "beta", True, 1, 1.0, [1])
        by_id = {_encode(value).key: value for value in key_values}
        native_order = core.datum_members(core.datum_encode(core.DATUM_SET, tuple(by_id)))
        # Deliberately oppose native order, including Python-equal and unhashable keys.
        keys = [by_id[identifier] for identifier in reversed(native_order)]
        mapping = dml.Map([(key, index) for index, key in enumerate(keys)])
        members = dml.Set(keys)
        nested = {"nested": [mapping, members]}
        expression = listfy(mapping, members, nested)
        before = stats(self.repo)

        def check(root):
            for map_node, set_node in ((root[0], root[1]),
                                       (root[2]["nested"][0], root[2]["nested"][1])):
                self.assertEqual([key for key, _ in self.assert_native_traversal(map_node)],
                                 list(native_order))
                self.assertEqual(self.assert_native_traversal(set_node), native_order)
                for node in (map_node, set_node):
                    with self.assertRaises(ValueError):
                        _ = node.value

        check(expression)
        self.assertGreater(stats(self.repo)["entries"], before["entries"])
        with self.head.dag("ordered") as dag:
            # The intrinsic outer LIST has ordinary collection-profile identity.
            canonical = dag.put([dag.put(mapping), dag.put(members), dag.put(nested)])
            dag.put(expression)
            self.assertEqual(expression._id, canonical._id)
            check(expression)
            dag.commit(expression)
        check(self.head["ordered"])
        self.check_integrity()
        self.repo.close()
        self.repo = dml.open(Path(self.directory.name) / "repo")
        self.head = self.repo.refs.heads["main"]
        check(self.head["ordered"])

    def test_intrinsic_mixed_map_set_native_order_keeps_source_boundaries(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("key") as dag:
            dag["hidden"] = "key boundary"
            dag.commit([1])
        with source.dag("value") as dag:
            dag["hidden"] = "value boundary"
            dag.commit("chosen")
        key, value = source["key"], source["value"]
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        raw_map = dml.Map([("z", 7), (key, value), (True, 8), (1, 9)])
        raw_set = dml.Set(["z", key, True, 1])
        expression = self.head["function"](raw_map, raw_set)
        mapping, members = expression[0], expression[1]
        before = stats(self.repo)
        expected_map = self.assert_native_traversal(mapping)
        expected_set = self.assert_native_traversal(members)
        chosen_key = next(node for node in mapping.keys() if node._data().key == key._data().key)
        chosen_member = next(node for node in members if node._data().key == key._data().key)
        selected = mapping[[1]]
        self.assertEqual(selected.value, "chosen")
        self.assertEqual(chosen_key.value, [1])
        self.assertEqual(chosen_member.value, [1])
        self.assertEqual(member_source(chosen_key)._id, key._id)
        self.assertEqual(member_source(chosen_member)._id, key._id)
        self.assertEqual(member_source(selected)._id, value._id)
        self.assertGreater(stats(self.repo)["entries"], before["entries"])
        with self.head.dag("retained") as dag:
            canonical = dag.put([raw_map, raw_set])
            dag.put(expression)
            self.assertEqual(expression._id, canonical._id)
            dag["key"], dag["member"], dag["selected"] = chosen_key, chosen_member, selected
            dag.commit(expression)
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        self.assertEqual(key.dag["hidden"].value, "key boundary")
        self.assertEqual(value.dag["hidden"].value, "value boundary")
        self.assertEqual(self.assert_native_traversal(self.head["retained"][0]), expected_map)
        self.assertEqual(self.assert_native_traversal(self.head["retained"][1]), expected_set)
        self.check_integrity()
        self.repo.close()
        self.repo = dml.open(Path(self.directory.name) / "repo")
        self.head = self.repo.refs.heads["main"]
        retained = self.head["retained"]
        self.assertEqual(self.assert_native_traversal(retained[0]), expected_map)
        self.assertEqual(self.assert_native_traversal(retained[1]), expected_set)
        self.assertEqual(retained.dag["key"].value, [1])
        self.assertEqual(retained.dag["member"].value, [1])
        self.assertEqual(retained.dag["selected"].value, "chosen")
        for name in ("key", "member", "selected"):
            self.assertIsNone(retained.dag[name].dag)

    def test_intrinsic_nested_chains_use_operation_local_plans_and_inspection_never_plans(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        for depth in (4, 8, 16, 32):
            with self.subTest(depth=depth), self.head.dag(f"depth{depth}") as dag:
                with patch.object(core, "author_plan", wraps=core.author_plan) as construction:
                    expression, expected = listfy(), []
                    for _ in range(depth):
                        expression, expected = listfy(expression), [expected]
                calls = construction.call_count
                rows = sum(len(call.args[0]) for call in construction.call_args_list)
                with patch.object(core, "author_plan", wraps=core.author_plan) as reads:
                    for _ in range(3):
                        self.assertEqual(expression.value, expected)
                    # Every decode is still a fresh, mutable host container.
                    expression.value.append("not cached")
                    self.assertEqual(expression.value, expected)
                with patch.object(core, "author_plan", wraps=core.author_plan) as materialization:
                    dag.commit(expression)
                self.assertEqual(self.head[f"depth{depth}"].value, expected)
                # Each operation validates conversion and copies its authoring
                # plan afresh; no plan survives on a returned Node or datum.
                self.assertLessEqual(calls, 2 * (depth + 1))
                self.assertLessEqual(rows, (depth + 1) * (depth + 2))
                self.assertEqual(reads.call_count, 0)
                self.assertEqual(materialization.call_count, 0)
        self.check_integrity()

    def test_shared_stored_inputs_preserve_exact_edges_and_fresh_values(self):
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        listfy = self.head["function"]
        raw = {"nested": [1, 2]}
        shared = listfy(raw)
        expression = listfy([raw, raw], shared, shared)
        raw["nested"].append(3)
        expected = [[{"nested": [1, 2]}, {"nested": [1, 2]}],
                    [{"nested": [1, 2]}], [{"nested": [1, 2]}]]
        self.assertEqual(expression.value, expected)
        changed = expression.value
        changed[0][0]["nested"].append(99)
        self.assertEqual(changed[0][1], {"nested": [1, 2]})
        self.assertEqual(expression.value, expected)
        with self.repo._transaction() as tx:
            _, edges = operation(tx, expression)
            self.assertEqual(edges["member.1"], shared._id)
            self.assertEqual(edges["member.2"], shared._id)
        with self.head.dag("shared") as dag:
            dag.commit(expression)
        self.check_integrity()

    def test_intrinsic_nested_maps_sets_reject_collected_stored_nodes(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("temporary") as dag:
            dag.commit([7])
        with self.head.dag("function") as dag:
            dag.commit(dml.Uri("dml://builtin/list"))
        selected = source["temporary"][0]
        expression = self.head["function"](
            dml.Map([("chosen", selected)]), dml.Set([selected, 8]))
        mapping, members = expression[0], expression[1]
        self.assertEqual(expression.value, [{"chosen": 7}, {7, 8}])
        self.assert_native_traversal(mapping)
        self.assert_native_traversal(members)
        del self.repo.refs.heads["source"]
        with self.repo._transaction(write=True) as tx:
            core.txn_collect_garbage(tx)
        for read in (lambda: expression.value, lambda: expression.dag,
                     lambda: len(expression), lambda: list(expression),
                     lambda: list(mapping.items()), lambda: list(members)):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as dag:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                dag.put(expression)
            self.assertEqual(stats(self.repo), before)
            self.assertIs(type(expression._id), bytes)
            dag.abort()
        self.check_integrity()
        self.repo.close()
        for read in (lambda: expression.value, lambda: list(mapping.keys()), lambda: list(members)):
            with self.assertRaises(dml.InvalidStateError):
                read()


class MultisetTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.path = Path(self.directory.name) / "repo"
        self.repo = dml.open(self.path, create=True)
        self.head = self.repo.refs.heads["main"]
        with self.head.dag("functions") as dag:
            dag.commit({"multiset": dml.Uri("dml://builtin/multiset"),
                        "list": dml.Uri("dml://builtin/list")})
        self.multiset = self.head["functions"]["multiset"]
        self.listfy = self.head["functions"]["list"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def identity(self, node):
        self.assertIs(type(node._id), bytes)
        return node._id

    def test_lossless_typed_repeated_unhashable_literal_and_fresh_values(self):
        original = dml.Multiset([True, 1, 1.0, 1, [2], [2], dml.Map([([3], "x")])])
        with self.head.dag("raw") as dag:
            node = dag.put(original)
            self.assertEqual(node._data().kind, core.DATUM_MULTISET)
            from daggerml.cli import _inspect
            datum_id = node._data().key.hex()
            with self.repo._transaction() as tx:
                inspected = _inspect(tx, "datum", datum_id)
                self.assertEqual(inspected["kind"], "multiset")
                self.assertEqual(len(inspected["value"]), 7)
                self.assertEqual(inspected["value"], sorted(inspected["value"]))
                view, _, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, node._id))
                self.assertEqual(core.object_view_info(view)[1], core.NODE_LITERAL)
            dag.commit(node)
        # A nested MAP with unhashable keys is intentionally still a lossy
        # Python MAP projection. Node traversal, including all occurrences, is lossless.
        projected = list(node)
        self.assertEqual(len(projected), 7)
        self.assertEqual(sum(child._data().kind == core.DATUM_I64 for child in projected), 2)
        mapped = next(child for child in projected if child._data().kind == core.DATUM_MAP)
        self.assertEqual([(key.value, value.value) for key, value in mapped.items()], [([3], "x")])
        with self.assertRaises(ValueError):
            _ = node.value
        with self.head.dag("simple") as dag:
            dag.commit(dml.Multiset([True, 1, 1.0, 1, [2], [2]]))
        simple = self.head["simple"]
        first = simple.value
        self.assertIs(type(first), dml.Multiset)
        self.assertEqual(first, dml.Multiset([[2], 1, 1.0, True, [2], 1]))
        self.assertNotEqual(dml.Multiset([True]), dml.Multiset([1]))
        self.assertNotEqual(dml.Multiset([1, 1]), dml.Multiset([1]))
        next(item for item in first if type(item) is list).append(99)
        self.assertEqual(simple.value, dml.Multiset([True, 1, 1.0, 1, [2], [2]]))
        self.assertEqual(len(simple), 6)
        for invalid in (0, -1, True, slice(None)):
            with self.assertRaises(TypeError):
                _ = simple[invalid]
        with self.assertRaises(dml.InvalidArgumentError):
            dml.Multiset(1)
        with self.assertRaises(TypeError):
            hash(first)

    def test_acceptance_identity_classes_independent_sources_and_literal_calls(self):
        with self.head.dag("a") as dag:
            dag["hidden"] = "a"
            dag.commit(42)
        with self.head.dag("b") as dag:
            dag["hidden"] = "b"
            dag.commit(42)
        with self.head.dag("matrix") as dag:
            a, b = dag.put(self.head["a"]), dag.put(self.head["b"])
            self.assertNotEqual(a._id, b._id)
            expressions = [self.multiset(a, b), self.multiset(b, a), self.multiset(a, a),
                           self.multiset(b, b), self.multiset(a)]
            identities = [self.identity(node) for node in expressions]
            for expression in expressions:
                dag.put(expression)
            self.assertEqual(identities, [node._id for node in expressions])
            self.assertEqual(expressions[0]._id, expressions[1]._id)
            self.assertEqual(len({node._id for node in expressions}), 4)
            self.assertEqual(len({node._data().key for node in expressions[:4]}), 1)
            self.assertNotEqual(expressions[0]._data().key, expressions[4]._data().key)
            self.assertEqual(dag.put(dml.Multiset([b, a]))._id, expressions[0]._id)
            for expression in expressions:
                with self.repo._transaction() as tx:
                    _, edges = operation(tx, expression)
                sources = [edges[f"member.{i}"] for i in range(len(expression))]
                self.assertEqual(sources, sorted(sources))
            for args in ((), (1, 1, [2])):
                call = self.multiset(*args)
                self.assertEqual(call.value, dml.Multiset(args))
                raw = dag.put(dml.Multiset(args))
                dag.put(call)
                self.assertNotEqual(raw._id, call._id)
            dag.commit(expressions[0])
        self.assertEqual(self.head["matrix"].value, dml.Multiset([42, 42]))
        self.assertEqual(self.repo.check().invalid_objects, 0)

    def test_stored_occurrence_order_stable_on_alias_nested_and_reopen(self):
        # Both sources are stored projections, with identical typed values but
        # different full Node identities. Deliberately reverse argument order.
        a = self.listfy(42)[0]
        b = self.listfy(self.listfy(42))[0][0]
        left = self.multiset(b, a, b)
        right = self.multiset(a, b, b)
        expected_ids = sorted([self.identity(a), self.identity(b), self.identity(b)])
        before = stats(self.repo)
        first = list(left)
        self.assertEqual([self.identity(member_source(node)) for node in first], expected_ids)
        self.assertEqual([self.identity(member_source(node)) for node in list(right)], expected_ids)
        self.assertGreater(stats(self.repo)["entries"], before["entries"])
        self.assertTrue(all(type(node._id) is bytes for node in (a, b, left, right)))
        projected_ids = [self.identity(node) for node in first]
        with self.head.dag("nested") as dag:
            dag["bag"] = left
            dag["alias"] = left
            nested = self.listfy({"bag": left})[0]["bag"]
            selected = list(nested)
            self.assertEqual([self.identity(member_source(node)) for node in selected], expected_ids)
            dag["selected"] = list(first)
            dag.commit(nested)
        self.assertEqual([self.identity(node) for node in list(left)], projected_ids)
        self.repo.close()
        self.repo = dml.open(self.path)
        self.head = self.repo.refs.heads["main"]
        bag = self.head["nested"].dag["bag"]
        alias = self.head["nested"].dag["alias"]
        self.assertEqual(bag._id, alias._id)
        self.assertEqual([self.identity(member_source(node)) for node in list(bag)], expected_ids)
        self.assertEqual([self.identity(node) for node in list(bag)], projected_ids)
        self.assertEqual([self.identity(member_source(node)) for node in list(self.head["nested"])], expected_ids)

    def test_occurrence_primary_datum_order_not_source_order_and_literal_no_source(self):
        a, b = self.listfy("z")[0], self.listfy("a")[0]
        expression = self.multiset(b, a, a, True, 1)
        expected = sorted(tuple(node for _, node in expression._operation()[1]),
                          key=lambda node: (node._data().key, self.identity(node)))
        selected = list(expression)
        self.assertEqual([self.identity(member_source(node)) for node in selected],
                         [self.identity(node) for node in expected])
        with self.head.dag("literal") as dag:
            literal_bag = dag.put(dml.Multiset([42, 42]))
            self.assertTrue(all(member_source(node) is None for node in literal_bag))
            dag.commit(literal_bag)

    def test_failed_source_and_equal_literal_error_remain_distinct(self):
        error = dml.Error("builtins.ValueError", "same datum")
        with self.head.dag("failure") as dag:
            dag["hidden"] = "preserve failed boundary"
            dag.fail(error)
        failed = self.head["failure"]
        expression = self.multiset(failed, error, failed)
        expected_sources = sorted([self.identity(failed), self.identity(failed),
                                   next(node._id for _, node in expression._operation()[1] if node.error is None)])
        before = list(expression)
        self.assertEqual([self.identity(member_source(node)) for node in before], expected_sources)
        self.assertEqual(sum(node.error is not None for node in before), 2)
        for node in before:
            if node.error is not None:
                with self.assertRaises(dml.DagExecutionError):
                    _ = node.value
            else:
                self.assertEqual(node.value, error)
        with self.head.dag("errors") as dag:
            dag.commit(self.listfy(expression)[0])
        after = list(self.head["errors"])
        self.assertEqual([self.identity(member_source(node)) for node in after], expected_sources)
        self.assertEqual(sum(node.error is not None for node in after), 2)
        self.assertEqual(self.head["errors"].value, dml.Multiset([error, error, error]))

    def test_multiset_iteration_batches_and_read_only_inspection_never_authors(self):
        a, b = self.listfy(42)[0], self.listfy(self.listfy(42))[0][0]
        expression = self.multiset(a, b)
        with patch.object(core, "profile_members", wraps=core.profile_members) as members, \
             patch.object(core, "profile_provenance", wraps=core.profile_provenance) as single, \
             patch.object(core, "author_nodes_write", wraps=core.author_nodes_write) as writes:
            selected = list(expression)
        self.assertEqual([node.value for node in selected], [42, 42])
        self.assertEqual(members.call_count, 1)
        self.assertEqual(single.call_count, 0)
        self.assertEqual(writes.call_count, 1)
        with self.head.dag("saved") as dag:
            dag["multiset"] = self.multiset
            dag.commit(expression)
        self.repo.close()
        self.repo = dml.open(self.path, read_only=True)
        saved = self.repo.refs.heads["main"]["saved"]
        multiset = saved.dag["multiset"]
        before = stats(self.repo)
        self.assertEqual(saved.value, dml.Multiset([42, 42]))
        self.assertEqual(len(saved), 2)
        self.assertIsNone(saved.error)
        for author in (lambda: iter(saved), lambda: multiset(1, 1)):
            with self.assertRaises(dml.InvalidStateError):
                author()
        self.assertEqual(stats(self.repo), before)

    def test_stored_occurrences_do_not_resurrect_collected_dependencies(self):
        self.repo.refs.heads["temporary"] = self.head
        temporary = self.repo.refs.heads["temporary"]
        with temporary.dag("source") as dag:
            dag["hidden"] = "collect this whole source"
            dag.commit(42)
        source = temporary["source"]
        expression = self.multiset(source, source)
        selected = list(expression)[0]
        # The datum survives, but the source boundary and Python handles are not pins.
        with self.head.dag("keep-value") as dag:
            dag.commit(42)
        del self.repo.refs.heads["temporary"]
        self.assertGreater(self.repo.gc(), 0)
        for read in (lambda: expression.value, lambda: list(expression),
                     lambda: selected.value, lambda: selected.dag):
            with self.assertRaises(dml.NotFoundError):
                read()
        with self.head.dag("reject") as dag:
            before = stats(self.repo)
            with self.assertRaises(dml.NotFoundError):
                dag.put(selected)
            self.assertEqual(stats(self.repo), before)
            dag.abort()

    def test_native_flush_revalidates_stored_occurrence_after_plan_gc(self):
        self.repo.refs.heads["temporary"] = self.head
        temporary = self.repo.refs.heads["temporary"]
        with temporary.dag("source") as dag:
            dag["hidden"] = "collected after native plan creation"
            dag.commit(42)
        expression = self.multiset(temporary["source"], 42)
        selected = list(expression)[0]
        self.identity(selected)  # A Python handle is not a retention root.
        with self.head.dag("reject") as builder:
            real_plan = builder._plan_node
            original_capture, original_head = builder._capture, self.head.id
            observed = {}
            def collect_after_plan(node):
                plan = real_plan(node)
                del self.repo.refs.heads["temporary"]
                observed["removed"] = self.repo.gc()
                observed["stats"] = stats(self.repo)
                return plan
            with patch.object(builder, "_plan_node", collect_after_plan):
                with self.assertRaises(dml.NotFoundError):
                    builder.put(selected)
            self.assertGreater(observed["removed"], 0)
            self.assertEqual(stats(self.repo), observed["stats"])
            self.assertIs(builder._capture, original_capture)
            self.assertEqual(self.head.id, original_head)
            self.assertIs(type(selected._id), bytes)
            builder.abort()

    def test_stored_occurrence_retains_whole_container_and_transfers(self):
        self.repo.refs.heads["temporary"] = self.head
        temporary = self.repo.refs.heads["temporary"]
        for name in ("a", "b"):
            with temporary.dag(name) as dag:
                dag["hidden"] = name
                dag.commit(42)
        a, b = temporary["a"], temporary["b"]
        bag = self.multiset(a, b, a)
        selected = list(bag)[0]
        selected_source = member_source(selected)
        with self.head.dag("kept") as dag:
            dag.commit(selected)
        del self.repo.refs.heads["temporary"]
        self.repo.gc()
        self.assertEqual(selected_source.dag["hidden"].value, "a" if selected_source._id == a._id else "b")
        self.assertEqual(a.dag["hidden"].value, "a")
        self.assertEqual(b.dag["hidden"].value, "b")
        target_path = Path(self.directory.name) / "target"
        with dml.open(target_path, create=True, default_branch=None):
            pass
        self.repo.remotes["target"] = dml.FilesystemRemote(str(target_path))
        self.repo.remotes["target"].push(self.head)
        with dml.open(target_path) as target:
            transferred = target.refs.heads["main"]["kept"]
            self.assertEqual(transferred.value, 42)
            with target._transaction() as tx:
                projection = core.profile_operation(tx, core.REC_DAG, transferred._dag_id)
            retained = dml.Node(target, projection["bindings"]["container"])
            self.assertEqual(sorted(member_source(node).dag["hidden"].value for node in retained),
                             ["a", "a", "b"])
            self.assertEqual(target.check().invalid_objects, 0)


if __name__ == "__main__":
    unittest.main()

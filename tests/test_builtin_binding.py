"""Native builtin boundaries, immutable Python hydration and allocation cleanup."""

from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from daggerml import builtin, core
sys.path.insert(0, str(Path(__file__).resolve().parent))
import builtin_fixtures


LIMITS = (64, 16, 16, 16, 1048576)
SOURCES = (b"dml://source/builtin/map/empty/v1", b"dml://source/builtin/map/insert/v1",
           b"dml://source/builtin/map/get/v1", b"dml://source/builtin/list/get/v1")
FUNCS = (builtin.MAP_EMPTY, builtin.MAP_INSERT, builtin.MAP_GET, builtin.LIST_GET)


def fixture(repo):
    tx = core.txn_begin(repo, core.TXN_WRITE)
    bindings = tuple(builtin.put_binding(tx, source) for source in SOURCES)
    seven_packed = core.datum_encode(core.DATUM_I64, 7)
    seven_id = core.txn_put_datum(tx, seven_packed)
    list_packed = core.datum_encode(core.DATUM_LIST, (seven_id, seven_id))
    records = []
    with builtin.Recorder(tx) as recorder:
        seven = recorder.literal(core.DATUM_I64, 7)
        key = recorder.literal(core.DATUM_STRING, b"key")
        items = recorder.literal(core.DATUM_LIST, (seven_id, seven_id))
        empty_args = recorder.arguments()
        empty = recorder.call(FUNCS[0], bindings[0], empty_args)
        insert_args = recorder.arguments({b"key": key, b"map": empty, b"value": items})
        inserted = recorder.call(FUNCS[1], bindings[1], insert_args)
        get_args = recorder.arguments({b"key": key, b"map": inserted})
        selected = recorder.call(FUNCS[2], bindings[2], get_args)
        list_args = recorder.arguments({b"index": recorder.literal(core.DATUM_I64, 1), b"list": selected})
        item = recorder.call(FUNCS[3], bindings[3], list_args)
        for func, binding, args, result in zip(FUNCS, bindings,
                (empty_args, insert_args, get_args, list_args), (empty, inserted, selected, item)):
            records.append((func, binding, recorder.dag(args), recorder.dag(result)))
        returned = recorder.dag(recorder.returned(item, inputs=empty_args))
        trace = recorder.trace()
    core.txn_commit(tx)
    key_id = core.datum_id(core.datum_encode(core.DATUM_STRING, b"key"))
    list_id = core.datum_id(list_packed)
    packed = (core.datum_encode(core.DATUM_MAP, ()),
              core.datum_encode(core.DATUM_MAP, ((key_id, list_id),)), list_packed, seven_packed)
    return records, returned, trace, packed


class BuiltinBindingTests(unittest.TestCase):
    def setUp(self):
        self.directory = TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.repo = core.repo_open(str(Path(self.directory.name) / "repo"), True)
        self.addCleanup(core.repo_close, self.repo)
        self.records, self.returned, self.trace, self.packed = fixture(self.repo)

    def test_every_handler_native_generic_and_python_parity(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        descriptions = []
        for (func, binding, arguments, dag), expected in zip(self.records, self.packed):
            core.builtin_supports(func, builtin.inspect_binding(tx, binding).source_uri)
            graph = core.builtin_inspect(tx, dag)
            row = next(row for row in graph["profiles"] if row["dag"] == dag)
            self.assertEqual((row["role"], row["datum"], row["packed"]),
                             ("operation", core.datum_id(expected), expected))
            description = builtin.Inspector(tx).operation(dag)
            self.assertEqual(description.datum, core.datum_id(expected))
            self.assertEqual(description.value, builtin.Datum(*reversed(core.datum_decode(expected))))
            self.assertEqual((description.func_uri, description.binding.dag, description.arguments.dag),
                             (func, binding, arguments))
            descriptions.append(description)
        core.txn_abort(tx)
        for (func, binding, arguments, dag), expected in zip(self.records, self.packed):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            evaluated = core.builtin_evaluate(tx, func, binding, arguments)
            recomputed = core.builtin_recompute(tx, dag)
            self.assertEqual(evaluated, recomputed)
            self.assertEqual((evaluated["packed"], evaluated["node_kind"]), (expected, core.NODE_LITERAL))
            core.txn_commit(tx)
        self.assertEqual(descriptions[-1].value.as_i64(), 7)
        with self.assertRaises(AttributeError):
            descriptions[-1].datum = bytes(16)

    def test_inspector_only_hydrates_native_graph_and_never_authors(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        inspect_native = core.builtin_inspect
        with patch.object(core, "builtin_inspect", wraps=inspect_native) as inspected:
            with patch.object(core, "txn_lookup_node", side_effect=AssertionError("Python profile policy")), \
                 patch.object(core, "txn_get_datum", side_effect=AssertionError("Python scalar policy")), \
                 patch.object(core, "builtin_evaluate", side_effect=AssertionError("inspection authored")), \
                 patch.object(core, "builtin_recompute", side_effect=AssertionError("inspection authored")):
                copied = builtin.Inspector(tx).returned(self.returned)
            self.assertEqual(inspected.call_count, 1)
        self.assertEqual(len(copied.trace), 4)
        self.assertEqual(copied.returned.value.as_i64(), 7)
        with self.assertRaises(builtin.BuiltinError):
            builtin.Inspector(tx).node(self.trace)
        core.txn_abort(tx)
        self.assertEqual(copied.returned.value.as_i64(), 7)

    def test_every_explicit_budget_and_shared_prior_set(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        for index, root, value in ((0, self.returned, 1), (1, self.records[2][3], 0),
                                   (2, self.records[1][2], 0), (3, self.trace, 0),
                                   (4, self.returned, 1)):
            limits = list(LIMITS); limits[index] = value
            with self.subTest(index=index), self.assertRaises(core.Error) as failure:
                core.builtin_inspect(tx, root, (), tuple(limits))
            self.assertEqual(failure.exception.args[0], "invalid_bounds")
        graph = core.builtin_inspect(tx, self.returned)
        repeated = core.builtin_inspect(tx, self.returned, graph["reached"],
                                       (len(graph["reached"]), *LIMITS[1:]))
        self.assertEqual(set(repeated["reached"]), set(graph["reached"]))
        with self.assertRaises(core.Error) as failure:
            core.builtin_inspect(tx, self.returned, (bytes(16),),
                                 (len(graph["reached"]), *LIMITS[1:]))
        self.assertEqual(failure.exception.args[0], "invalid_bounds")
        core.txn_abort(tx)

    def test_unsupported_execution_and_wrong_results_are_not_corruption(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        unknown = builtin.put_binding(tx, b"dml://source/builtin/map/get/v2")
        _, binding, arguments, dag = self.records[2]
        fields = ((b"value", builtin_fixtures._put_literal(tx, core.DATUM_I64, 99)),
                  (b"func", builtin_fixtures._put_literal(tx, core.DATUM_URI, builtin.MAP_GET)))
        wrong = builtin_fixtures._record(tx, b"builtin-operation-v1", fields=fields,
                                links=((b"binding", binding), (b"arguments", arguments)), root=b"value")
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        self.assertEqual(builtin.inspect_binding(tx, unknown).source_uri, b"dml://source/builtin/map/get/v2")
        with self.assertRaises(core.Error) as failure:
            core.builtin_inspect(tx, wrong)
        self.assertEqual(failure.exception.args[0], "unsupported_profile")
        self.assertEqual(failure.exception.stage, "builtin.profile")
        with self.assertRaises(builtin.BuiltinError):
            builtin.Inspector(tx).operation(wrong)
        core.txn_abort(tx)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with self.assertRaises(core.Error) as failure:
            core.builtin_evaluate(tx, builtin.MAP_GET, unknown, arguments)
        self.assertEqual(failure.exception.args[0], "unsupported_profile")
        with self.assertRaises(core.Error) as failure:
            core.txn_commit(tx)
        self.assertEqual(failure.exception.args[0], "invalid_state")

    def test_frozen_argument_conversion_does_not_invoke_callbacks(self):
        class Hostile:
            def __index__(self):
                raise AssertionError("host callback entered")
        tx = core.txn_begin(self.repo, core.TXN_READ)
        for limits in ([], (1, 2), (Hostile(), *LIMITS[1:]), (True, *LIMITS[1:])):
            with self.assertRaises(TypeError):
                core.builtin_inspect(tx, self.returned, (), limits)
        for seen in ([], (b"short",), (bytes(16),) * 65):
            with self.assertRaises((TypeError, ValueError)):
                core.builtin_inspect(tx, self.returned, seen)
        core.txn_abort(tx)


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        records, returned, _, _ = fixture(repo)
        tx = core.txn_begin(repo, core.TXN_READ)
        expected = core.builtin_inspect(tx, returned)
        failures = 0
        for position in range(768):
            failed = False
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = core.builtin_inspect(tx, returned)
            except MemoryError:
                failed = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                failures += 1
            else:
                assert result == expected
        assert failures > 0
        assert core.builtin_inspect(tx, returned) == expected
        core.txn_abort(tx)
        print(f"builtin_inspect: {failures} allocation failures, copied graph recovery passed")
        func, binding, arguments, dag = records[1]
        for query, operands in ((core.builtin_evaluate, (func, binding, arguments)),
                                (core.builtin_recompute, (dag,))):
            failures = 0
            for position in range(48):
                tx = core.txn_begin(repo, core.TXN_WRITE)
                args = (tx, *operands)
                failed = False
                _testcapi.set_nomemory(position, position + 1)
                try:
                    query(*args)
                except MemoryError:
                    failed = True
                finally:
                    _testcapi.remove_mem_hooks()
                if failed:
                    failures += 1
                    try:
                        core.txn_commit(tx)
                    except core.Error as error:
                        assert error.args[0] == "invalid_state"
                    else:
                        raise AssertionError("caught output allocation failure left writer committable")
                else:
                    core.txn_abort(tx)
            assert failures > 0
            print(f"{query.__name__}: {failures} allocation failures, poisoned writer rollback passed")
        core.repo_close(repo)


def memory_sweep():
    """Bound live Python allocation growth, not native malloc or interpreter leaks."""
    import gc
    import tracemalloc

    with TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        records, returned, _, expected = fixture(repo)

        def inspect_raw():
            tx = core.txn_begin(repo, core.TXN_READ)
            try:
                graph = core.builtin_inspect(tx, returned)
                assert graph["root"] == returned
            finally:
                core.txn_abort(tx)

        def hydrate():
            tx = core.txn_begin(repo, core.TXN_READ)
            try:
                description = builtin.Inspector(tx).returned(returned)
                assert description.returned.value.as_i64() == 7
            finally:
                core.txn_abort(tx)

        def mutate(recompute):
            tx = core.txn_begin(repo, core.TXN_WRITE)
            try:
                for (func, binding, arguments, dag), packed in zip(records, expected):
                    result = (core.builtin_recompute(tx, dag) if recompute else
                              core.builtin_evaluate(tx, func, binding, arguments))
                    assert result["packed"] == packed
            finally:
                core.txn_abort(tx)

        cases = (("builtin_inspect", inspect_raw), ("builtin_hydrate", hydrate),
                 ("builtin_evaluate", lambda: mutate(False)),
                 ("builtin_recompute", lambda: mutate(True)))
        try:
            for name, query in cases:
                samples = []
                tracemalloc.start()
                try:
                    for _ in range(16):
                        query()
                    gc.collect()
                    samples.append(tracemalloc.get_traced_memory()[0])
                    for _ in range(4):
                        for _ in range(64):
                            query()
                        # Only the sample counters survive; query-local copied
                        # graphs, descriptions, dictionaries and handles do not.
                        gc.collect()
                        samples.append(tracemalloc.get_traced_memory()[0])
                    peak = tracemalloc.get_traced_memory()[1]
                finally:
                    tracemalloc.stop()
                growth = samples[-1] - samples[0]
                tail_growth = samples[-1] - samples[2]
                # Allow bounded CPython cache/counter noise after warmup, but
                # reject retained-result growth across both late batches.
                assert growth <= 32 * 1024, (name, "live growth exceeds 32 KiB", samples)
                assert tail_growth <= 128 * 32, (name, "late slope exceeds 32 B/iteration", samples)
                print(f"{name}: live samples={samples}, peak={peak}; "
                      f"growth={growth} B, late slope={tail_growth / 128:.2f} B/iteration; PASS")
        finally:
            core.repo_close(repo)


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

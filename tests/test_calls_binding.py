"""Native recording/closure boundary, Python compatibility and allocation cleanup."""
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from daggerml import builtin, calls, core

LIMITS = (64, 16, 16, 16, 1048576, 16)
SOURCE = b"dml://source/builtin/map/empty/v1"


class CallsBindingTests(unittest.TestCase):
    def setUp(self):
        self.directory = TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.repo = core.repo_open(str(Path(self.directory.name) / "repo"), True)
        self.addCleanup(core.repo_close, self.repo)

    def test_native_authority_exact_sources_positions_returns_and_closure(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with patch.object(core, "txn_put_object", side_effect=AssertionError("Python profile author")), \
             patch.object(core, "txn_put_datum", side_effect=AssertionError("Python datum author")):
            binding = builtin.put_binding(tx, SOURCE)
            with builtin.Recorder(tx) as recorder:
                value = recorder.literal(core.DATUM_I64, 7)
                first_dag = recorder.dag(value)
                # Reloading the same exact DAG preserves its source identity.
                args = recorder.arguments(((b"z", value), (b"a", recorder.load(first_dag))))
                args_dag = recorder.dag(args)
                empty = recorder.arguments()
                one = recorder.call(builtin.MAP_EMPTY, binding, empty)
                two = recorder.call(builtin.MAP_EMPTY, binding, empty)
                self.assertEqual(recorder.dag(one), recorder.dag(two))
                trace = recorder.trace()
                returned = recorder.dag(recorder.returned(value, inputs=args))
            closure = calls.put_closure(tx, intent=b"urn:dml:test:intent",
                implementation=b"urn:dml:test:implementation", captures={b"result": returned, b"origin": first_dag})
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        with patch.object(core, "txn_lookup_node", side_effect=AssertionError("Python closure recognizer")), \
             patch.object(core, "txn_get_datum", side_effect=AssertionError("Python closure recognizer")):
            copied = calls.inspect_closure(tx, closure, names=(b"result", b"origin"))
        result = builtin.Inspector(tx).returned(returned)
        self.assertEqual(result.inputs.dag, args_dag)
        self.assertEqual(tuple(key for key, _ in result.inputs.entries), (b"a", b"z"))
        self.assertEqual(tuple(source.dag for _, source in result.inputs.entries), (first_dag, first_dag))
        self.assertEqual(result.returned.dag, first_dag)
        self.assertEqual(result.value.as_i64(), 7)
        self.assertEqual(len(result.trace), 2)
        self.assertEqual(result.trace[0].dag, result.trace[1].dag)
        self.assertEqual(tuple(op.dag for op in builtin.Inspector(tx).trace(trace)), tuple(op.dag for op in result.trace))
        core.txn_abort(tx)
        self.assertEqual(copied.captures, ((b"origin", first_dag), (b"result", returned)))

    def test_cross_scope_is_rejected_and_poisoned_in_c(self):
        a, b = core.calls_new(), core.calls_new()
        self.addCleanup(core.calls_close, a)
        self.addCleanup(core.calls_close, b)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        node, packed = core.calls_literal(a, tx, core.datum_encode(core.DATUM_I64, 7))
        self.assertEqual(core.datum_decode(packed)[0], (7).to_bytes(8, "little", signed=True))
        with self.assertRaises(core.Error) as failed:
            core.calls_arguments(b, tx, ((b"x", node),))
        self.assertEqual(failed.exception.args[0], "invalid_argument")
        self.assertEqual(failed.exception.stage, "calls.arguments")
        with self.assertRaises(core.Error):
            core.calls_finish(b)
        with self.assertRaises(core.Error) as failed:
            core.txn_commit(tx)
        self.assertEqual(failed.exception.args[0], "invalid_state")
        # Copied packed values outlive the aborted snapshot and their recorder.
        core.calls_close(a)
        self.assertEqual(core.datum_decode(packed)[1], core.DATUM_I64)

    def test_duplicate_argument_slot_poison_and_python_whole_batch_rollback(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with self.assertRaises(builtin.BuiltinError):
            with builtin.Recorder(tx) as recorder:
                node = recorder.literal(core.DATUM_I64, 33)
                with self.assertRaises((builtin.BuiltinError, core.Error)):
                    recorder.arguments(((b"x", node), (b"x", node)))
        tx = core.txn_begin(self.repo, core.TXN_READ)
        with self.assertRaises(core.Error) as failed:
            core.txn_get_datum(tx, core.datum_id(core.datum_encode(core.DATUM_I64, 33)))
        self.assertEqual(failed.exception.args[0], "not_found")
        core.txn_abort(tx)

    def test_finish_poison_and_every_native_budget(self):
        for index, action in ((0, "literal"), (2, "arguments"), (3, "call"), (4, "literal")):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            binding = builtin.put_binding(tx, SOURCE)
            limits = list(LIMITS)
            limits[index] = 1 if index in (0, 4) else 0
            rec = core.calls_new(tuple(limits))
            try:
                if action == "literal":
                    if index == 0:
                        core.calls_literal(rec, tx, core.datum_encode(core.DATUM_I64, 1))
                    with self.assertRaises(core.Error) as failed:
                        core.calls_literal(rec, tx, core.datum_encode(core.DATUM_I64, 2))
                elif action == "arguments":
                    node, _ = core.calls_literal(rec, tx, core.datum_encode(core.DATUM_I64, 1))
                    with self.assertRaises(core.Error) as failed:
                        core.calls_arguments(rec, tx, ((b"x", node),))
                else:
                    node, _ = core.calls_arguments(rec, tx, ())
                    with self.assertRaises(core.Error) as failed:
                        core.calls_call(rec, tx, builtin.MAP_EMPTY, binding, node)
                self.assertEqual(failed.exception.args[0], "invalid_bounds")
            finally:
                core.calls_close(rec)
                core.txn_abort(tx)
        rec = core.calls_new()
        core.calls_finish(rec)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with self.assertRaises(core.Error):
            core.calls_arguments(rec, tx, ())
        core.txn_abort(tx)
        core.calls_close(rec)
        core.calls_close(rec)

    def test_capture_freezing_is_bounded_before_native_budget_rejection(self):
        class Oversized:
            consumed = 0
            def __iter__(self):
                for position in range(1000000):
                    self.consumed += 1
                    if self.consumed > 17:
                        raise AssertionError("unbounded capture input freezing")
                    yield str(position).encode("ascii")
            def items(self):
                return ((name, bytes(16)) for name in self)
        captures = Oversized()
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with self.assertRaises(calls.CallError) as failed:
            calls.put_closure(tx, intent=b"urn:test:i", implementation=b"urn:test:m", captures=captures)
        self.assertEqual(failed.exception.__cause__.args[0], "invalid_bounds")
        self.assertEqual(captures.consumed, 17)
        with self.assertRaises(core.Error):
            core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        names = Oversized()
        with self.assertRaises(calls.CallError):
            calls.inspect_closure(tx, bytes(16), names=names)
        self.assertEqual(names.consumed, 17)
        core.txn_abort(tx)

    def test_foreign_thread_exit_and_append_leave_owner_usable(self):
        from threading import Thread
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        errors = []
        with builtin.Recorder(tx) as recorder:
            value = recorder.literal(core.DATUM_I64, 7)
            def foreign():
                for action in (lambda: recorder.__exit__(None, None, None),
                               lambda: recorder.literal(core.DATUM_I64, 8)):
                    try:
                        action()
                    except builtin.BuiltinError as error:
                        errors.append(error)
            thread = Thread(target=foreign)
            thread.start(); thread.join()
            self.assertEqual(len(errors), 2)
            self.assertEqual(recorder.load(recorder.dag(value)).value.as_i64(), 7)
        core.txn_commit(tx)

    def test_structural_write_conversion_poison(self):
        for action, operands in ((core.calls_binding_put, (object(),)),
                                 (core.calls_binding_put, (SOURCE, (1,))),
                                 (core.calls_closure_put, (object(), b"urn:test:m", ())),
                                 (core.calls_closure_put, (b"urn:test:i", b"urn:test:m", (), (1,)))):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            with self.assertRaises((TypeError, ValueError)):
                action(tx, *operands)
            with self.assertRaises(core.Error) as failed:
                core.txn_commit(tx)
            self.assertEqual(failed.exception.args[0], "invalid_state")

    def test_operand_conversion_poison_after_valid_dispatch_handles(self):
        for action, operands in ((core.calls_load, (b"short",)),
                                 (core.calls_literal, (object(),)),
                                 (core.calls_source, (bytes(16), object())),
                                 (core.calls_call, (b"urn:test:f", bytes(16), object())),
                                 (core.calls_returned, (object(), object())),
                                 (core.calls_dag, (object(),)),
                                 (core.calls_supports, (object(), bytes(16)))):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            rec = core.calls_new()
            try:
                with self.assertRaises((TypeError, ValueError)):
                    action(rec, tx, *operands)
                with self.assertRaises(core.Error):
                    core.calls_finish(rec)
                with self.assertRaises(core.Error) as failed:
                    core.txn_commit(tx)
                self.assertEqual(failed.exception.args[0], "invalid_state")
            finally:
                core.calls_close(rec)

    def test_exact_closure_slots_metadata_duplicates_and_readonly_writes(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        with builtin.Recorder(tx) as rec:
            origin = rec.dag(rec.literal(core.DATUM_STRING, b"origin"))
        closure = calls.put_closure(tx, intent=b"urn:dml:test:intent", implementation=b"urn:dml:test:impl",
                                    captures={b"origin": origin})
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        for names in ((), (b"other",), (b"origin", b"origin"), (b"role",)):
            with self.assertRaises((calls.CallError, core.Error)):
                calls.inspect_closure(tx, closure, names=names)
        with self.assertRaises((calls.CallError, core.Error)):
            calls.put_closure(tx, intent=b"urn:dml:test:intent", implementation=b"urn:dml:test:impl", captures={})
        self.assertEqual(calls.inspect_closure(tx, closure, names=(b"origin",)).dag, closure)
        core.txn_abort(tx)
        for captures in (((b"origin", origin), (b"origin", origin)), ((b"role", origin),)):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            with self.assertRaises(core.Error):
                core.calls_closure_put(tx, b"urn:dml:test:intent", b"urn:dml:test:impl", captures)
            with self.assertRaises(core.Error):
                core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        limits = (*LIMITS[:-1], 0)
        with self.assertRaises(core.Error) as failed:
            core.calls_closure_inspect(tx, closure, (b"origin",), limits)
        self.assertEqual(failed.exception.args[0], "invalid_bounds")
        core.txn_abort(tx)


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        binding = builtin.put_binding(tx, SOURCE)
        with builtin.Recorder(tx) as rec:
            source_dag = rec.dag(rec.literal(core.DATUM_I64, 7))
            args_dag = rec.dag(rec.arguments())
        closure = calls.put_closure(tx, intent=b"urn:test:i", implementation=b"urn:test:m", captures={b"origin": source_dag})
        core.txn_commit(tx)
        actions = (core.calls_load, core.calls_literal, core.calls_source, core.calls_arguments,
                   core.calls_call, core.calls_returned, core.calls_trace, core.calls_dag,
                   core.calls_binding_put, core.calls_closure_put, core.calls_closure_inspect)
        for action in actions:
            failures = 0
            for position in range(40):
                read_only = action is core.calls_closure_inspect
                tx = core.txn_begin(repo, core.TXN_READ if read_only else core.TXN_WRITE)
                rec = core.calls_new()
                source, _ = core.calls_load(rec, tx, source_dag)
                inputs, _ = core.calls_load(rec, tx, args_dag)
                operands = {
                    core.calls_load: (rec, tx, source_dag),
                    core.calls_literal: (rec, tx, core.datum_encode(core.DATUM_I64, 7)),
                    core.calls_source: (rec, tx, source_dag, b"value"),
                    core.calls_arguments: (rec, tx, ((b"x", source),)),
                    core.calls_call: (rec, tx, builtin.MAP_EMPTY, binding, inputs),
                    core.calls_returned: (rec, tx, source, inputs),
                    core.calls_trace: (rec, tx), core.calls_dag: (rec, tx, source),
                    core.calls_binding_put: (tx, SOURCE),
                    core.calls_closure_put: (tx, b"urn:test:i", b"urn:test:m", ((b"origin", source_dag),)),
                    core.calls_closure_inspect: (tx, closure, (b"origin",)),
                }[action]
                failed = False
                _testcapi.set_nomemory(position, position + 1)
                try:
                    action(*operands)
                except MemoryError:
                    failed = True
                finally:
                    _testcapi.remove_mem_hooks()
                if failed:
                    failures += 1
                if failed and not read_only:
                    try:
                        core.txn_commit(tx)
                    except core.Error as error:
                        assert error.args[0] == "invalid_state"
                    else:
                        raise AssertionError(f"{action.__name__}: output allocation left writer committable")
                else:
                    if read_only:
                        assert core.calls_closure_inspect(tx, closure, (b"origin",))[0] == closure
                    core.txn_abort(tx)
                core.calls_close(rec)
            assert failures > 0, action.__name__
            print(f"{action.__name__}: {failures} Python allocation failures; cleanup/rollback passed")
        core.repo_close(repo)


def memory_sweep():
    import gc
    import tracemalloc
    with TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        def exercise():
            tx = core.txn_begin(repo, core.TXN_WRITE)
            try:
                binding = builtin.put_binding(tx, SOURCE)
                with builtin.Recorder(tx) as rec:
                    inputs = rec.arguments()
                    result = rec.call(builtin.MAP_EMPTY, binding, inputs)
                    dag = rec.dag(rec.returned(result, inputs=inputs))
                closure = calls.put_closure(tx, intent=b"urn:dml:test:i", implementation=b"urn:dml:test:m", captures={b"result": dag})
                assert calls.inspect_closure(tx, closure, names=(b"result",)).captures == ((b"result", dag),)
            finally:
                core.txn_abort(tx)
        for _ in range(10):
            exercise()
        gc.collect(); tracemalloc.start()
        before = tracemalloc.get_traced_memory()[0]
        for _ in range(100):
            exercise()
        gc.collect()
        live, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        assert live - before < 65536, (before, live, peak)
        core.repo_close(repo)
        print(f"calls Python memory sweep: 100 recorder/closure cycles; live growth {live-before} bytes; peak {peak} bytes")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

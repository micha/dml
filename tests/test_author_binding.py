"""Frozen native author binding, independent byte parity and allocation cleanup."""

from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import threading
import unittest

import daggerml as dml
from daggerml import core


def scalar(value):
    return core.datum_encode(core.DATUM_I64, value)


def nested_plan():
    return core.author_plan(((core.AUTHOR_SCALAR, scalar(7)),
                             (core.AUTHOR_SCALAR, core.datum_encode(core.DATUM_STRING, b"key")),
                             (core.AUTHOR_LIST, (0, 0)),
                             (core.AUTHOR_SET, (1, 0)),
                             (core.AUTHOR_MAP, (1, 2)),
                             (core.AUTHOR_LIST, (2, 3, 4))), 5)


class AuthorBindingTests(unittest.TestCase):
    def test_nested_native_generic_and_porcelain_parity(self):
        plan = nested_plan()
        inputs, graph = core.author_plan_info(plan)
        expected = core.datum_encode(core.DATUM_LIST, (inputs[0][0], inputs[0][0]))
        self.assertEqual(inputs[2], (core.datum_id(expected), expected))
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            with repo._transaction(write=True) as tx:
                identifier = core.author_plan_write(tx, plan)
            with repo._transaction() as tx:
                self.assertEqual(core.profile_datums(tx, identifier), graph)
            head = repo.refs.heads["main"]
            with head.dag("parity") as dag:
                result = dag.put([[7, 7], dml.Set(["key", 7]), {"key": [7, 7]}])
                dag.commit(result)
            self.assertEqual(result._data().key, inputs[-1][0])
        self.assertEqual(core.author_plan_info(plan), (inputs, graph))

    def test_native_error_schema_matches_independent_generic_codec(self):
        plan = core.author_plan(((core.AUTHOR_ERROR, b"Type", b"e\xcc\x81", b"", None, None),), 0)
        inputs, graph = core.author_plan_info(plan)
        pairs = []
        for key, value in ((b"type", b"Type"), (b"message", b"\xc3\xa9"), (b"traceback", b"")):
            pairs.append(tuple(core.datum_id(core.datum_encode(core.DATUM_STRING, item)) for item in (key, value)))
        payload = core.datum_encode(core.DATUM_MAP, pairs)
        packed = core.datum_encode(core.DATUM_ERROR, core.datum_id(payload))
        self.assertEqual(inputs[0], (core.datum_id(packed), packed))
        self.assertEqual(core.author_error(graph, inputs[0][0]), (b"Type", b"\xc3\xa9", b"", None, None))
        raw = core.author_plan(((core.AUTHOR_SCALAR, scalar(7)), (core.AUTHOR_RAW_ERROR, 0)), 1)
        rows, graph = core.author_plan_info(raw)
        self.assertIsNone(core.author_error(graph, rows[1][0]))
        with self.assertRaises(core.Error):
            core.author_error(graph[:-1], rows[1][0])

    def test_invalid_frozen_plans_and_conversion(self):
        for rows in (((core.AUTHOR_LIST, (0,)),),
                     ((core.AUTHOR_LIST, (2,)),),
                     ((core.AUTHOR_SCALAR, scalar(1)), (core.AUTHOR_SET, (0, 0))),
                     ((core.AUTHOR_SCALAR, scalar(1)), (core.AUTHOR_MAP, (0, 0, 0, 0))),
                     ((core.AUTHOR_SCALAR, scalar(1)), (core.AUTHOR_ERROR, b"T", b"m", b"", 0, None))):
            with self.subTest(rows=rows), self.assertRaises(core.Error):
                core.author_plan(rows, len(rows) - 1)
        for rows, root in (([], 0), (((core.AUTHOR_LIST, []),), 0), (((core.AUTHOR_LIST, (True,)),), 0)):
            with self.assertRaises(TypeError):
                core.author_plan(rows, root)
        for row in ((core.AUTHOR_SCALAR, b"bad"), (4294967297, bytes(16))):
            with self.assertRaises((ValueError, OverflowError)):
                core.author_plan((row,), 0)

    def test_aggregate_member_conversion_is_bounded(self):
        shared = (0,) * 32768
        rows = ((core.AUTHOR_SCALAR, scalar(7)),) + ((core.AUTHOR_LIST, shared),) * 129
        with self.assertRaises(OverflowError):
            core.author_plan(rows, 129)

    def test_writer_rejections_poison_and_preserve_empty_results(self):
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            plan = nested_plan()
            with repo._transaction() as tx:
                with self.assertRaises(core.Error):
                    core.author_plan_write(tx, plan)
            with self.assertRaises(dml.InvalidStateError):
                with repo._transaction(write=True) as tx:
                    datum = core.author_plan_write(tx, plan)
                    with self.assertRaises(core.Error):
                        core.author_profile(tx, core.author_roles().index("dml-porcelain-list-v1"),
                                            core.NODE_LITERAL, datum, ())
                    with self.assertRaises(core.Error):
                        core.txn_put_datum(tx, scalar(9))

    def test_writer_argument_conversion_never_invokes_user_code(self):
        class Hostile:
            def __index__(self):
                raise AssertionError("host callback entered while writer held")
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            with repo._transaction(write=True) as tx:
                for role, kind in ((Hostile(), core.NODE_LITERAL), (1, Hostile()), (True, core.NODE_LITERAL)):
                    with self.assertRaises(TypeError):
                        core.author_profile(tx, role, kind, bytes(16), ())
                core.txn_put_datum(tx, scalar(9))

    def test_plan_capsule_is_thread_affine(self):
        plan, errors = nested_plan(), []
        def query():
            try:
                core.author_plan_info(plan)
            except RuntimeError as error:
                errors.append(str(error))
        thread = threading.Thread(target=query)
        thread.start(); thread.join()
        self.assertEqual(len(errors), 1)
        self.assertIn("creating thread", errors[0])
        self.assertTrue(core.author_plan_info(plan)[0])


def allocation_sweep():
    import _testcapi
    plan = nested_plan()
    inputs, graph = core.author_plan_info(plan)
    error_plan = core.author_plan(((core.AUTHOR_ERROR, b"T", b"message", b"", None, None),), 0)
    error_inputs, error_graph = core.author_plan_info(error_plan)
    pure = ((core.author_plan, (((core.AUTHOR_SCALAR, scalar(7)),), 0), False),
            (core.author_plan_info, (plan,), True),
            (core.author_error, (error_graph, error_inputs[0][0]), True),
            (core.author_roles, (), True),
            (core.author_source_names, (1, 4), True))
    for query, args, comparable in pure:
        expected, failures = query(*args), 0
        for position in range(96):
            failed = False
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = query(*args)
            except MemoryError:
                failed = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                failures += 1
            elif comparable:
                assert result == expected
        assert failures > 0
        print(f"{query.__name__}: {failures} allocation failures, recovery passed")
    with TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        for operation in ("author_plan_write", "author_profile"):
            failures = 0
            for position in range(48):
                tx = core.txn_begin(repo, core.TXN_WRITE)
                if operation == "author_profile":
                    core.author_plan_write(tx, plan)
                    member = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, inputs[0][0]))
                    args = (tx, 1, core.NODE_LITERAL, inputs[2][0], (member, member))
                else:
                    args = (tx, plan)
                before, failed = core.txn_stats(tx), False
                query = getattr(core, operation)
                _testcapi.set_nomemory(position, position + 1)
                try:
                    query(*args)
                except MemoryError:
                    failed = True
                finally:
                    _testcapi.remove_mem_hooks()
                if failed:
                    failures += 1
                    assert core.txn_stats(tx) == before, "binding allocation failed after native mutation"
                core.txn_abort(tx)
            assert failures > 0
            print(f"{operation}: {failures} allocation failures, unchanged writer passed")
        core.repo_close(repo)
    assert core.author_plan_info(plan) == (inputs, graph)


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    else:
        unittest.main()

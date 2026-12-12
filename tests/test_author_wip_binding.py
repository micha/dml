"""Captured native authoring through the installed Python boundary."""
from contextlib import contextmanager
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import threading
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core


def nodes(value=7):
    datum = core.author_plan(((core.AUTHOR_SCALAR, core.datum_encode(core.DATUM_I64, value)),), 0)
    identifier = core.author_plan_info(datum)[0][0][0]
    row = (core.AUTHOR_NODE_DATUM, identifier, core.NODE_LITERAL, 0, ())
    return core.author_nodes_plan((row,), 0, (datum,))


def capture(tx, base, index=b"captured"):
    return core.author_capture(tx, b"main", base, b"work", index)


class WipBindingTests(unittest.TestCase):
    def test_immutable_captures_incremental_pins_and_python_parity(self):
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            head = repo.refs.heads["main"]
            head.dag("sibling").commit("unchanged")
            base = head.id
            with repo._transaction() as tx:
                original = capture(tx, base)
            self.assertEqual(core.author_capture_info(original), (base, None, (), ()))
            with repo._transaction(write=True) as tx:
                first, first_id = core.author_wip_start(tx, original)
            self.assertEqual(core.author_capture_info(original), (base, None, (), ()))
            plan = nodes()
            with repo._transaction(write=True) as tx:
                second, second_id, anonymous = core.author_wip_append(tx, first, plan, None)
            with repo._transaction(write=True) as tx:
                third, _, overwritten = core.author_wip_append(tx, second, nodes(8), b"answer")
            with repo._transaction(write=True) as tx:
                final, final_id, latest = core.author_wip_append(tx, third, nodes(9), b"answer")
            self.assertEqual(core.author_capture_info(first), (base, first_id, (), ()))
            self.assertEqual(core.author_capture_info(second), (base, second_id, (), anonymous))
            info = core.author_capture_info(final)
            self.assertEqual(info[:3], (base, final_id, ((b"answer", latest[0]),)))
            self.assertEqual(set(info[3]), set(anonymous + overwritten + latest))
            wip = repo.refs.index["captured"]
            self.assertEqual(wip.parents, (head.commit,))
            self.assertEqual(wip["sibling"].value, "unchanged")
            self.assertEqual(wip["work"].dag["answer"].value, 9)
            with repo._transaction(write=True) as tx:
                core.txn_collect_garbage(tx)
            self.assertEqual([dml.Node(repo, i).value for i in anonymous + overwritten + latest], [7, 8, 9])
            builder = head.dag("parity")
            self.assertEqual(builder.put(7)._id, anonymous[0])
            builder.abort()
        # Owning captures contain no borrowed pages, transaction, or live repo.
        self.assertEqual(core.author_capture_info(final), info)

    def test_deep_mixed_topology_copies_one_complete_datum_plan(self):
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            builder = repo.refs.heads["main"].dag("deep")
            value = builder.put(7)
            for _ in range(128):
                value = [value]
            native = core.author_nodes_plan
            plans = []
            def observe(rows, root, datums):
                plans.append(len(datums))
                return native(rows, root, datums)
            with patch.object(core, "author_nodes_plan", side_effect=observe):
                stored = builder.put(value)
            self.assertEqual(plans, [1])
            decoded = stored.value
            for _ in range(128):
                self.assertEqual(len(decoded), 1)
                decoded = decoded[0]
            self.assertEqual(decoded, 7)
            before = core.author_capture_info(builder._capture)
            with patch("daggerml._porcelain_builder.dict", side_effect=MemoryError, create=True):
                with self.assertRaises(MemoryError):
                    builder["unpublished"] = 9
            self.assertEqual(core.author_capture_info(builder._capture), before)
            self.assertEqual(list(builder), [])
            self.assertEqual(repo.refs.index[builder.index_name].id, before[1])
            builder.abort()

    def test_node_callbacks_never_run_in_writer(self):
        writer = [False]
        class CheckedNode(dml.Node):
            def __hash__(self):
                if writer[0]:
                    raise AssertionError("Node hash callback entered with writer held")
                return object.__hash__(self)
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            original = repo._transaction
            @contextmanager
            def transaction(write=False):
                with original(write=write) as tx:
                    writer[0] = write
                    try:
                        yield tx
                    finally:
                        writer[0] = False
            repo._transaction = transaction
            head = repo.refs.heads["main"]
            source = head.dag("source")
            node = source.put(7)
            source.commit(node)
            wrapped = CheckedNode(repo, node._id)
            builder = head.dag("callbacks")
            builder["wrapped"] = wrapped
            self.assertIs(builder.put(wrapped), wrapped)
            builder.commit(wrapped)
            self.assertEqual(head["callbacks"].value, 7)

    def test_stale_head_and_index_are_not_refreshed(self):
        for moved in ("head", "index"):
            with self.subTest(moved=moved), TemporaryDirectory() as directory:
                with dml.open(Path(directory) / "repo", create=True) as repo:
                    head = repo.refs.heads["main"]
                    with repo._transaction() as tx:
                        initial = capture(tx, head.id)
                    with repo._transaction(write=True) as tx:
                        current, _ = core.author_wip_start(tx, initial)
                    before_capture = core.author_capture_info(current)
                    if moved == "head":
                        head.dag("rival").commit(1)
                    else:
                        del repo.refs.index["captured"]
                    with repo._transaction() as tx:
                        before = core.txn_stats(tx)
                    with self.assertRaises(dml.InvalidStateError):
                        with repo._transaction(write=True) as tx:
                            with self.assertRaises(core.Error) as error:
                                core.author_wip_append(tx, current, nodes(), None)
                            self.assertEqual(error.exception.args[0], "conflict")
                    self.assertEqual(core.author_capture_info(current), before_capture)
                    with repo._transaction() as tx:
                        self.assertEqual(core.txn_stats(tx), before)

    def test_cross_repository_readonly_and_thread_rejections(self):
        with TemporaryDirectory() as directory:
            with dml.open(Path(directory) / "one", create=True) as one, dml.open(Path(directory) / "two", create=True) as two:
                base = one.refs.heads["main"].id
                with one._transaction() as tx:
                    initial = capture(tx, base)
                    with self.assertRaises(core.Error):
                        core.author_wip_start(tx, initial)
                with self.assertRaises(dml.InvalidStateError):
                    with two._transaction(write=True) as tx:
                        with self.assertRaises(core.Error):
                            core.author_wip_start(tx, initial)
                errors = []
                def foreign_thread():
                    try:
                        core.author_capture_info(initial)
                    except RuntimeError as error:
                        errors.append(str(error))
                thread = threading.Thread(target=foreign_thread)
                thread.start(); thread.join()
                self.assertEqual(len(errors), 1)
                plan = nodes()
                with one._transaction() as tx:
                    with self.assertRaises(core.Error):
                        core.author_nodes_write(tx, plan)
            with dml.open(Path(directory) / "one", read_only=True) as readonly:
                with readonly._transaction() as tx:
                    with self.assertRaises(core.Error):
                        core.author_wip_start(tx, initial)

    def test_invalid_frozen_inputs_do_not_execute_user_code(self):
        class Hostile:
            def __index__(self):
                raise AssertionError("unexpected host callback")
        target = bytes(16)
        for row in ((Hostile(), target, core.NODE_LITERAL, 0, ()),
                    (core.AUTHOR_NODE_PROFILE, target, core.NODE_LITERAL, Hostile(), ()),
                    (core.AUTHOR_NODE_PROFILE, target, core.NODE_LITERAL, 1, (Hostile(),))):
            with self.assertRaises(TypeError):
                core.author_nodes_plan((row,), 0, ())
        for rows in (((core.AUTHOR_NODE_PROFILE, target, core.NODE_LITERAL, 1, (0,)),),
                     ((core.AUTHOR_NODE_PROFILE, target, core.NODE_LITERAL, 8, ()),)):
            with self.assertRaises(core.Error):
                core.author_nodes_plan(rows, 0, ())


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
        base = repo.refs.heads["main"].id
        with repo._transaction() as tx:
            initial = capture(tx, base)
        with repo._transaction(write=True) as tx:
            started, _ = core.author_wip_start(tx, initial)
        plan = nodes()
        datum = core.author_plan(((core.AUTHOR_SCALAR, core.datum_encode(core.DATUM_I64, 3)),), 0)
        datum_id = core.author_plan_info(datum)[0][0][0]
        rows = ((core.AUTHOR_NODE_DATUM, datum_id, core.NODE_LITERAL, 0, ()),)
        pure = ((core.author_nodes_plan, (rows, 0, (datum,)), False),
                (core.author_capture_info, (started,), True))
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
            assert failures
            print(f"{query.__name__}: {failures} allocation failures, recovery passed")
        for operation in ("author_capture", "author_nodes_write", "author_wip_start", "author_wip_append"):
            failures = 0
            for position in range(80):
                tx = core.txn_begin(repo._handle, core.TXN_WRITE)
                if operation in ("author_capture", "author_wip_start"):
                    # Start uses an originally absent, independently named index.
                    fresh = capture(tx, base, b"fresh")
                args = {"author_capture": (tx, b"main", base, b"work", b"fresh"),
                        "author_nodes_write": (tx, plan), "author_wip_start": (tx, fresh if operation == "author_wip_start" else initial),
                        "author_wip_append": (tx, started, plan, b"binding")}[operation]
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
                    assert core.txn_stats(tx) == before, "binding allocation after native mutation"
                core.txn_abort(tx)
            assert failures
            print(f"{operation}: {failures} allocation failures, unchanged writer passed")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    else:
        unittest.main()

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


def failed_nodes(node_kind=core.NODE_ERROR):
    datum = core.author_plan(((core.AUTHOR_ERROR, b"example.Failure", b"retained", b"", None, None),), 0)
    identifier = core.author_plan_info(datum)[0][0][0]
    row = (core.AUTHOR_NODE_DATUM, identifier, node_kind, 0, ())
    return core.author_nodes_plan((row,), 0, (datum,))


def capture(tx, base, index=b"captured"):
    return core.author_capture(tx, b"main", base, b"work", index)


def terminal_call(operation, tx, current, plan, stored):
    if operation == "author_abort":
        return core.author_abort(tx, current)
    return getattr(core, operation)(tx, current, stored if operation == "author_promote" else plan)


class WipBindingTests(unittest.TestCase):
    def test_explicit_node_forest_writes_independent_roots_and_rejects_orphans(self):
        datums, rows = [], []
        for value in (7, 8):
            datum = core.author_plan(((core.AUTHOR_SCALAR, core.datum_encode(core.DATUM_I64, value)),), 0)
            identifier = core.author_plan_info(datum)[0][0][0]
            datums.append(datum)
            rows.append((core.AUTHOR_NODE_DATUM, identifier, core.NODE_LITERAL, 0, ()))
        with self.assertRaises(core.Error):
            core.author_nodes_plan(tuple(rows), 0, tuple(datums))
        for roots in ((), (0,), (0, 2)):
            with self.assertRaises(core.Error):
                core.author_nodes_plan(tuple(rows), roots, tuple(datums))
        with self.assertRaises(TypeError):
            core.author_nodes_plan(tuple(rows), (False, 1), tuple(datums))
        plan = core.author_nodes_plan(tuple(rows), (0, 1, 0), tuple(datums))
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            with repo._transaction(write=True) as tx:
                expected = core.author_nodes_write(tx, plan)
            base = repo.refs.heads["main"].id
            with repo._transaction() as tx:
                for identifier in expected:
                    self.assertEqual(core.profile_resolve(tx, core.REC_NODE, identifier)["node_kind"],
                                     core.NODE_LITERAL)
                initial = capture(tx, base)
            with repo._transaction(write=True) as tx:
                started, _ = core.author_wip_start(tx, initial)
            with repo._transaction(write=True) as tx:
                appended, _, written = core.author_wip_append(tx, started, plan, b"forest")
            self.assertEqual(written, expected)
            _, _, bindings, pins = core.author_capture_info(appended)
            self.assertEqual(bindings, ((b"forest", expected[0]),))
            self.assertEqual(set(pins), set(expected))
        self.assertEqual(len(expected), 2)
        self.assertNotEqual(*expected)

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

    def test_finalize_and_promote_copy_outcomes_preserve_siblings_and_bindings(self):
        for operation in ("author_finalize", "author_promote"):
            with self.subTest(operation=operation), TemporaryDirectory() as directory:
                with dml.open(Path(directory) / "repo", create=True) as repo:
                    head = repo.refs.heads["main"]
                    head.dag("sibling").commit("unchanged")
                    sibling, base = head["sibling"].dag._id, head.commit
                    builder = head.dag("work")
                    builder["answer"] = 8
                    old = builder["answer"]
                    builder["answer"] = 9
                    anonymous = builder.put(7)
                    original, info = builder._capture, core.author_capture_info(builder._capture)
                    with repo._transaction(write=True) as tx:
                        returned = terminal_call(operation, tx, original, nodes(), anonymous._id)
                    terminal, outcome = returned[:2]
                    root = returned[2][0] if operation == "author_finalize" else anonymous._id
                    self.assertTrue(core.author_capture_terminal(terminal))
                    self.assertFalse(core.author_capture_terminal(original))
                    self.assertEqual(core.author_capture_info(original), info)
                    self.assertEqual(set(outcome), {"commit", "dag", "index", "head_updated",
                                                   "index_present", "head_name", "index_name"})
                    self.assertEqual(outcome["head_name"], b"main")
                    self.assertEqual(outcome["index_name"], builder.index_name.encode())
                    self.assertIs(outcome["head_updated"], True)
                    self.assertIs(outcome["index_present"], False)
                    self.assertEqual(outcome["index"], bytes(16))
                    published = repo.refs.heads["main"].commit
                    self.assertEqual(published.id, outcome["commit"])
                    self.assertEqual(published.parents, (base,))
                    self.assertEqual(published["sibling"].dag._id, sibling)
                    self.assertEqual(published["work"].value, 7)
                    self.assertEqual(published["work"].dag["answer"].value, 9)
                    self.assertNotIn(builder.index_name, repo.refs.index)
                    with repo._transaction() as tx:
                        expected = core.object_encode(core.REC_DAG, root, b"answer", builder["answer"]._id)
                        self.assertEqual(core.txn_get_object(tx, core.REC_DAG, outcome["dag"]), expected)
                    # Every operation rejects the terminal successor, without adopting
                    # it or changing the durable publication on a caught failure.
                    before = repo.stats()
                    for repeated in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
                        with self.assertRaises(dml.InvalidStateError):
                            with repo._transaction(write=True) as tx:
                                with self.assertRaises(core.Error):
                                    terminal_call(repeated, tx, terminal, failed_nodes(), root)
                        self.assertEqual(repo.stats(), before)
                    for append in (False, True):
                        with self.assertRaises(dml.InvalidStateError):
                            with repo._transaction(write=True) as tx:
                                with self.assertRaises(core.Error):
                                    if append:
                                        core.author_wip_append(tx, terminal, nodes(), None)
                                    else:
                                        core.author_wip_start(tx, terminal)
                    self.assertEqual(old.value, 8)  # Node wrappers are not invalidated.
                self.assertEqual(core.author_capture_info(original), info)
                self.assertTrue(core.author_capture_terminal(terminal))
                self.assertEqual(outcome["head_name"], b"main")

    def test_every_terminal_success_is_provisional_until_caller_commit(self):
        for operation in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
            with self.subTest(operation=operation), TemporaryDirectory() as directory:
                with dml.open(Path(directory) / "repo", create=True) as repo:
                    head = repo.refs.heads["main"]
                    builder = head.dag("work")
                    stored = builder.put(7)._id
                    original, info = builder._capture, core.author_capture_info(builder._capture)
                    plan = failed_nodes() if operation == "author_retain_error" else nodes()
                    before = repo.stats()
                    tx = core.txn_begin(repo._handle, core.TXN_WRITE)
                    try:
                        terminal, outcome = terminal_call(operation, tx, original, plan, stored)[:2]
                        self.assertTrue(core.author_capture_terminal(terminal))
                    finally:
                        core.txn_abort(tx)
                    self.assertEqual(repo.stats(), before)
                    self.assertEqual(core.author_capture_info(original), info)
                    self.assertFalse(core.author_capture_terminal(original))
                    self.assertEqual(repo.refs.index[builder.index_name].id, info[1])
                    with repo._transaction(write=True) as tx:
                        retried = terminal_call(operation, tx, original, plan, stored)
                    self.assertEqual(retried[1], outcome)
                    self.assertTrue(core.author_capture_terminal(retried[0]))

    def test_explicit_error_retention_and_abort_ignore_moved_or_deleted_head(self):
        for operation in ("author_abort", "author_retain_error"):
            for moved in ("head", "deleted_head"):
                with self.subTest(operation=operation, moved=moved), TemporaryDirectory() as directory:
                    with dml.open(Path(directory) / "repo", create=True) as repo:
                        head = repo.refs.heads["main"]
                        head.dag("sibling").commit("captured")
                        base = head.commit
                        builder = head.dag("work")
                        builder["answer"] = 9
                        anonymous = builder.put(7)
                        original = builder._capture
                        pins = set(core.author_capture_info(original)[3])
                        if moved == "head":
                            head.dag("sibling").commit("rival")
                            expected_head = head.id
                        else:
                            del repo.refs.heads["main"]
                            expected_head = None
                        with repo._transaction(write=True) as tx:
                            result = terminal_call(operation, tx, original, failed_nodes(), anonymous._id)
                        terminal, outcome = result[:2]
                        self.assertTrue(core.author_capture_terminal(terminal))
                        self.assertIs(outcome["head_updated"], False)
                        self.assertEqual(repo.refs.heads["main"].id if expected_head else
                                         repo.refs.heads.get("main"), expected_head)
                        if operation == "author_abort":
                            self.assertIs(outcome["index_present"], False)
                            self.assertEqual((outcome["commit"], outcome["dag"], outcome["index"]), (bytes(16),) * 3)
                            self.assertNotIn(builder.index_name, repo.refs.index)
                        else:
                            self.assertIs(outcome["index_present"], True)
                            self.assertEqual(outcome["index"], outcome["commit"])
                            wip = repo.refs.index[builder.index_name]
                            self.assertEqual(wip.id, outcome["index"])
                            self.assertEqual(wip.parents, (base,))
                            self.assertEqual(wip["sibling"].dag._id, base["sibling"].dag._id)
                            self.assertEqual(wip["work"].dag._id, outcome["dag"])
                            self.assertEqual(wip["work"].dag["answer"].value, 9)
                            self.assertEqual(set(core.author_capture_info(terminal)[3]), pins | set(result[2]))
                            self.assertEqual(dml.Node(repo, result[2][0]).error.message, "retained")
                            repo.gc()
                            self.assertEqual(anonymous.value, 7)
                            self.assertEqual(dml.Node(repo, result[2][0]).error.type, "example.Failure")

    def test_terminal_guard_conflicts_and_explicit_failure_validation(self):
        for operation in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
            for moved in ("head", "index", "deleted_index"):
                if moved == "head" and operation in ("author_abort", "author_retain_error"):
                    continue
                with self.subTest(operation=operation, moved=moved), TemporaryDirectory() as directory:
                    with dml.open(Path(directory) / "repo", create=True) as repo:
                        head = repo.refs.heads["main"]
                        builder = head.dag("work")
                        stored = builder.put(7)._id
                        original, info = builder._capture, core.author_capture_info(builder._capture)
                        if moved == "head":
                            head.dag("rival").commit(1)
                        elif moved == "deleted_index":
                            del repo.refs.index[builder.index_name]
                        else:
                            with repo._transaction(write=True) as tx:
                                core.txn_index_update(tx, builder.index_name.encode(), head.id)
                        before = repo.stats()
                        with self.assertRaises(dml.InvalidStateError):
                            with repo._transaction(write=True) as tx:
                                with self.assertRaises(core.Error) as error:
                                    terminal_call(operation, tx, original, failed_nodes(), stored)
                                self.assertEqual(error.exception.args[0], "conflict")
                        self.assertEqual(repo.stats(), before)
                        self.assertEqual(core.author_capture_info(original), info)
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            builder = repo.refs.heads["main"].dag("work")
            before = repo.stats()
            for success in (nodes(), failed_nodes(core.NODE_LITERAL)):
                with self.assertRaises(dml.InvalidStateError):
                    with repo._transaction(write=True) as tx:
                        with self.assertRaises(core.Error):
                            core.author_retain_error(tx, builder._capture, success)
                self.assertEqual(repo.stats(), before)
            builder.abort()

    def test_retention_resolves_failed_dag_boundaries_without_flattening_pins(self):
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            head = repo.refs.heads["main"]
            source = head.dag("failed")
            source["completed"] = 9
            failed = source.fail("nested failure")["failed"]
            dag_plan = core.author_nodes_plan(((core.AUTHOR_NODE_DAG, failed.dag._id, 0, 0, ()),), 0, ())
            with repo._transaction(write=True) as tx:
                subdag_node = core.author_nodes_write(tx, dag_plan)[0]
            for kind, target in ((core.AUTHOR_NODE_DAG, failed.dag._id),
                                 (core.AUTHOR_NODE_STORED, subdag_node)):
                builder = head.dag("work")
                plan = core.author_nodes_plan(((kind, target, 0, 0, ()),), 0, ())
                with repo._transaction(write=True) as tx:
                    terminal, outcome, written = core.author_retain_error(tx, builder._capture, plan)
                self.assertTrue(core.author_capture_terminal(terminal))
                self.assertEqual(dml.Node(repo, written[0]).error.message, "nested failure")
                self.assertEqual(set(core.author_capture_info(terminal)[3]), set(written))
                with repo._transaction() as tx:
                    _, envelope_node, _ = core.object_decode(
                        core.txn_get_object(tx, core.REC_DAG, outcome["dag"]))
                    _, envelope_dag, _ = core.object_decode(
                        core.txn_get_object(tx, core.REC_NODE, envelope_node))
                    _, failure_node, _ = core.object_decode(
                        core.txn_get_object(tx, core.REC_DAG, envelope_dag))
                    view, error_datum, _ = core.object_decode(
                        core.txn_get_object(tx, core.REC_NODE, failure_node))
                    self.assertEqual(core.object_view_info(view)[1], core.NODE_ERROR)
                    self.assertEqual(core.author_error(core.profile_datums(tx, error_datum), error_datum)[1],
                                     b"nested failure")
                del repo.refs.index[builder.index_name]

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

    def test_terminal_repository_mode_thread_and_reopen_boundaries(self):
        with TemporaryDirectory() as directory:
            one_path = Path(directory) / "one"
            with dml.open(one_path, create=True) as one, dml.open(Path(directory) / "two", create=True) as two:
                builder = one.refs.heads["main"].dag("work")
                stored, current = builder.put(7)._id, builder._capture
                plan = failed_nodes()
                for operation in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
                    with self.subTest(operation=operation):
                        with one._transaction() as tx:
                            with self.assertRaises(core.Error):
                                terminal_call(operation, tx, current, plan, stored)
                        with self.assertRaises(dml.InvalidStateError):
                            with two._transaction(write=True) as tx:
                                with self.assertRaises(core.Error):
                                    terminal_call(operation, tx, current, plan, stored)
                errors = []
                def foreign_thread():
                    for operation in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
                        try:
                            terminal_call(operation, tx, current, plan, stored)
                        except RuntimeError as error:
                            errors.append(str(error))
                with one._transaction() as tx:
                    thread = threading.Thread(target=foreign_thread)
                    thread.start(); thread.join()
                self.assertEqual(len(errors), 4)
                self.assertTrue(all("creating thread" in error for error in errors))
            with dml.open(one_path) as reopened:
                for operation in ("author_finalize", "author_promote", "author_abort", "author_retain_error"):
                    with self.assertRaises(dml.InvalidStateError):
                        with reopened._transaction(write=True) as tx:
                            with self.assertRaises(core.Error):
                                terminal_call(operation, tx, current, plan, stored)

    def test_terminal_wrappers_delegate_all_persistence_and_adopt_after_commit(self):
        with TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            head = repo.refs.heads["main"]
            for operation in ("finalize", "promote", "abort", "retain_error"):
                builder = head.dag("work")
                builder["answer"] = 9
                stored = builder.put(7)
                original_capture, original_head = builder._capture, head.commit
                before = repo.stats()
                transaction = repo._transaction
                @contextmanager
                def reject_commit(write=False):
                    with transaction(write=write) as tx:
                        yield tx
                        if write:
                            raise RuntimeError("caller rejected provisional result")
                def call():
                    if operation == "finalize":
                        return builder.commit([stored])
                    if operation == "promote":
                        return builder.commit(stored)
                    if operation == "abort":
                        return builder.abort()
                    return builder._retain_error("explicit")
                with patch.object(repo, "_transaction", reject_commit):
                    with self.assertRaisesRegex(RuntimeError, "caller rejected"):
                        call()
                self.assertIs(builder._capture, original_capture)
                self.assertIs(head.commit, original_head)
                self.assertTrue(builder._active)
                self.assertEqual(repo.stats(), before)
                native = getattr(core, "author_" + operation)
                with patch.object(core, "author_" + operation, wraps=native) as selected, \
                     patch.object(core, "txn_put_object", side_effect=AssertionError("host persistence")), \
                     patch.object(core, "txn_ref_update_expected", side_effect=AssertionError("host ref policy")), \
                     patch.object(core, "txn_index_delete_expected", side_effect=AssertionError("host release policy")):
                    call()
                self.assertEqual(selected.call_count, 1)
                self.assertTrue(core.author_capture_terminal(builder._capture))
                if operation == "retain_error":
                    # Context exit seals after this private explicit native operation.
                    builder._active = False
                    del repo.refs.index[builder.index_name]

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
        plan, error_plan = nodes(), failed_nodes()
        with repo._transaction(write=True) as tx:
            stored = core.author_nodes_write(tx, plan)[0]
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
        for operation in ("author_capture", "author_nodes_write", "author_wip_start", "author_wip_append",
                          "author_finalize", "author_promote", "author_abort", "author_retain_error"):
            failures = 0
            for position in range(80):
                tx = core.txn_begin(repo._handle, core.TXN_WRITE)
                if operation in ("author_capture", "author_wip_start"):
                    # Start uses an originally absent, independently named index.
                    fresh = capture(tx, base, b"fresh")
                args = {"author_capture": (tx, b"main", base, b"work", b"fresh"),
                        "author_nodes_write": (tx, plan), "author_wip_start": (tx, fresh if operation == "author_wip_start" else initial),
                        "author_wip_append": (tx, started, plan, b"binding"),
                        "author_finalize": (tx, started, plan), "author_promote": (tx, started, stored),
                        "author_abort": (tx, started), "author_retain_error": (tx, started, error_plan)}[operation]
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

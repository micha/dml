"""Write-through DAG authoring, durable WIP retention and terminal lifecycle."""

import json
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import unittest

import daggerml as dml
from daggerml import core


def stats(repo):
    with repo._transaction() as tx:
        return core.txn_stats(tx)


def native_dag(repo, node):
    identifier = node.dag._id
    with repo._transaction() as tx:
        view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
        bindings = {name.decode(): identifier for identifier, name in
                    (core.object_view_binding(view, i) for i in range(count))}
    return root, bindings


def envelope(repo, node):
    root, bindings = native_dag(repo, node)
    with repo._transaction() as tx:
        view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
        assert core.object_view_info(view)[1] == core.NODE_SUBDAG
        view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, target))
        fields = {name.decode(): identifier for identifier, name in
                  (core.object_view_binding(view, i) for i in range(count))}
    return bindings, fields


def collect(repo):
    with repo._transaction(write=True) as tx:
        core.txn_collect_garbage(tx)


def exception_chain(error):
    seen = set()
    while error is not None and id(error) not in seen:
        seen.add(id(error))
        yield error
        error = error.__context__


class AuthoringTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.work = Path(self.directory.name).resolve(strict=True)
        self.path = self.work / "repo"
        self.repo = dml.open(self.path, create=True)
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.directory.cleanup()

    def assert_native(self, node):
        self.assertIs(type(node._id), bytes)
        self.assertEqual(len(node._id), 16)
        with self.repo._transaction() as tx:
            core.txn_get_object(tx, core.REC_NODE, node._id)

    def assert_sealed(self, dag):
        for operation in (lambda: dag.put(1), lambda: dag.commit(1),
                          lambda: dag.fail("late"), dag.abort,
                          lambda: len(dag), dag.__enter__):
            with self.assertRaises(dml.InvalidStateError):
                operation()

    def test_standalone_initial_flat_wip_and_index_mapping(self):
        with self.head.dag("existing") as previous:
            previous.commit("preserved")
        base = self.head.commit
        dag = self.head.dag("work")
        self.assertRegex(dag.index_name, r"^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$")
        with self.assertRaises(AttributeError):
            dag.index_name = "replacement"
        self.assertEqual(len(self.repo.refs.index), 1)
        self.assertEqual(list(self.repo.refs.index), [dag.index_name])
        first = self.repo.refs.index[dag.index_name]
        self.assertEqual(first.parents, (base,))
        self.assertEqual(list(first), ["existing", "work"])
        self.assertEqual(first["existing"].value, "preserved")
        self.assertEqual(first["existing"].dag._id, base["existing"].dag._id)
        self.assertEqual(list(first["work"].dag), [])
        self.assertIsNone(first.tag_name)
        with self.assertRaises((TypeError, AttributeError)):
            self.repo.refs.index["forbidden"] = base
        self.assertIsNone(self.repo.refs.index.get("absent"))
        sentinel = object()
        self.assertIs(self.repo.refs.index.pop("absent", sentinel), sentinel)
        with self.assertRaises(dml.NotFoundError):
            self.repo.refs.index.pop("absent")
        first_id = first.id
        dag["a"] = "completed"
        second = self.repo.refs.index[dag.index_name]
        self.assertNotEqual(second.id, first_id)
        self.assertEqual(second.parents, (base,))
        self.assertEqual(list(second), ["existing", "work"])
        self.assertEqual(second["existing"].value, "preserved")
        self.assertEqual(second["existing"].dag._id, base["existing"].dag._id)
        self.assertEqual(second["work"].dag["a"].value, "completed")
        result = dag.commit(dag["a"])
        self.assertEqual(result.parents, (base,))
        self.assertEqual(list(result), ["existing", "work"])
        self.assertEqual(result["existing"].value, "preserved")
        self.assertNotIn(dag.index_name, self.repo.refs.index)
        self.assert_sealed(dag)

    def test_replacement_wip_reads_siblings_from_captured_base_tree(self):
        for name, value in (("config", {"rate": 1}), ("labels", ["a", "b"]),
                            ("work", "old result")):
            self.head.dag(name).commit(value)
        base = self.head.commit
        dag = self.head.dag("work")
        snapshots = []
        for update in (lambda: None, lambda: dag.put("anonymous"),
                       lambda: dag.__setitem__("step", "first"),
                       lambda: dag.__setitem__("step", "latest")):
            update()
            wip = self.repo.refs.index[dag.index_name]
            snapshots.append(wip.id)
            self.assertEqual(wip.parents, (base,))
            self.assertEqual(list(wip), ["config", "labels", "work"])
            for name in ("config", "labels"):
                self.assertEqual(wip[name].value, base[name].value)
                self.assertEqual(wip[name].dag._id, base[name].dag._id)
            self.assertNotEqual(wip["work"].dag._id, base["work"].dag._id)
            with self.assertRaisesRegex(dml.InvalidStateError, "in progress"):
                _ = wip["work"].value
        self.assertEqual(len(set(snapshots)), len(snapshots))
        self.assertEqual(wip["work"].dag["step"].value, "latest")
        # Ordinary append never adopts or retries a moved head. Existing flat
        # snapshots retain only their original base and sibling identities.
        rival = self.repo.refs.heads["main"]
        rival.dag("config").commit({"rate": 2})
        rival.dag("later").commit("head-only")
        before = stats(self.repo)
        for append in (lambda: dag.put("rejected"),
                       lambda: dag.__setitem__("step", "rejected")):
            with self.assertRaises(dml.ConflictError):
                append()
            self.assertEqual(stats(self.repo), before)
            self.assertEqual(self.repo.refs.index[dag.index_name].id, wip.id)
            self.assertEqual(dag["step"].value, "latest")
        with self.assertRaises(dml.ConflictError):
            self.head.dag("stale-capture")
        self.assertEqual(stats(self.repo), before)
        dag.abort()

    def test_merge_wip_into_diverged_sibling_branch_has_no_phantom_deletions(self):
        self.head.dag("config").commit("original")
        self.head.dag("untouched").commit("keep")
        base = self.head.commit
        self.repo.refs.heads["side"] = base
        side = self.repo.refs.heads["side"]
        dag = self.head.dag("work")
        dag["step"] = "completed"
        wip = self.repo.refs.index[dag.index_name]
        side.dag("config").commit("updated")
        side.dag("side-only").commit("added")
        side_before = side.commit
        for strict in (False, True):
            self.repo.refs.heads[f"merge-{strict}"] = side_before
            destination = self.repo.refs.heads[f"merge-{strict}"]
            merged = destination.merge(wip, strict=strict)
            self.assertEqual(merged.parents, (side_before, wip))
            self.assertEqual(list(merged), ["config", "side-only", "untouched", "work"])
            self.assertEqual(merged["config"].value, "updated")
            self.assertEqual(merged["side-only"].value, "added")
            self.assertEqual(merged["untouched"].value, "keep")
            self.assertEqual(merged["untouched"].dag._id, base["untouched"].dag._id)
            self.assertEqual(merged["work"].dag._id, wip["work"].dag._id)
            self.assertEqual(merged["work"].dag["step"].value, "completed")
            with self.assertRaisesRegex(dml.InvalidStateError, "in progress"):
                _ = merged["work"].value
        self.assertEqual(self.head.commit, base)
        dag.abort()
        collect(self.repo)
        self.assertEqual(merged["untouched"].value, "keep")
        self.assertEqual(merged["work"].dag["step"].value, "completed")

    def test_bindings_anonymous_overwrites_native_ids_and_gc_pins(self):
        base = self.head.commit
        dag = self.head.dag("greeting")
        superseded = [self.repo.refs.index[dag.index_name].id]
        original = dag.put("anonymous")
        self.assert_native(original)
        superseded.append(self.repo.refs.index[dag.index_name].id)
        dag["z"] = original
        dag["a"] = original
        self.assertIs(dag["z"], original)
        dag["z"] = "replacement"
        overwritten = dag["z"]
        dag["z"] = "latest"
        unused = dag.put("unbound")
        self.assertEqual(list(dag), ["a", "z"])
        self.assertEqual(stats(self.repo)["index"], 1)
        current = self.repo.refs.index[dag.index_name]
        self.assertEqual(current.parents, (base,))
        bindings, fields = envelope(self.repo, current["greeting"])
        self.assertEqual(set(bindings), {"a", "z"})
        self.assertEqual(dml.Node(self.repo, fields["role"]).value, "dml-porcelain-wip-v1")
        pins = {identifier for name, identifier in fields.items() if name.startswith("pin.")}
        self.assertTrue({original._id, overwritten._id, unused._id} <= pins)
        collect(self.repo)
        for node, value in ((original, "anonymous"), (overwritten, "replacement"), (unused, "unbound")):
            self.assertEqual(node.value, value)
        with self.repo._transaction() as tx:
            for identifier in superseded:
                with self.assertRaises(core.Error):
                    core.txn_get_object(tx, core.REC_COMMIT, identifier)
        result = dag.commit(original)
        self.assertEqual(result.parents, (base,))
        root, bindings = native_dag(self.repo, result["greeting"])
        self.assertEqual(root, bindings["a"])
        self.assertEqual(root, original._id)
        self.assertEqual(set(bindings), {"a", "z"})
        self.assertEqual(unused.value, "unbound")  # Stored, not invalidated by sealing.
        collect(self.repo)
        for node in (overwritten, unused):
            with self.assertRaises(dml.NotFoundError):
                _ = node.value
        self.assertEqual(self.head["greeting"].value, "anonymous")
        with self.repo._transaction() as tx:
            self.assertEqual(core.txn_check_integrity(tx)["broken_reachable_edges"], 0)

    def test_live_cross_process_sidecar_and_wip_access_rejection(self):
        dag = self.head.dag("live")
        dag["a"] = [1, 2]
        for value in ([1, 2], [3, 4]):
            dag["a"] = value
            code = """
import json, sys
import daggerml as dml
with dml.open(sys.argv[1]) as repo:
    wip = repo.refs.index[sys.argv[2]]
    print(json.dumps({'names': list(wip), 'value': wip['live'].dag['a'].value,
                      'parent': wip.parents[0].id.hex()}))
"""
            observation = json.loads(subprocess.check_output(
                [sys.executable, "-B", "-c", code, str(self.path), dag.index_name], text=True))
            self.assertEqual(observation, {"names": ["live"], "value": value,
                                           "parent": self.head.id.hex()})
        wip = self.repo.refs.index[dag.index_name]["live"]
        for access in (lambda: wip.value, lambda: wip.error, lambda: wip[0],
                       lambda: len(wip), lambda: list(wip), wip.keys, wip.items):
            with self.assertRaisesRegex(dml.InvalidStateError, "in progress"):
                access()
        with self.repo._transaction(write=True) as tx:
            alias_id = core.txn_put_object(tx, core.REC_NODE,
                core.object_encode(core.REC_NODE, core.NODE_SUBDAG, wip._dag_id))
        alias = dml.Node(self.repo, alias_id)
        for access in (lambda: alias.value, lambda: alias.error):
            with self.assertRaises(dml.InvalidStateError):
                access()
        other = self.head.dag("reuse")
        for value in (wip, alias, [wip], {"bad": wip}, dml.Set([wip])):
            with self.assertRaises(dml.InvalidStateError):
                other.put(value)
        other["completed"] = wip.dag["a"]
        self.assertEqual(other["completed"].value, [3, 4])
        other.abort()
        dag.abort()

    def test_crashed_process_wip_survives_gc_until_explicit_release(self):
        code = """
import json, os, signal, sys
import daggerml as dml
repo = dml.open(sys.argv[1])
dag = repo.refs.heads['main'].dag('crash')
anonymous = dag.put('anonymous')
dag['a'] = 'overwritten'
old = dag['a']
dag['a'] = 'latest'
print(json.dumps({'index': dag.index_name, 'nodes': [anonymous._id.hex(), old._id.hex()]}), flush=True)
if hasattr(signal, 'SIGKILL'):
    os.kill(os.getpid(), signal.SIGKILL)
os._exit(0)  # Portable fallback; no builder/repository/context cleanup.
"""
        crashed = subprocess.run([sys.executable, "-B", "-c", code, str(self.path)],
                                 text=True, capture_output=True, check=False)
        self.assertEqual(crashed.returncode, -signal.SIGKILL if hasattr(signal, "SIGKILL") else 0,
                         crashed.stderr)
        observation = json.loads(crashed.stdout)
        name = observation["index"]
        collect(self.repo)
        self.assertEqual(self.repo.refs.index[name]["crash"].dag["a"].value, "latest")
        detached = [dml.Node(self.repo, bytes.fromhex(identifier)) for identifier in observation["nodes"]]
        self.assertEqual([node.value for node in detached], ["anonymous", "overwritten"])
        saved = self.repo.refs.index.pop(name)
        self.assertEqual(list(saved), ["crash"])
        collect(self.repo)
        for node in detached:
            with self.assertRaises(dml.NotFoundError):
                _ = node.value
        self.assertEqual(list(self.head), [])

    def test_explicit_abort_standalone_and_context(self):
        parent = self.head.id
        for context in (False, True):
            dag = self.head.dag("aborted")
            if context:
                dag.__enter__()
                with self.assertRaises(dml.InvalidStateError):
                    dag.__enter__()
            node = dag.put([1, 2])
            dag["a"] = node
            dag.abort()
            if context:
                dag.__exit__(None, None, None)
            self.assertEqual(self.head.id, parent)
            self.assertNotIn(dag.index_name, self.repo.refs.index)
            self.assertEqual(node.value, [1, 2])
            self.assert_sealed(dag)
        collect(self.repo)
        with self.assertRaises(dml.NotFoundError):
            _ = node.value

    def test_fail_accepts_exception_error_string_and_keeps_bindings(self):
        cases = [(ValueError("bad input"), "builtins.ValueError", "bad input"),
                 (dml.Error("example.Failure", "explicit"), "example.Failure", "explicit"),
                 ("message", "builtins.RuntimeError", "message")]
        for error, kind, message in cases:
            base = self.head.commit
            dag = self.head.dag("failed")
            dag["completed"] = "ok"
            result = dag.fail(error)
            failed = result["failed"]
            self.assertEqual(result.parents, (base,))
            self.assertEqual(failed.error.type, kind)
            self.assertEqual(failed.error.message, message)
            self.assertEqual(failed.dag["completed"].value, "ok")
            root, bindings = native_dag(self.repo, failed)
            with self.repo._transaction() as tx:
                view, _, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
                self.assertEqual(core.object_view_info(view)[1], core.NODE_ERROR)
            self.assertEqual(set(bindings), {"completed"})
            with self.assertRaises(dml.DagExecutionError):
                _ = failed.value
            self.assertNotIn(dag.index_name, self.repo.refs.index)
            self.assert_sealed(dag)
        dag = self.head.dag("invalid")
        before = stats(self.repo)
        with self.assertRaises(dml.InvalidArgumentError):
            dag.fail(123)
        self.assertEqual(stats(self.repo), before)
        dag.abort()

    def test_exception_exit_commits_error_and_propagates_original_baseexception(self):
        for error in (RuntimeError("user failure"), KeyboardInterrupt("interrupt"), SystemExit(7)):
            with self.subTest(type=type(error)):
                dag = self.head.dag("error")
                with self.assertRaises(type(error)) as raised:
                    with dag:
                        dag["a"] = 2
                        raise error
                self.assertIs(raised.exception, error)
                failed = self.head["error"]
                self.assertEqual(failed.error.type, f"builtins.{type(error).__name__}")
                self.assertEqual(failed.error.message, str(error))
                self.assertEqual(failed.dag["a"].value, 2)
                self.assertNotIn(dag.index_name, self.repo.refs.index)
                self.assert_sealed(dag)

    def test_missing_commit_exit_publishes_error_and_raises(self):
        base = self.head.commit
        dag = self.head.dag("unfinished")
        with self.assertRaisesRegex(dml.InvalidStateError, "without calling"):
            with dag:
                dag["a"] = "completed"
        self.assertEqual(self.head.parents, (base,))
        self.assertEqual(self.head["unfinished"].error.type, "daggerml._porcelain_errors.InvalidStateError")
        self.assertEqual(self.head["unfinished"].dag["a"].value, "completed")
        self.assertNotIn(dag.index_name, self.repo.refs.index)
        self.assert_sealed(dag)

    def test_exception_after_each_terminal_has_no_exit_write(self):
        for terminal in ("commit", "fail", "abort"):
            self.head = self.repo.refs.heads["main"]
            dag = self.head.dag("sealed")
            with self.assertRaisesRegex(RuntimeError, "after seal"):
                with dag:
                    getattr(dag, terminal)("result") if terminal != "abort" else dag.abort()
                    rival = self.repo.refs.heads["main"]
                    rival.dag("rival").commit("later head")
                    before = stats(self.repo)
                    raise RuntimeError("after seal")
            self.assertEqual(stats(self.repo), before)
            self.assert_sealed(dag)

    def test_stale_commit_fail_and_delete_are_atomic(self):
        stale = self.repo.refs.heads["main"]
        dag = stale.dag("stale")
        node = dag.put("persisted")
        with self.head.dag("winner") as winner:
            winner.commit("published")
        before = stats(self.repo)
        for operation in (lambda: dag.commit(node), lambda: dag.fail("failed"),
                          lambda: stale.__delitem__("winner")):
            with self.assertRaises(dml.ConflictError):
                operation()
            self.assertEqual(stats(self.repo), before)
        self.assertEqual(node.value, "persisted")
        self.assertNotEqual(stale.id, self.head.id)
        dag.abort()  # Index release does not require a current head.
        self.assertEqual(list(self.repo.refs.heads["main"]), ["winner"])

    def test_stale_exit_preserves_error_wip_pins_and_exception_context(self):
        self.head.dag("config").commit("captured")
        self.head.dag("untouched").commit("preserved")
        base = self.head.commit
        dag = self.head.dag("outer")
        original = KeyboardInterrupt("original")
        with self.assertRaises(dml.ConflictError) as raised:
            with dag:
                node = dag.put("anonymous")
                dag["a"] = 1
                self.head.dag("config").commit("rival replacement")
                with self.head.dag("inner") as inner:
                    inner.commit(2)
                winner = self.head.commit
                raise original
        self.assertIs(raised.exception.__context__, original)
        self.assertEqual(self.head.commit, winner)
        wip = self.repo.refs.index[dag.index_name]
        self.assertEqual(wip.parents, (base,))
        self.assertEqual(list(wip), ["config", "outer", "untouched"])
        for name in ("config", "untouched"):
            self.assertEqual(wip[name].value, base[name].value)
            self.assertEqual(wip[name].dag._id, base[name].dag._id)
        self.assertEqual(winner["config"].value, "rival replacement")
        bindings, fields = envelope(self.repo, wip["outer"])
        self.assertEqual(set(bindings), {"a"})
        self.assertEqual(dml.Node(self.repo, fields["value"]).error.type, "builtins.KeyboardInterrupt")
        collect(self.repo)
        self.assertEqual(node.value, "anonymous")
        self.assertEqual(wip["outer"].dag["a"].value, 1)
        self.assert_sealed(dag)
        del self.repo.refs.index[dag.index_name]

    def test_deleted_head_stale_exit_retains_wip(self):
        dag = self.head.dag("deleted")
        with self.assertRaises(dml.ConflictError) as raised:
            with dag:
                dag["a"] = 1
                del self.repo.refs.heads["main"]
        self.assertTrue(any(isinstance(error, dml.InvalidStateError)
                            for error in exception_chain(raised.exception)))
        self.assertIn(dag.index_name, self.repo.refs.index)
        self.assertEqual(self.repo.refs.index[dag.index_name]["deleted"].dag["a"].value, 1)
        self.assert_sealed(dag)

    def test_external_index_delete_or_move_rejects_every_builder_write(self):
        for operation in ("delete", "move"):
            dag = self.head.dag("index-race")
            node = dag.put("retained")
            if operation == "delete":
                del self.repo.refs.index[dag.index_name]
            else:
                with self.repo._transaction(write=True) as tx:
                    core.txn_index_update(tx, dag.index_name.encode(), self.head.id)
            before = stats(self.repo)
            for attempt in (lambda: dag.put("new"), lambda: dag.__setitem__("x", 3),
                            lambda: dag.commit(node), lambda: dag.fail("error"), dag.abort):
                with self.assertRaises(dml.ConflictError):
                    attempt()
                self.assertEqual(stats(self.repo), before)
            with self.assertRaises(dml.ConflictError):
                with dag:
                    pass
            self.assertEqual(stats(self.repo), before)
            self.assert_sealed(dag)
            if operation == "move":
                self.assertEqual(self.repo.refs.index.pop(dag.index_name).id, self.head.id)

    def test_alias_keeps_literal_node_and_complete_subdag_identity(self):
        self.repo.refs.heads["source"] = self.head
        source = self.repo.refs.heads["source"]
        with source.dag("original") as dag:
            dag["hidden"] = "retained binding"
            dag.commit("root")
        whole = source["original"]
        literal = whole.dag["hidden"]
        with self.head.dag("alias") as dag:
            dag["literal"] = literal
            dag["whole"] = whole
            self.assertIs(dag["literal"], literal)
            self.assertIs(dag.put(whole), whole)
            self.assert_native(whole)
            dag.commit(whole)
        root, bindings = native_dag(self.repo, self.head["alias"])
        self.assertEqual(bindings["literal"], literal._id)
        self.assertEqual(root, bindings["whole"])
        with self.repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, root))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, whole._dag_id)
        del self.repo.refs.heads["source"]
        collect(self.repo)
        self.assertEqual(self.head["alias"].value, "root")
        self.assertEqual(self.head["alias"].dag["whole"].dag["hidden"].value, "retained binding")

    def test_failed_root_rejects_atomically_but_alias_and_collection_succeed(self):
        self.repo.refs.heads["errors"] = self.head
        source = self.repo.refs.heads["errors"]
        error = dml.Error("example.Failure", "native failure")
        failed = source.dag("failed").fail(error)["failed"]
        old = self.head.commit
        dag = self.head.dag("recovery")
        dag["failed"] = failed
        self.assertIs(dag.put(failed), failed)
        ok = dag.put("ok")
        dag["batch"] = [ok, failed]
        before = stats(self.repo)
        with self.assertRaises(dml.DagExecutionError) as raised:
            dag.commit(failed)
        self.assertEqual(raised.exception.error, error)
        self.assertEqual(self.head.commit, old)
        self.assertEqual(stats(self.repo), before)
        self.assertEqual(dag["batch"].value, ["ok", error])
        result = dag.commit(dml.Error("example.Result", "failure as data"))
        self.assertEqual(result["recovery"].value, dml.Error("example.Result", "failure as data"))
        self.assertIsNone(result["recovery"].error)
        del self.repo.refs.heads["errors"]
        collect(self.repo)
        self.assertEqual(result["recovery"].dag["failed"].error, error)
        self.assertEqual(result["recovery"].dag["batch"].value, ["ok", error])
        batch = result["recovery"].dag["batch"]
        with self.repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, batch._id))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, target))
            fields = {name.decode(): identifier for identifier, name in
                      (core.object_view_binding(view, i) for i in range(count))}
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, fields["member.1"]))
            self.assertEqual(core.object_view_info(view)[1], core.NODE_SUBDAG)
            self.assertEqual(target, failed._dag_id)

    def test_failed_collection_alone_retains_complete_error_dag_through_gc(self):
        self.repo.refs.heads["errors"] = self.head
        source = self.repo.refs.heads["errors"]
        failed_builder = source.dag("failed")
        failed_builder["hidden"] = "preserved by collection edge only"
        failed = failed_builder.fail("failure")["failed"]
        dag = self.head.dag("collection")
        result = dag.commit([dag.put("ok"), failed])
        del self.repo.refs.heads["errors"]
        collect(self.repo)
        self.assertEqual(result["collection"].value, ["ok", dml.Error("builtins.RuntimeError", "failure")])
        self.assertEqual(failed.dag["hidden"].value, "preserved by collection edge only")
        with self.assertRaises(dml.DagExecutionError):
            _ = result["collection"][1].value

    def test_persisted_nodes_cross_active_and_aborted_builders_but_not_repositories(self):
        abandoned = self.head.dag("aborted")
        inactive = abandoned.put(1)
        abandoned.abort()
        outer = self.head.dag("outer")
        active_node = outer.put(2)
        nested = self.head.dag("nested")
        nested["inactive"] = inactive
        nested["active"] = active_node
        self.assertEqual(nested["inactive"].value, 1)
        self.assertEqual(nested["active"].value, 2)
        with dml.open(self.work / "foreign", create=True) as foreign:
            other = foreign.refs.heads["main"]
            other.dag("x").commit(1)
            with self.assertRaises(dml.InvalidArgumentError):
                nested.put(other["x"])
        nested.abort()
        outer.abort()

    def test_missing_node_put_rolls_back_without_losing_prior_snapshot(self):
        missing = dml.Node(self.repo, b"x" * 16)
        dag = self.head.dag("failure")
        root = dag.put([1, "persisted"])
        dag["a"] = "written before failure"
        old = self.head.commit
        before = stats(self.repo)
        for operation in (lambda: dag.put(missing), lambda: dag.__setitem__("z", missing)):
            with self.assertRaises(dml.NotFoundError):
                operation()
            self.assertEqual(stats(self.repo), before)
        self.assertEqual(list(dag), ["a"])
        self.assertEqual(self.head.commit, old)
        dag.commit(root)
        self.assertEqual(root.value, [1, "persisted"])

    def test_real_map_full_put_is_atomic_and_builder_remains_usable(self):
        with dml.open(self.work / "small", create=True, map_size=1 << 20) as repo:
            head = repo.refs.heads["main"]
            dag = head.dag("too-large")
            old = head.commit
            before = stats(repo)
            with self.assertRaises(dml.MapFullError):
                dag.put(b"x" * (2 << 20))
            self.assertEqual(head.commit, old)
            self.assertEqual(stats(repo), before)
            dag.commit("small result")
            self.assertEqual(head["too-large"].value, "small result")

    def test_real_map_full_exception_exit_seals_and_retains_wip(self):
        with dml.open(self.work / "small", create=True, map_size=1 << 20) as repo:
            head = repo.refs.heads["main"]
            dag = head.dag("error")
            original = RuntimeError("x" * (2 << 20))
            before = stats(repo)
            with self.assertRaises(dml.MapFullError) as raised:
                with dag:
                    raise original
            self.assertIs(raised.exception.__context__, original)
            self.assertIsInstance(raised.exception.__cause__, core.Error)
            self.assertEqual(stats(repo), before)
            self.assertIn(dag.index_name, repo.refs.index)
            self.assertEqual(list(head), [])
            self.assert_sealed(dag)

    def test_freeze_validation_and_native_mixed_collections(self):
        dag = self.head.dag("literal")
        value = {"a": [1]}
        node = dag.put(value)
        value["a"].append(2)
        self.assertEqual(node.value, {"a": [1]})
        for mixed in ([node], {"a": [node]}, dml.Set([node]), dml.Map([(node, 1)])):
            self.assert_native(dag.put(mixed))
        before = stats(self.repo)
        for name in ("", "bad/name", 1):
            with self.assertRaises(dml.InvalidArgumentError):
                dag[name] = 1
        with self.assertRaises(dml.NotFoundError):
            dag["missing"]
        self.assertEqual(stats(self.repo), before)
        dag.commit(node)
        self.assertEqual(self.head["literal"].value, {"a": [1]})
        self.assertEqual([(key.value, value.value) for key, value in node.items()], [("a", [1])])

    def test_tree_preservation_replacement_and_entry_delete(self):
        self.head.dag("one").commit(1)
        first = self.head.commit
        self.head.dag("two").commit(2)
        second = self.head.commit
        self.head.dag("one").commit(3)
        self.assertEqual(list(self.head), ["one", "two"])
        self.assertEqual(self.head["two"].value, 2)
        self.assertEqual(self.head.parents, (second,))
        self.assertEqual(first["one"].value, 1)
        previous = self.head.commit
        del self.head["one"]
        self.assertEqual(self.head.parents, (previous,))
        self.assertEqual(list(self.head), ["two"])
        before = stats(self.repo)
        with self.assertRaises(dml.NotFoundError):
            del self.head["missing"]
        self.assertEqual(stats(self.repo), before)

    def test_index_refs_excluded_from_sync_and_remote_orphan_guards(self):
        endpoint = self.work / "endpoint"
        with dml.open(endpoint, create=True) as remote:
            remote_builder = remote.refs.heads["main"].dag("remote-wip")
            remote_builder["secret"] = "remote-only"
            remote_index = remote_builder.index_name
        dag = self.head.dag("local-wip")
        dag["secret"] = "local-only"
        self.repo.remotes["origin"] = dml.FilesystemRemote(str(endpoint))
        origin = self.repo.remotes["origin"]
        origin.fetch()  # Establish the expected existing remote head.
        origin.push(self.head)
        inventory = origin.fetch()
        self.assertEqual(set(inventory), {"heads", "tags"})
        self.assertEqual(set(inventory["heads"]), {"main"})
        origin.pull(self.head)
        self.assertEqual(list(self.repo.refs.index), [dag.index_name])
        with dml.open(endpoint) as remote:
            self.assertEqual(list(remote.refs.index), [remote_index])
            self.assertEqual(list(remote.refs.heads["main"]), [])
        self.repo.remotes["scratch"] = dml.FilesystemRemote(str(endpoint))
        with self.repo._transaction(write=True) as tx:
            core.txn_index_create(tx, b"scratch", self.head.id)
        del self.repo.remotes["scratch"]
        self.assertIn("scratch", self.repo.refs.index)
        del self.repo.refs.index["scratch"]
        dag.abort()

    def test_closed_repository_exit_seals_and_leaves_durable_index(self):
        dag = self.head.dag("closed")
        with self.assertRaises(dml.InvalidStateError):
            with dag:
                node = dag.put(1)
                self.repo.close()
        for operation in (lambda: node.value, lambda: node.dag, lambda: dag.put(1)):
            with self.assertRaises(dml.InvalidStateError):
                operation()
        with dml.open(self.path) as reopened:
            self.assertIn(dag.index_name, reopened.refs.index)
            self.assertEqual(list(reopened.refs.heads["main"]), [])
        self.assert_sealed(dag)
        with self.assertRaises(dml.InvalidStateError):
            self.head.dag("closed")


if __name__ == "__main__":
    unittest.main()

"""Atomic batch porcelain over real native repositories and public bindings."""

from contextlib import contextmanager, redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import os
import shutil
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core, _atomic_sync as batch, _incremental_sync as sync
from daggerml._sync_files import Files, SyncError
from daggerml._incremental_files import CanonicalManifest


class AtomicSyncTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.base = Path(self.temp.name).resolve()
        self.remote = self.base / "remote"
        with dml.open(self.remote, create=True, default_branch=None):
            pass
        self.repo = dml.open(self.base / "local", create=True)
        self.repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
        self.origin = self.repo.remotes["origin"]
        self.main = self.repo.refs.heads["main"]
        self.repo.refs.heads["side"] = self.main
        self.side = self.repo.refs.heads["side"]
        self.repo.refs.tags["main"] = self.main

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def author(self, head, value):
        with head.dag("value") as dag:
            dag.commit(value)
        return head.id

    def tips(self):
        return sync.LocalEndpoint(self.remote).list_refs()

    def initial(self):
        return self.origin.push([self.main, self.side, self.repo.refs.tags["main"]])

    def tracking(self):
        return {kind: {name: getattr(self.repo.refs.remotes["origin"], kind)[name].id.hex()
                       for name in getattr(self.repo.refs.remotes["origin"], kind)} for kind in ("heads", "tags")}

    def test_shared_closure_and_kind_isolation(self):
        operation = self.origin.prepare([self.main, self.side, self.repo.refs.tags["main"]], state=self.base / "state", operation_id="mixed")
        self.assertIsInstance(operation, dml.SyncOperation)
        intent = sync.load_state(operation.state_path)
        union = CanonicalManifest(Files(operation.state_path / "data").path("manifests", intent["manifest_sha256"]))
        self.assertEqual(union.roots, [self.main.id.hex()])
        records = list(union.records())
        self.assertEqual(len(records), len({(kind, identifier) for kind, identifier, _, _ in records}))
        result = operation.resume()
        self.assertEqual(set(result["heads"]), {"main", "side"})
        self.assertEqual(set(result["tags"]), {"main"})
        self.assertEqual(self.tips(), {"heads": {"main": self.main.id.hex(), "side": self.side.id.hex()}, "tags": {"main": self.main.id.hex()}})
        info = self.origin.receipts.inspect("mixed")
        self.assertEqual(len(info.updates), 3)
        self.assertEqual(info.updates_sha256, batch.descriptor_hash(intent["updates"]))
        from runpy import run_path
        push_receipt = run_path(str(Path(__file__).with_name('fixture_streams.py')))['push_receipt']
        self.assertEqual(bytes.fromhex(info.token),
                         push_receipt(intent["updates"], intent["stream_sha256"], info.created_at))

    @unittest.skipIf(os.name == "nt", "POSIX temporary-directory aliases")
    def test_private_publication_scratch_accepts_aliased_temp_parent(self):
        physical = self.base / ("private-" + "f" * 48)
        physical.mkdir()
        alias = self.base / "temp-alias"
        alias.symlink_to(physical, target_is_directory=True)
        def temporary_directory(**options):
            return TemporaryDirectory(dir=alias, **options)
        with patch.object(batch, "TemporaryDirectory", side_effect=temporary_directory):
            result = self.initial()
        self.assertEqual(set(result["heads"]), {"main", "side"})
        self.assertEqual(set(result["tags"]), {"main"})
        self.assertTrue(alias.is_symlink())
        self.assertEqual(list(physical.iterdir()), [])

    def test_cli_batch_usage_rejections_precede_repository_and_state(self):
        from daggerml.cli import main
        from daggerml._sync_files import encoded
        state = self.base / "bad-cli"
        invalid = {"kind": "head", "name": "main", "op": "delete", "expected": None, "target": None}
        cases = [["fetch", "origin", "--all", "--ref-kind", "head", "--state", str(state)],
                 ["fetch", "origin", "main", "--all", "--state", str(state)],
                 ["push-batch", "origin", "--update", encoded(invalid).decode("ascii"), "--operation-id", "invalid", "--state", str(state)],
                 ["push-batch", "origin", "--plan", "missing", "--update", "{}", "--operation-id", "invalid", "--state", str(state)]]
        for arguments in cases:
            output, diagnostic = StringIO(), StringIO()
            with self.subTest(arguments=arguments), redirect_stdout(output), redirect_stderr(diagnostic), self.assertRaises(SystemExit) as rejected:
                main(["-R", str(self.base / "nonexistent"), *arguments])
            self.assertEqual(rejected.exception.code, 2)
            self.assertEqual(output.getvalue(), "")
            self.assertIn("invalid_argument", diagnostic.getvalue())
            self.assertFalse(state.exists())
            self.assertFalse((self.base / "nonexistent").exists())

    def test_wrong_manifest_roots_reject_without_partial_receive(self):
        self.author(self.side, 42)
        self.initial()
        before = self.tracking()
        original = sync.LocalEndpoint.select_batch
        def wrong_roots(endpoint, updates):
            selection = original(endpoint, updates)
            pointer = next(value for value in selection["pointers"] if value["ref_kind"] == "head")
            return {**selection, "manifest_sha256": pointer["manifest_sha256"], "stream_sha256": pointer["stream_sha256"]}
        with patch.object(sync.LocalEndpoint, "select_batch", wrong_roots), self.assertRaises(dml.IntegrityError):
            self.origin.fetch(state=self.base / "wrong-roots")
        self.assertEqual(self.tracking(), before)

    def test_duplicate_and_invalid_operands_precede_state(self):
        for operands in ([self.main, self.main], [], [self.main.commit], ["main"]):
            state = self.base / "invalid"
            with self.subTest(operands=operands), self.assertRaises(dml.InvalidArgumentError):
                self.origin.prepare(operands, state=state)
            self.assertFalse(state.exists())
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.update(push=[self.main], delete=[self.origin.refs.heads["main"]])
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.update(force=[self.repo.refs.tags["main"]])
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.update(delete=[self.origin.refs.heads["missing"]])

    def test_one_stale_guard_rolls_back_every_ref_receipt_and_tracking(self):
        self.initial()
        old = self.tracking()
        self.author(self.main, 1)
        self.author(self.side, 2)
        operation = self.origin.prepare([self.main, self.side], state=self.base / "stale", operation_id="stale")
        sync.LocalEndpoint(self.remote).delete_head("side", old["heads"]["side"])
        before = self.tips()
        with self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertEqual(self.tips(), before)
        self.assertEqual(self.tracking(), old)
        with self.assertRaises(dml.NotFoundError):
            operation.lookup()

    def test_tag_conflict_rolls_back_other_head(self):
        self.initial()
        before = self.tips()
        self.author(self.main, 3)
        with self.assertRaises(dml.ConflictError):
            self.origin.push([self.main, self.repo.refs.tags["main"]])
        self.assertEqual(self.tips(), before)

    def test_delete_only_receipt_preserves_tracking_and_historical_retry(self):
        self.initial()
        before = self.tracking()
        state = self.base / "delete"
        result = self.origin.update(delete=[self.origin.refs.heads["main"], self.origin.refs.tags["main"]], state=state, operation_id="delete")
        self.assertEqual(result, {"heads": {}, "tags": {}})
        self.assertEqual(self.tips(), {"heads": {"side": self.side.id.hex()}, "tags": {}})
        self.assertEqual(self.tracking(), before)
        operation = dml.SyncOperation.load(state, repository=self.repo)
        self.assertEqual(operation.lookup(), result)
        shutil.rmtree(state / "data")
        self.assertEqual(operation.resume(), result)
        self.assertEqual(self.tracking(), before)

    def test_ack_tracking_cas_rolls_back_earlier_advance(self):
        self.initial()
        old = self.tracking()
        self.author(self.main, 4)
        self.author(self.side, 5)
        operation = self.origin.prepare([self.main, self.side], state=self.base / "ack")
        original = sync.LocalEndpoint.publish_batch
        def rival(endpoint, intent):
            result = original(endpoint, intent)
            with self.repo._transaction(write=True) as tx:
                core.txn_tracking_ref_advance_expected(tx, b"origin", b"side", self.side.id, bytes.fromhex(old["heads"]["side"]))
            return result
        with patch.object(sync.LocalEndpoint, "publish_batch", rival), self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertTrue(operation.remote_acknowledged)
        self.assertEqual(self.tracking()["heads"]["main"], old["heads"]["main"])
        self.assertEqual(self.tracking()["heads"]["side"], self.side.id.hex())
        self.assertEqual(self.tips()["heads"]["main"], self.main.id.hex())
        self.assertTrue(operation._state.info["acknowledged"])
        self.assertFalse(operation._state.info["completed"])
        self.assertEqual(dml.inspect_state(operation.state_path).entries[0].classification, "paused")

    def test_native_action_owns_ack_atomic_commit_and_completion(self):
        operation = self.origin.prepare([self.main, self.side], state=self.base / "ordering")
        event, apply, commit = core.sync_driver_event, core.txn_remote_apply_expected, core.txn_commit
        observed = []
        def native_event(handle, sequence, kind, **values):
            if kind == "integrated":
                self.assertEqual(observed[-1], "committed")
                self.assertFalse(operation._state.info["completed"])
            result = event(handle, sequence, kind, **values)
            if kind == "finish":
                self.assertTrue(operation._state.info["acknowledged"])
                observed.append("clean_ack")
            if kind == "integrated":
                self.assertTrue(operation._state.info["completed"])
                observed.append("integrated")
            return result
        def local_apply(*args):
            self.assertEqual(observed, ["clean_ack"])
            self.assertEqual(len(args[-1]), 2)
            observed.append("apply_all")
            return apply(*args)
        def local_commit(tx):
            result = commit(tx)
            observed.append("committed")
            return result
        with patch.object(core, "sync_driver_event", native_event), \
             patch.object(core, "txn_remote_apply_expected", local_apply), \
             patch.object(core, "txn_commit", local_commit), \
             patch.object(core, "operation_complete", side_effect=AssertionError("Python completion")), \
             patch.object(core, "operation_acknowledge", side_effect=AssertionError("Python ACK")), \
             patch.object(core, "operation_attempt", side_effect=AssertionError("Python attempt")):
            operation.resume()
        self.assertEqual(observed, ["clean_ack", "apply_all", "committed", "integrated"])

    def test_post_ack_allocation_and_commit_faults_leave_whole_local_batch_unchanged(self):
        for failure in ("allocation", "commit"):
            with self.subTest(failure=failure):
                state = self.base / failure
                operation = self.origin.prepare([self.main, self.side], state=state, operation_id=failure)
                before = self.tracking()
                fault = (patch.object(core, "txn_remote_apply_expected", side_effect=MemoryError("test-only conversion allocation"))
                         if failure == "allocation" else
                         patch.object(core, "txn_commit", side_effect=core.Error("storage_error", 5, "test-only commit failure")))
                with fault, self.assertRaises((MemoryError, dml.StorageError)):
                    operation.resume()
                self.assertTrue(operation.remote_acknowledged)
                self.assertEqual(self.tracking(), before)
                self.assertEqual(set(self.tips()["heads"]), {"main", "side"})
                self.assertFalse(operation._state.info["completed"])
                self.assertEqual(dml.inspect_state(operation.state_path).entries[0].classification, "paused")
                self.assertEqual(set(operation.lookup()["heads"]), {"main", "side"})
                operation.resume()
                self.author(self.main, 100 if failure == "allocation" else 101)
                self.author(self.side, 200 if failure == "allocation" else 201)

    def test_post_ack_definition_replacement_rolls_back_whole_batch(self):
        from daggerml import _sync_driver as driver
        self.initial()
        before = self.tracking()
        self.author(self.main, 43)
        self.author(self.side, 44)
        operation = self.origin.prepare([self.main, self.side], state=self.base / "definition-ack")
        other = self.base / "replacement"
        with dml.open(other, create=True):
            pass
        integrate = driver._integrate_push
        def replaced(*args):
            self.assertTrue(operation._state.info["acknowledged"])
            self.origin.retarget(dml.FilesystemRemote(str(other)))
            return integrate(*args)
        with patch.object(driver, "_integrate_push", replaced), self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertTrue(operation.remote_acknowledged)
        self.assertEqual(self.tracking(), before)
        self.assertEqual(self.tips()["heads"]["main"], self.main.id.hex())
        self.assertFalse(operation._state.info["completed"])
        self.assertEqual(dml.inspect_state(operation.state_path).entries[0].classification, "paused")

    def test_delete_only_ack_guards_all_tracking_without_changing_them(self):
        self.initial()
        before = self.tracking()
        with patch.object(core, "txn_remote_apply_expected", wraps=core.txn_remote_apply_expected) as apply:
            self.origin.update(delete=[self.origin.refs.heads["main"], self.origin.refs.tags["main"]])
        self.assertEqual(apply.call_count, 1)
        self.assertEqual(apply.call_args.args[-1], [
            (core.REF_HEAD, b"main", self.main.id, core.TRACKING_KEEP, None),
            (core.REF_TAG, b"main", self.main.id, core.TRACKING_KEEP, None)])
        self.assertEqual(self.tracking(), before)

    def test_failed_close_after_publication_never_integrates_or_records_ack(self):
        operation = self.origin.prepare([self.main, self.side], state=self.base / "failed-close")
        endpoint = sync.endpoint
        @contextmanager
        def failed_close(*args):
            with endpoint(*args) as remote:
                yield remote
            raise SyncError("outcome_unknown", "test-only close failure")
        with patch.object(sync, "endpoint", failed_close), \
             patch.object(core, "txn_remote_apply_expected", side_effect=AssertionError("local writer before clean ACK")), \
             self.assertRaises(dml.OutcomeUnknownError):
            operation.resume()
        self.assertEqual(self.tracking(), {"heads": {}, "tags": {}})
        self.assertEqual(set(self.tips()["heads"]), {"main", "side"})
        self.assertFalse(operation.remote_acknowledged)
        self.assertFalse(operation._state.info["completed"])
        self.assertEqual(operation._state.info["classification"], "outcome_unknown")

    def test_all_fetch_is_one_native_call_and_preserves_local_refs(self):
        self.initial()
        self.author(self.main, 6)
        self.author(self.side, 7)
        self.origin.push([self.main, self.side])
        with dml.open(self.base / "consumer", create=True) as consumer:
            consumer.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            local = consumer.refs.heads["main"].id
            with patch.object(core, "repo_import_file_tracking_batch_remote_expected", wraps=core.repo_import_file_tracking_batch_remote_expected) as receive:
                result = consumer.remotes["origin"].fetch()
            self.assertEqual(receive.call_count, 1)
            self.assertEqual(result["heads"]["main"].id, self.main.id)
            self.assertEqual(result["heads"]["side"].id, self.side.id)
            self.assertEqual(result["tags"]["main"].id, self.repo.refs.tags["main"].id)
            self.assertEqual(consumer.refs.heads["main"].id, local)
            self.assertEqual(list(consumer.refs.tags), [])

    def test_tracking_conflict_in_final_row_rolls_back_receive(self):
        self.initial()
        with dml.open(self.base / "consumer", create=True) as consumer:
            consumer.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            remote = consumer.remotes["origin"]
            remote.fetch()
            old = consumer.refs.remotes["origin"].heads["main"].id
            rival = consumer.refs.heads["main"]
            self.author(rival, 99)
            self.author(self.main, 8)
            self.author(self.side, 9)
            self.origin.push([self.main, self.side])
            original = core.repo_import_file_tracking_batch_remote_expected
            def conflict(*args):
                with consumer._transaction(write=True) as tx:
                    core.txn_tracking_ref_advance_expected(tx, b"origin", b"side", rival.id, old)
                return original(*args)
            with patch.object(core, "repo_import_file_tracking_batch_remote_expected", conflict), self.assertRaises(dml.ConflictError):
                remote.fetch()
            self.assertEqual(consumer.refs.remotes["origin"].heads["main"].id, old)
            self.assertEqual(consumer.refs.remotes["origin"].heads["side"].id, rival.id)
            with consumer._transaction() as tx:
                with self.assertRaises(core.Error) as missing:
                    core.txn_get_object(tx, core.REC_COMMIT, self.main.id)
                self.assertEqual(missing.exception.args[0], "not_found")

    def test_single_row_batch_reload_uses_cardinality_presentation(self):
        initial = self.origin.prepare([self.main], state=self.base / "single-batch", operation_id="single-batch")
        result = initial.resume()
        self.assertEqual(result["heads"]["main"].id, self.main.id)
        self.assertEqual(result["tags"], {})
        saved = self.origin.prepare([self.main], state=self.base / "single-reload", operation_id="single-reload")
        loaded = dml.SyncOperation.load(saved.state_path, repository=self.repo)
        self.assertEqual(loaded.resume().id, self.main.id)
        self.assertEqual(loaded.lookup(), self.main.id)

    def test_empty_fetch_checks_definition_without_tracking_mutation(self):
        self.assertEqual(self.origin.fetch(), {"heads": {}, "tags": {}})
        self.assertEqual(self.tracking(), {"heads": {}, "tags": {}})

    def test_pause_load_and_original_selection_resume(self):
        self.author(self.main, 10)
        self.author(self.side, 11)
        state = self.base / "paused"
        operation = self.origin.prepare([self.main, self.side], state=state, operation_id="paused")
        selected = self.main.id
        with self.assertRaises(dml.PausedError):
            operation.resume(piece_budget=0)
        self.assertEqual(self.tips(), {"heads": {}, "tags": {}})
        self.author(self.main, 12)
        loaded = dml.SyncOperation.load(state, repository=self.repo)
        self.assertEqual(loaded.resume()["heads"]["main"].id, selected)
        self.assertEqual(self.tips()["heads"]["main"], selected.hex())

    def test_receipt_order_timestamp_and_version_separation(self):
        state = self.base / "receipt"
        operation = self.origin.prepare([self.main, self.side], state=state, operation_id="receipt")
        operation.resume()
        intent = sync.load_state(state)
        reversed_intent = {**intent, "updates": list(reversed(intent["updates"]))}
        endpoint = sync.LocalEndpoint(self.remote)
        self.assertEqual(endpoint.lookup_batch(reversed_intent), batch.result_for(intent["updates"]))
        token = self.origin.receipts.inspect("receipt")
        self.assertEqual(token.updates_sha256, batch.descriptor_hash(reversed_intent["updates"]))
        self.origin.receipts.prune("receipt", expected=token.token)
        with self.assertRaises(dml.NotFoundError):
            operation.lookup()

    def test_large_descriptor_set_and_explicit_bound(self):
        sources = []
        for index in range(256):
            name = f"n{index:03}" + "x" * 120
            self.repo.refs.heads[name] = self.main
            sources.append(self.repo.refs.heads[name])
        operation = self.origin.prepare(sources, state=self.base / "large")
        self.assertGreater((operation.state_path / "intent.json").stat().st_size, 4096)
        self.assertEqual(len(operation.resume()["heads"]), 256)
        self.assertTrue(operation._state.info["completed"])
        self.assertEqual(len(self.origin.fetch(state=self.base / "large-fetch")["heads"]), 256)
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.prepare([self.main] * 257)

    def test_missing_atomic_capability_rejects_before_state_or_capture(self):
        state = self.base / "unsupported"
        with patch.object(sync.LocalEndpoint, "features", ("force_push", "receipt_expiry")), \
                self.assertRaises(dml.DmlError) as rejected:
            self.origin.prepare([self.main], state=state)
        self.assertEqual(rejected.exception.status, "unsupported_profile")
        self.assertFalse(state.exists())

    def test_path_callbacks_cannot_leave_borrowed_batch_pointers_or_handles(self):
        operation = self.origin.prepare([self.main], state=self.base / "callback-source")
        intent = sync.load_state(operation.state_path)
        files = Files(operation.state_path / "data")
        union = CanonicalManifest(files.path("manifests", intent["manifest_sha256"]))
        stream = self.base / "callbacks.dmll"
        union.assemble(files, stream)
        rows = [dict(row) for row in intent["updates"]]
        handle = core.repo_open(self.base / "callback-repo", True, 32 << 20)
        class ClearingPath:
            def __fspath__(self):
                rows.clear()
                return str(stream)
        try:
            with self.assertRaises(core.Error) as rejected:
                core.repo_apply_batch_file_receipt(handle, ClearingPath(), self.base / "callback-index", rows, b"callback", 0, 0)
            self.assertEqual(rejected.exception.args[0], "invalid_argument")
            tx = core.txn_begin(handle, core.TXN_READ)
            try:
                self.assertEqual(core.txn_ref_list(tx), [])
                self.assertEqual(core.txn_push_receipt_list(tx), [])
            finally:
                core.txn_abort(tx)
        finally:
            core.repo_close(handle)
        handle = core.repo_open(self.base / "closed-callback", True, 32 << 20)
        class ClosingPath:
            def __fspath__(self):
                core.repo_close(handle)
                return str(stream)
        with self.assertRaises(core.Error) as rejected:
            core.repo_apply_batch_file_receipt(handle, ClosingPath(), self.base / "closed-index", intent["updates"], b"closed", 0, 0)
        self.assertEqual(rejected.exception.args[0], "invalid_argument")
        self.assertFalse((self.base / "callback-index").exists())
        self.assertFalse((self.base / "closed-index").exists())

    def test_batch_staging_inspection_and_exact_cleanup(self):
        from daggerml import _staging_admin as staging
        self.initial()
        self.origin.update(delete=[self.origin.refs.heads["side"]])
        before = self.tips()
        receipts = self.origin.receipts.list()
        report = staging.inspect(self.remote)
        self.assertTrue(report["cleanup_allowed"], report["issues"])
        self.assertGreater(report["manifests"]["count"], 1)
        removed = staging.cleanup(self.remote, report["token"], True)
        self.assertGreater(removed["removed_files"], 0)
        self.assertEqual(staging.inspect(self.remote)["manifests"]["count"], 0)
        self.assertEqual(self.tips(), before)
        self.assertEqual(self.origin.receipts.list(), receipts)
        self.origin.fetch()
        self.assertTrue(staging.inspect(self.remote)["cleanup_allowed"])

    def test_paused_filesystem_batch_fetch_recovers_after_staging_cleanup(self):
        from daggerml import _staging_admin as staging
        self.author(self.main, 55)
        self.author(self.side, 66)
        self.initial()
        with dml.open(self.base / "recover", create=True) as consumer:
            consumer.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            with self.assertRaises(dml.PausedError) as paused:
                consumer.remotes["origin"].fetch(state=self.base / "fetch-recovery", piece_budget=0)
            report = staging.inspect(self.remote)
            self.assertTrue(report["cleanup_allowed"], report["issues"])
            staging.cleanup(self.remote, report["token"], True)
            result = paused.exception.operation.resume(piece_budget=None)
            self.assertEqual(result["heads"]["main"].id, self.main.id)
            self.assertEqual(result["heads"]["side"].id, self.side.id)

    def test_mixed_force_and_delete_preserves_deleted_tracking(self):
        self.initial()
        initial = self.main.commit
        self.author(self.main, 13)
        self.origin.push(self.main)
        del self.repo.refs.heads["main"]
        self.repo.refs.heads["main"] = initial
        main = self.repo.refs.heads["main"]
        old = self.tracking()
        result = self.origin.update(force=[main], delete=[self.origin.refs.heads["side"]])
        self.assertEqual(result["heads"]["main"].id, initial.id)
        self.assertNotIn("side", self.tips()["heads"])
        self.assertEqual(self.tracking()["heads"]["side"], old["heads"]["side"])


if __name__ == "__main__":
    unittest.main()

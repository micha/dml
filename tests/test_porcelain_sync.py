"""Public sync/lifecycle checks over real filesystem repositories.

Fault patches are test-only ordering controls around completed real operations;
no installed fault knobs or transport mocks substitute for the positive paths.
"""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import PropertyMock, patch

import daggerml as dml
from daggerml import core, _incremental_sync as wire
from daggerml._sync_files import SyncError


class PorcelainSyncTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.base = Path(self.temp.name).resolve()
        self.local = self.base / "local"
        self.remote = self.base / "remote"
        self.other = self.base / "other"
        for path in (self.remote, self.other):
            with dml.open(path, create=True, default_branch=None):
                pass
        self.repo = dml.open(self.local, create=True)
        self.repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
        self.origin = self.repo.remotes["origin"]
        self.head = self.repo.refs.heads["main"]

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def author(self, name="value", value=1):
        with self.head.dag(name) as dag:
            dag.commit(value)
        return self.head.commit

    def remote_tip(self, kind="heads", name="main"):
        with dml.open(self.remote) as repo:
            return getattr(repo.refs, kind)[name].id

    def test_push_head_tracks_only_after_confirmed_success_and_preserves_live_handle(self):
        selected = self.author()
        result = self.origin.push(self.head)
        self.assertIsInstance(result, dml.Commit)
        self.assertEqual(result.id, selected.id)
        self.assertIsNone(result.tag_name)
        self.assertEqual(self.remote_tip(), selected.id)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, selected.id)
        next_commit = self.author(value=2)
        self.assertEqual(self.origin.push(self.head).id, next_commit.id)
        self.assertEqual(self.repo.refs.heads["main"].id, next_commit.id)
        self.assertEqual(self.remote_tip(), next_commit.id)

    def test_receipt_duration_and_native_projection_boundaries(self):
        from daggerml._push_receipts import duration, inspection
        for text, expected in [('1s', 1), ('2m', 120), ('3h', 10800), ('4d', 345600)]:
            self.assertEqual(duration(text), expected)
        for bad in ('0s', '01s', '-1s', '1', '1.0s', '1S', ' 1s', '1s ', '18446744073709551616s', '9' * 1000 + 'd', None, True, 1):
            with self.subTest(bad=bad), self.assertRaises(SyncError):
                duration(bad)
        from runpy import run_path
        push_receipt = run_path(str(Path(__file__).with_name('fixture_streams.py')))['push_receipt']
        update = dict(kind='head', name='main', op='force_put', expected='00' * 16, target='01' * 16)
        value = push_receipt([update], '00' * 32, 2**64 - 1)
        info = inspection('op', value)
        self.assertEqual(info['updates'], [update])
        self.assertEqual(info['created_at'], 2**64 - 1)
        self.assertEqual(info['profile'], 'dml-push-receipt-v1')
        for offset, byte in ((4, 5), (4, 6), (4, 2), (5, 0), (6, 0), (7, 2), (16, 1),
                             (80, 2), (81, 9), (88, 2)):
            changed = bytearray(value)
            changed[offset] = byte
            with self.subTest(offset=offset, byte=byte), self.assertRaises(SyncError):
                inspection('op', bytes(changed))
        for bad in (value[:-1], value + b'\0', b'DMLP\x05' + bytes(80), b'DMLP\x06' + bytes(75)):
            with self.subTest(bad=bad[:8]), self.assertRaises(SyncError):
                inspection('op', bad)

    def test_receipt_native_cas_projection_and_resource_bounds(self):
        import hashlib
        from runpy import run_path
        fixtures = run_path(str(Path(__file__).with_name('fixture_streams.py')))
        push_receipt, receipt_descriptors = fixtures['push_receipt'], fixtures['receipt_descriptors']
        from daggerml import core
        from daggerml._push_receipts import inspection, token_bytes, validate_inspection, listing
        from daggerml._sync_files import encoded
        updates = [dict(kind='tag', name='release', op='put', expected=None, target='02' * 16),
                   dict(kind='head', name='gone', op='delete', expected='01' * 16, target=None),
                   dict(kind='head', name='main', op='force_put', expected='01' * 16, target='02' * 16)]
        stream = '03' * 32
        native = inspection('op', push_receipt(updates, stream, 17))
        helpers = run_path(str(Path(__file__).with_name('operation_fixtures.py')))
        batch, receipt = helpers['batch'], helpers['receipt']
        intent = batch('push', {'backend': 'filesystem', 'repository': str(self.base / 'remote')}, updates,
                       dict(stream_sha256=stream, manifest_sha256='04' * 32,
                            pointers=[dict(ref_kind=kind, root='02' * 16, manifest_sha256='04' * 32,
                                           stream_sha256=stream) for kind in ('head', 'tag')]), operation_id='op')
        stored = receipt(intent, 17)
        cas = inspection('op', encoded(stored))
        self.assertEqual({k: v for k, v in native.items() if k != 'token'},
                         {k: v for k, v in cas.items() if k != 'token'})
        self.assertEqual(native['updates_sha256'], hashlib.sha256(receipt_descriptors(updates)).hexdigest())
        self.assertEqual(core.ref_updates_digest(updates).hex(), native['updates_sha256'])
        self.assertEqual(token_bytes(cas['token']), encoded(stored))
        for info in (native, cas):
            self.assertEqual(validate_inspection(info), info)
        stamp_one = inspection('op', push_receipt(native['updates'], stream, 1))
        for stamp in (True, False, 1.0, -1, 2**64):
            with self.subTest(stamp=stamp), self.assertRaises(SyncError) as caught:
                validate_inspection({**stamp_one, 'created_at': stamp})
            self.assertEqual(caught.exception.status, 'protocol_error')
        for bad in ('', 'AA', '0', '0g', '00' * ((512 << 10) // 2 + 1)):
            with self.subTest(token=bad[:8]), self.assertRaises(SyncError):
                token_bytes(bad)
        for bad in ({**native, 'force': False}, {**native, 'roots': []},
                    {**native, 'updates': list(reversed(native['updates']))}):
            with self.subTest(fields=bad.keys()), self.assertRaises(SyncError) as caught:
                validate_inspection(bad)
            self.assertEqual(caught.exception.status, 'protocol_error')
        from unittest.mock import patch
        with patch('daggerml._push_receipts.LIST_MAX', 10):
            with self.assertRaises(SyncError) as caught:
                listing([('op', bytes.fromhex(native['token']))])
            self.assertEqual(caught.exception.status, 'invalid_bounds')
        # Returned Python objects own every field after native buffers/views close.
        del updates, intent
        self.assertEqual(native['updates'][0]['name'], 'gone')
        self.assertEqual(native['roots'], ['02' * 16])

    def test_force_uses_tracking_lease_and_receipt_age_administration(self):
        initial = self.author()
        self.origin.push(self.head)
        self.repo.refs.heads['fork'] = initial
        fork = self.repo.refs.heads['fork']
        with fork.dag('diverged') as dag:
            dag.commit(99)
        self.author(value=2)
        self.origin.push(self.head)
        del self.repo.refs.heads['main']
        self.repo.refs.heads['main'] = fork
        self.head = self.repo.refs.heads['main']
        with self.assertRaises(dml.ConflictError):
            self.origin.push(self.head)
        operation = self.origin.prepare(self.head, force=True, state=self.base / 'forced', operation_id='forced')
        self.assertEqual(operation.resume().id, fork.id)
        self.assertEqual(self.remote_tip(), fork.id)
        info = self.origin.receipts.inspect('forced')
        self.assertEqual(info.updates[0].op, 'force_put')
        self.assertGreater(info.created_at, 0)
        self.assertEqual(self.origin.receipts.prune_older_than('36500d'), 0)
        self.origin.receipts.prune('forced', expected=info.token)
        with self.assertRaises(dml.NotFoundError):
            operation.lookup()
        self.assertEqual(self.repo.receipts.list(), [])
        self.assertEqual(self.repo.receipts.prune_older_than('1s'), 0)

    def test_force_rejects_tags_absent_lease_and_non_bool_before_capture(self):
        self.repo.refs.tags['v0'] = self.head
        for source, force in ((self.head, True), (self.head, 1), (self.repo.refs.tags['v0'], True)):
            state = self.base / 'invalid-force'
            with self.subTest(force=force), self.assertRaises(dml.InvalidArgumentError):
                self.origin.prepare(source, force=force, state=state)
            self.assertFalse(state.exists())

    def test_tag_alias_names_survive_equal_snapshot_ids_and_fresh_same_tip_rejects(self):
        for name in ("one", "two"):
            self.repo.refs.tags[name] = self.head
        self.assertEqual(self.repo.refs.tags["one"], self.repo.refs.tags["two"])
        for name in ("one", "two"):
            result = self.origin.push(self.repo.refs.tags[name])
            self.assertIsNone(result.tag_name)
            self.assertEqual(self.remote_tip("tags", name), self.head.id)
        with self.assertRaises(dml.DmlError) as caught:
            self.origin.push(self.repo.refs.tags["one"], state=self.base / "tag-conflict")
        self.assertFalse(caught.exception.operation.remote_acknowledged)
        self.assertEqual(self.repo.refs.remotes["origin"].tags["two"].id, self.head.id)
        with dml.open(self.remote) as repo:
            self.assertEqual(list(repo.refs.heads), [])

    def test_popped_tag_origin_pushes_pinned_snapshot_not_recreated_local_tag(self):
        original = self.head.commit
        self.repo.refs.tags["selected"] = original
        selected = self.repo.refs.tags.pop("selected")
        moved = self.author()
        self.repo.refs.tags["selected"] = moved
        self.assertEqual(selected.tag_name, "selected")
        self.assertEqual(self.origin.push(selected).id, original.id)
        self.assertEqual(self.remote_tip("tags", "selected"), original.id)
        self.assertEqual(self.repo.refs.tags["selected"].id, moved.id)
        self.assertEqual(self.repo.refs.remotes["origin"].tags["selected"].id, original.id)

    def test_push_rejects_unnamed_and_foreign_snapshots_before_state_creation(self):
        state = self.base / "invalid"
        for value in (self.head.commit, self.head.id, None, "main"):
            with self.subTest(value=type(value)), self.assertRaises(dml.InvalidArgumentError):
                self.origin.prepare(value, state=state)
            self.assertFalse(state.exists())
        with dml.open(self.other) as repo:
            with self.assertRaises(dml.InvalidArgumentError):
                self.origin.prepare(dml.Commit(repo, self.head.id), state=state)

    def test_prepare_captures_snapshot_without_refreshing_deleted_source(self):
        selected = self.author()
        state = self.base / "prepared"
        operation = self.origin.prepare(self.head, state=state, operation_id="chosen")
        self.author(value=2)
        self.head.delete()
        self.assertEqual(operation.resume().id, selected.id)
        self.assertEqual(self.remote_tip(), selected.id)
        self.assertEqual(operation.operation_id, "chosen")
        self.assertTrue(state.exists())
        self.assertTrue(operation.remote_acknowledged)
        self.assertNotIn("main", self.repo.refs.heads)

    def test_paused_default_state_retained_resume_overrides_budget_and_cleans(self):
        self.author()
        with self.assertRaises(dml.PausedError) as caught:
            self.origin.with_options(piece_budget=0).push(self.head)
        operation = caught.exception.operation
        self.assertTrue(operation.state_path.is_dir())
        self.assertFalse(operation.remote_acknowledged)
        self.assertNotIn("main", self.repo.refs.remotes["origin"].heads)
        with dml.open(self.remote) as repo:
            self.assertNotIn("main", repo.refs.heads)
        loaded = dml.SyncOperation.load(operation.state_path, repository=self.repo)
        self.assertEqual(loaded.operation_id, operation.operation_id)
        self.assertEqual(loaded.resume().id, self.head.id)
        self.assertFalse(operation.state_path.exists())

    def test_copied_state_rejects_without_rebinding_or_cleanup(self):
        for automatic in (True, False):
            operation = self.origin.prepare(self.head, state=None if automatic else self.base / "explicit-copy-source")
            original = operation.state_path
            copied = self.base / ("copied-auto-state" if automatic else "copied-explicit-state")
            shutil.copytree(original, copied)
            try:
                before = {path.relative_to(copied): path.read_bytes() for path in copied.rglob("*") if path.is_file()}
                with self.assertRaises(dml.DmlError):
                    dml.SyncOperation.load(copied, repository=self.repo)
                self.assertEqual(before, {path.relative_to(copied): path.read_bytes()
                                          for path in copied.rglob("*") if path.is_file()})
                self.assertTrue(original.is_dir())
                self.assertEqual(dml.inspect_state(copied).entries[0].classification, "corrupt_or_foreign")
            finally:
                operation._state.close()
                if automatic:
                    shutil.rmtree(original)

    def test_state_symlink_ancestor_rejects_before_capture(self):
        from daggerml import _porcelain_sync as porcelain
        linked = self.base / "state-parent-link"
        try:
            linked.symlink_to(self.base, target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("directory symlinks unavailable")
        with patch.object(porcelain, "capture", side_effect=AssertionError("captured before no-follow check")):
            with self.assertRaises(dml.DmlError):
                self.origin.prepare(self.head, state=linked / "never-created")
        self.assertFalse((self.base / "never-created").exists())

    def test_success_default_state_removed_and_explicit_state_never_removed(self):
        auto = self.origin.prepare(self.head)
        self.assertTrue(auto.state_path.exists())
        auto.resume()
        self.assertFalse(auto.state_path.exists())
        self.author()
        explicit = self.origin.prepare(self.head, state=self.base / "explicit")
        explicit.resume()
        self.assertTrue(explicit.state_path.exists())

    def test_load_offline_and_lookup_payload_free_without_local_repository(self):
        operation = self.origin.prepare(self.head, state=self.base / "lookup")
        operation.resume()
        expected = self.head.id
        self.repo.close()
        shutil.rmtree(self.local)
        shutil.rmtree(operation.state_path / "data")
        before = {path.name: path.read_bytes() for path in operation.state_path.iterdir()}
        loaded = dml.SyncOperation.load(operation.state_path)
        self.assertEqual(loaded.lookup(), expected)
        self.assertTrue(loaded.remote_acknowledged)
        self.assertEqual(before, {path.name: path.read_bytes() for path in operation.state_path.iterdir()})
        with self.assertRaises(dml.InvalidStateError):
            loaded.resume()

    def test_cross_process_load_resume_and_lookup(self):
        operation = self.origin.prepare(self.head, state=self.base / "process")
        expected = self.head.id.hex()
        self.repo.close()
        code = """import daggerml as dml,sys
with dml.open(sys.argv[1]) as repo:
    operation=dml.SyncOperation.load(sys.argv[2],repository=repo)
    print(operation.resume().id.hex())
print(dml.SyncOperation.load(sys.argv[2]).lookup().hex())
"""
        child = subprocess.run([sys.executable, "-B", "-c", code, str(self.local), str(operation.state_path)],
                               check=True, capture_output=True, text=True)
        self.assertEqual(child.stdout.splitlines(), [expected, expected])
        self.repo = dml.open(self.local)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id.hex(), expected)

    def test_load_requires_attachment_and_checks_physical_identity_before_network(self):
        operation = self.origin.prepare(self.head, state=self.base / "attachment")
        loaded = dml.SyncOperation.load(operation.state_path)
        with self.assertRaises(dml.InvalidStateError):
            loaded.resume()
        with dml.open(self.other) as other:
            with self.assertRaises(dml.ConflictError):
                loaded.resume(repository=other)
        self.assertTrue(operation.state_path.exists())
        self.assertEqual(loaded.resume(repository=self.repo).id, self.head.id)

    def test_envelope_and_intent_tampering_rejects_offline(self):
        for name in ("intent.json", "seal.json"):
            operation = self.origin.prepare(self.head, state=self.base / name.replace(".", "-"))
            path = operation.state_path / name
            original = json.loads(path.read_text())
            original["extra"] = "changed"
            path.write_text(json.dumps(original, sort_keys=True, separators=(",", ":"),
                                       ensure_ascii=True, allow_nan=False))
            with self.subTest(name=name), self.assertRaises(dml.DmlError):
                dml.SyncOperation.load(operation.state_path)

    def test_legacy_porcelain_versions_reject_offline_without_rewriting_state(self):
        import hashlib
        from daggerml._sync_files import encoded
        for version, batch in ((1, False), (2, False), (1, True), (2, True)):
            operation = self.origin.prepare([self.head] if batch else self.head,
                                            state=self.base / f"legacy-envelope-{version}-{batch}")
            legacy = {"version": version, "local_repository": str(self.local), "operation_id": operation.operation_id}
            (operation.state_path / "porcelain.json").write_bytes(encoded(legacy))
            (operation.state_path / "porcelain-seal.json").write_bytes(
                encoded({"porcelain_sha256": hashlib.sha256(encoded(legacy)).hexdigest()}))
            def snapshot():
                return {path.relative_to(operation.state_path).as_posix(): path.read_bytes()
                        for path in operation.state_path.rglob("*") if path.is_file()}
            before = snapshot()
            with patch.object(wire, "endpoint", side_effect=AssertionError("legacy state opened endpoint")):
                for call in (lambda: dml.SyncOperation.load(operation.state_path), operation.resume):
                    with self.subTest(version=version, batch=batch), self.assertRaises(dml.DmlError):
                        call()
            self.assertEqual(snapshot(), before)

    def test_direct_selector_invalid_operands_and_invalid_load_paths_reject_offline(self):
        state = self.base / "invalid-selector"
        for kind, name in (("heads", "main"), ("head", "bad/name"), ("tag", "")):
            with self.subTest(kind=kind, name=name), self.assertRaises(dml.InvalidArgumentError):
                dml.RemoteRef(self.origin, kind, name).fetch(state=state)
            self.assertFalse(state.exists())
        for value in (None, 3, b"bytes-path", object()):
            with self.subTest(path=type(value)), self.assertRaises(dml.InvalidArgumentError):
                dml.SyncOperation.load(value)

    def test_runtime_options_external_replaced_and_not_serialized(self):
        marker = "SECRET-runtime-only"
        operation = self.origin.with_options(runtime_options={"token": marker}, timeout=3).prepare(
            self.head, state=self.base / "options", runtime_options={"different": marker}, timeout=None)
        contents = b"".join(path.read_bytes() for path in operation.state_path.iterdir() if path.is_file())
        self.assertNotIn(marker.encode(), contents)
        self.assertNotIn(marker, repr(operation))
        self.assertNotIn(b"timeout", contents)
        self.assertEqual(operation.resume().id, self.head.id)

    def test_stale_definition_before_execution_refuses_original_and_replacement_targets(self):
        operation = self.origin.prepare(self.head, state=self.base / "pin")
        self.origin.retarget(dml.FilesystemRemote(str(self.other)))
        with self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertFalse(operation.remote_acknowledged)
        for path in (self.remote, self.other):
            with dml.open(path) as repo:
                self.assertEqual(list(repo.refs.heads), [])

    def test_confirmed_ack_then_tracking_conflict_is_preserved_not_hidden_same_tip(self):
        operation = self.origin.prepare(self.head, state=self.base / "tracking-conflict")
        with self.repo._transaction(write=True) as tx:
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", self.head.id, None)
        with self.assertRaises(dml.ConflictError) as caught:
            operation.resume()
        self.assertIs(caught.exception.operation, operation)
        self.assertTrue(operation.remote_acknowledged)
        self.assertTrue(operation.state_path.exists())
        self.assertEqual(self.remote_tip(), self.head.id)
        self.assertEqual(operation.lookup(), self.head.id)

    def test_confirmed_ack_then_retarget_is_reported_without_tracking_publication(self):
        operation = self.origin.prepare(self.head, state=self.base / "retarget-inflight")
        from daggerml import _sync_driver as driver
        integrate = driver._integrate_push
        def racing(*args, **kwargs):
            self.assertTrue(operation._state.info["acknowledged"])
            self.origin.retarget(dml.FilesystemRemote(str(self.other)))
            return integrate(*args, **kwargs)
        with patch.object(driver, "_integrate_push", racing), self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertTrue(operation.remote_acknowledged)
        self.assertEqual(self.remote_tip(), self.head.id)
        self.assertNotIn("main", self.repo.refs.remotes["origin"].heads)
        self.assertTrue(operation.state_path.exists())

    def test_unknown_does_not_advance_or_automatically_retry(self):
        operation = self.origin.prepare(self.head)
        with patch.object(wire, "resume", side_effect=SyncError("outcome_unknown")) as run:
            with self.assertRaises(dml.OutcomeUnknownError) as caught:
                operation.resume()
            self.assertEqual(run.call_count, 1)
        self.assertIs(caught.exception.operation, operation)
        self.assertFalse(operation.remote_acknowledged)
        self.assertTrue(operation.state_path.exists())
        self.assertNotIn("main", self.repo.refs.remotes["origin"].heads)
        shutil.rmtree(operation.state_path)

    def test_prior_paused_auto_state_survives_loaded_precheck_failure(self):
        self.author()
        with self.assertRaises(dml.PausedError) as caught:
            self.origin.push(self.head, piece_budget=0)
        operation = caught.exception.operation
        loaded = dml.SyncOperation.load(operation.state_path)
        with dml.open(self.other) as wrong:
            with self.assertRaises(dml.ConflictError):
                loaded.resume(repository=wrong)
        self.assertTrue(operation.state_path.exists())
        self.assertFalse((operation.state_path / "attempt.json").exists())
        self.assertEqual(loaded._state.info["classification"], "paused")
        self.assertEqual(loaded.resume(repository=self.repo).id, self.head.id)
        self.assertFalse(operation.state_path.exists())

    def test_confirmed_ack_survives_reload_and_repeat_resume_keeps_original_guard(self):
        operation = self.origin.prepare(self.head, state=self.base / "ack-reload")
        operation.resume()
        loaded = dml.SyncOperation.load(operation.state_path, repository=self.repo)
        self.assertTrue(loaded.remote_acknowledged)
        with self.assertRaises(dml.ConflictError):
            loaded.resume()
        self.assertTrue(operation.state_path.exists())
        self.assertTrue(loaded.remote_acknowledged)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, self.head.id)

    def test_ack_event_result_failure_preserves_known_ack_without_tracking(self):
        operation = self.origin.prepare(self.head)
        event = core.sync_driver_event
        def failed_result(handle, sequence, kind, **values):
            result = event(handle, sequence, kind, **values)
            if kind == "finish":
                raise OSError("test-only result failure after native clean ACK")
            return result
        # Native marker-allocation failure is exercised by installed_sync_driver;
        # this boundary loses the event result after the real clean FINISH.
        with patch.object(core, "sync_driver_event", failed_result), \
             self.assertRaises(dml.StorageError) as caught:
            operation.resume()
        self.assertIs(caught.exception.operation, operation)
        self.assertTrue(operation.remote_acknowledged)
        self.assertTrue(operation.state_path.exists())
        self.assertEqual(self.remote_tip(), self.head.id)
        self.assertNotIn("main", self.repo.refs.remotes["origin"].heads)
        loaded = dml.SyncOperation.load(operation.state_path)
        self.assertEqual(loaded.lookup(), self.head.id)
        self.assertEqual(loaded.resume(repository=self.repo).id, self.head.id)
        self.assertFalse(operation.state_path.exists())

    def test_known_native_ack_survives_failed_state_reinspection(self):
        operation = self.origin.prepare(self.head, state=self.base / "ack-inspect")
        error = OSError("native finalized ACK marker failed")
        error.remote_acknowledged = True
        inspection = OSError("state reinspection failed")
        with patch.object(type(operation._state), "info", new_callable=PropertyMock, side_effect=inspection):
            operation._failed(error, operation._state.intent, True)
        self.assertTrue(operation.remote_acknowledged)
        self.assertIs(error.cleanup_error, inspection)
        self.assertTrue(operation.state_path.exists())

    def test_fetch_attempt_follows_clean_close_and_integrated_follows_receiving_commit(self):
        self.author()
        self.origin.push(self.head)
        with dml.open(self.base / "ordered-receiver", create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            state = self.base / "ordered-fetch"
            event, importer = core.sync_driver_event, core.repo_import_file_tracking_remote_expected
            observed, closed = [], set()
            def native_event(handle, sequence, kind, **values):
                if kind == "attempt":
                    self.assertEqual(core.sync_driver_next(handle)["kind"], "local_ready")
                    self.assertIn(handle, closed)
                    observed.append("local_attempt")
                elif kind == "integrated":
                    self.assertEqual(observed[-1], "committed")
                result = event(handle, sequence, kind, **values)
                if kind == "finish":
                    closed.add(handle)
                elif kind == "integrated":
                    observed.append("integrated")
                return result
            def receive(*args):
                self.assertEqual(observed, ["local_attempt"])
                with dml.SyncOperation.load(state)._state as saved:
                    self.assertTrue(saved.info["attempted"])
                    self.assertFalse(saved.info["completed"])
                result = importer(*args)
                observed.append("committed")
                return result
            with patch.object(core, "sync_driver_event", native_event), \
                 patch.object(core, "repo_import_file_tracking_remote_expected", receive), \
                 patch.object(core, "operation_complete", side_effect=AssertionError("Python completion")), \
                 patch.object(core, "operation_attempt", side_effect=AssertionError("Python attempt")):
                repo.remotes["origin"].refs.heads["main"].fetch(state=state)
            self.assertEqual(observed, ["local_attempt", "committed", "integrated"])
            loaded = dml.SyncOperation.load(state)
            self.assertTrue(loaded._state.info["completed"])

    def test_changed_lifecycle_marker_and_binding_reject_offline(self):
        operation = self.origin.prepare(self.head, state=self.base / "marker")
        with self.assertRaises(dml.PausedError):
            operation.resume(piece_budget=0)
        marker = operation.state_path / "lifecycle.json"
        value = json.loads(marker.read_text())
        value["intent_sha256"] = "0" * 64
        marker.write_text(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                     ensure_ascii=True, allow_nan=False))
        with self.assertRaises(dml.IntegrityError):
            dml.SyncOperation.load(operation.state_path)
        marker.unlink()
        binding = operation.state_path / "binding.json"
        binding.write_text(json.dumps({"intent_sha256": "wrong"}, sort_keys=True, separators=(",", ":"),
                                      ensure_ascii=True, allow_nan=False))
        with self.assertRaises(dml.IntegrityError):
            dml.SyncOperation.load(operation.state_path)

    def test_fetch_definition_changes_at_native_boundary_leave_objects_and_tracking_unchanged(self):
        selected = self.author()
        self.origin.push(self.head)
        with dml.open(self.base / "receiver", create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            origin = repo.remotes["origin"]
            with repo._transaction() as tx:
                before = core.txn_stats(tx)
            receive = core.repo_import_file_tracking_remote_expected
            def retarget_before_import(*args):
                origin.retarget(dml.FilesystemRemote(str(self.other)))
                return receive(*args)
            with patch.object(core, "repo_import_file_tracking_remote_expected", retarget_before_import):
                with self.assertRaises(dml.ConflictError) as caught:
                    origin.refs.heads["main"].fetch(state=self.base / "racing-fetch")
            self.assertIsNotNone(caught.exception.operation)
            self.assertNotIn("main", repo.refs.remotes["origin"].heads)
            with repo._transaction() as tx:
                after = core.txn_stats(tx)
            for family in ("datums", "nodes", "dags", "trees", "commits", "heads", "tracking", "tags"):
                self.assertEqual(before[family], after[family])
            self.assertNotEqual(repo.refs.heads["main"].id, selected.id)

    def test_fetch_typed_snapshots_only_and_exact_selected_pin(self):
        selected = self.author()
        self.origin.push(self.head)
        self.repo.refs.tags["main"] = selected
        self.origin.push(self.repo.refs.tags["main"])
        receiver = self.base / "receiver"
        with dml.open(receiver, create=True) as repo:
            initial = repo.refs.heads["main"].id
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            origin = repo.remotes["origin"]
            head = origin.refs.heads["main"].fetch(selected.id)
            tag = origin.refs.tags["main"].fetch(commit=head)
            self.assertEqual(head.id, selected.id)
            self.assertEqual(tag.id, selected.id)
            self.assertIsNone(tag.tag_name)
            self.assertEqual(repo.refs.heads["main"].id, initial)
            self.assertEqual(list(repo.refs.tags), [])
            with self.assertRaises(dml.DmlError):
                origin.refs.heads["main"].fetch(bytes(16))
            self.assertEqual(repo.refs.remotes["origin"].heads["main"].id, selected.id)

    def test_paused_fetch_operation_id_and_guarded_resume(self):
        selected = self.author()
        self.origin.push(self.head)
        receiver = self.base / "receiver"
        with dml.open(receiver, create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            with self.assertRaises(dml.PausedError) as caught:
                repo.remotes["origin"].refs.heads["main"].fetch(piece_budget=0, operation_id="fetch-id")
            operation = caught.exception.operation
            self.assertEqual(operation.operation_id, "fetch-id")
            self.assertNotIn("main", repo.refs.remotes["origin"].heads)
            with self.assertRaises(dml.InvalidArgumentError):
                operation.lookup()
            self.assertEqual(operation.resume(piece_budget=None).id, selected.id)
            self.assertFalse(operation.state_path.exists())

    def test_bulk_preserves_equal_id_names_and_kinds_without_pruning(self):
        self.origin.push(self.head)
        for name in ("one", "two"):
            self.repo.refs.tags[name] = self.head
            self.origin.push(self.repo.refs.tags[name])
        result = self.origin.fetch()
        self.assertEqual(set(result), {"heads", "tags"})
        self.assertEqual(set(result["heads"]), {"main"})
        self.assertEqual(set(result["tags"]), {"one", "two"})
        self.assertEqual(result["tags"]["one"].id, result["tags"]["two"].id)
        self.assertIsNone(result["tags"]["one"].tag_name)
        self.assertEqual(set(self.repo.remotes.fetch()), {"origin"})

    def test_bulk_late_selection_failure_leaves_all_tracking_unchanged(self):
        self.author()
        self.origin.push(self.head)
        self.repo.refs.tags["later"] = self.head
        self.origin.push(self.repo.refs.tags["later"])
        with dml.open(self.base / "receiver", create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            origin = repo.remotes["origin"]
            local_before = repo.refs.heads["main"].id
            select = wire.LocalEndpoint.select_batch
            def remove_later_after_inventory(endpoint, updates):
                with dml.open(self.remote) as remote:
                    del remote.refs.tags["later"]
                return select(endpoint, updates)
            with patch.object(wire.LocalEndpoint, "select_batch", remove_later_after_inventory), self.assertRaises(dml.NotFoundError) as caught:
                repo.remotes.fetch()
            self.assertEqual(caught.exception.remote_name, "origin")
            self.assertFalse(hasattr(caught.exception, "remote_ref"))
            self.assertNotIn("main", repo.refs.remotes["origin"].heads)
            self.assertNotIn("later", repo.refs.remotes["origin"].tags)
            self.assertEqual(repo.refs.heads["main"].id, local_before)
            self.assertEqual(list(repo.refs.tags), [])

    def test_pull_fast_forward_and_divergence_keeps_tracking(self):
        self.origin.push(self.head)
        receiver = self.base / "receiver"
        with dml.open(receiver, create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            head = repo.refs.heads["main"]
            selected = self.author("upstream", 1)
            self.origin.push(self.head)
            self.assertEqual(repo.remotes["origin"].pull(head).id, selected.id)
            with head.dag("local") as dag:
                dag.commit(2)
            local = head.id
            upstream = self.author("another", 3)
            self.origin.push(self.head)
            with self.assertRaises(dml.MergeConflictError):
                repo.remotes["origin"].pull(head)
            self.assertEqual(head.id, local)
            self.assertEqual(repo.refs.remotes["origin"].heads["main"].id, upstream.id)
            merged = repo.remotes["origin"].pull(head, ff_only=False, strict=True)
            self.assertEqual(tuple(parent.id for parent in merged.parents), (local, upstream.id))
            self.assertEqual(head["local"].value, 2)
            self.assertEqual(head["another"].value, 3)

    def test_pull_default_ours_merge_and_strict_conflict_preserve_fetched_tracking(self):
        base = self.author("same", 0)
        self.origin.push(self.head)
        with dml.open(self.base / "receiver", create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            origin = repo.remotes["origin"]
            head = repo.refs.heads["main"]
            self.assertEqual(origin.pull(head).id, base.id)
            with head.dag("same") as dag:
                dag.commit(1)
            with head.dag("local") as dag:
                local = dag.commit(2)
            self.author("same", 3)
            upstream = self.author("remote", 4)
            self.origin.push(self.head)
            for options in ({}, {"ff_only": False, "strict": True}):
                with self.subTest(options=options), self.assertRaises(dml.MergeConflictError):
                    origin.pull(head, **options)
                self.assertEqual(head.commit, local)
                self.assertEqual(repo.refs.heads["main"].commit, local)
                self.assertEqual(repo.refs.remotes["origin"].heads["main"].id, upstream.id)
            merged = origin.pull(head, ff_only=False)
            self.assertEqual(tuple(parent.id for parent in merged.parents), (local.id, upstream.id))
            self.assertEqual(head["same"].value, 1)
            self.assertEqual(head["local"].value, 2)
            self.assertEqual(head["remote"].value, 4)
            self.assertEqual(repo.refs.remotes["origin"].heads["main"].id, upstream.id)
            self.assertEqual(self.remote_tip(), upstream.id)

    def test_pull_strict_and_ff_only_require_exact_bools_before_fetch_or_state(self):
        state = self.base / "invalid-pull"
        with patch.object(wire, "endpoint", side_effect=AssertionError("invalid pull performed IO")):
            for option in ("strict", "ff_only"):
                for value in (None, 0, 1, "yes", object()):
                    with self.subTest(option=option, value=value), self.assertRaises(dml.InvalidArgumentError):
                        self.origin.pull(self.head, state=state, **{option: value})
                    self.assertFalse(state.exists())
        self.assertEqual(list(self.repo.refs.remotes), [])

    def test_pull_rejects_same_handle_changed_during_fetch_and_keeps_tracking(self):
        from daggerml import _porcelain_sync as porcelain
        self.origin.push(self.head)
        with dml.open(self.base / "receiver", create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            head = repo.refs.heads["main"]
            selected = self.author("upstream", 1)
            self.origin.push(self.head)
            fetch = porcelain.fetch
            advanced = []
            def mutate_after_fetch(*args, **kwargs):
                result = fetch(*args, **kwargs)
                with head.dag("during") as dag:
                    advanced.append(dag.commit(2).id)
                return result
            with patch.object(porcelain, "fetch", mutate_after_fetch), self.assertRaises(dml.ConflictError):
                repo.remotes["origin"].pull(head, ff_only=False, strict=False)
            self.assertEqual(head.id, advanced[0])
            self.assertEqual(repo.refs.remotes["origin"].heads["main"].id, selected.id)

    def test_delete_head_uses_tracking_guard_and_preserves_all_local_state(self):
        with self.assertRaises(dml.InvalidStateError):
            del self.origin.refs.heads["main"]
        self.origin.push(self.head)
        expected = self.head.id
        del self.origin.refs.heads["main"]
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, expected)
        self.assertEqual(self.head.id, expected)
        with dml.open(self.remote) as repo:
            self.assertNotIn("main", repo.refs.heads)
        with self.assertRaises(dml.InvalidStateError):
            del self.origin.refs.tags["main"]

    def test_delete_tag_uses_only_tracking_tag_and_preserves_heads_tags_receipts(self):
        self.origin.push(self.head)
        self.repo.refs.tags["main"] = self.head
        self.repo.refs.tags["other"] = self.head
        # A tracking head and a same-named local tag are not a tag delete guard.
        with self.assertRaises(dml.InvalidStateError):
            del self.origin.refs.tags["main"]
        self.origin.push(self.repo.refs.tags["main"])
        self.origin.push(self.repo.refs.tags["other"])
        expected = self.head.id
        endpoint = wire.LocalEndpoint(self.remote)
        receipts = endpoint.list_receipts()
        del self.origin.refs.tags["main"]
        self.assertEqual(self.repo.refs.tags["main"].id, expected)
        self.assertEqual(self.repo.refs.remotes["origin"].tags["main"].id, expected)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, expected)
        self.assertEqual(self.head.id, expected)
        self.assertEqual(endpoint.list_receipts(), receipts)
        with dml.open(self.remote) as remote:
            self.assertNotIn("main", remote.refs.tags)
            self.assertEqual(remote.refs.tags["other"].id, expected)
            self.assertEqual(remote.refs.heads["main"].id, expected)
        with self.assertRaises(dml.NotFoundError):
            del self.origin.refs.tags["main"]

    def test_delete_tag_stale_tracking_and_retargeted_definition_fail_closed(self):
        from daggerml import _porcelain_sync as porcelain
        self.repo.refs.tags["release"] = self.head
        self.origin.push(self.repo.refs.tags["release"])
        old = self.head.id
        changed = self.author()
        with dml.open(self.remote) as remote:
            del remote.refs.tags["release"]
        # Recreate from a different local tag snapshot via the real endpoint,
        # then restore the old tracking observation to exercise stale deletion.
        del self.repo.refs.tags["release"]
        self.repo.refs.tags["release"] = changed
        self.origin.push(self.repo.refs.tags["release"])
        with self.repo._transaction(write=True) as tx:
            core.txn_tracking_tag_advance_expected(tx, b"origin", b"release", old, changed.id)
        with self.assertRaises(dml.InvalidStateError):
            del self.origin.refs.tags["release"]
        self.assertEqual(self.remote_tip("tags", "release"), changed.id)
        pinned = self.origin
        pinned.retarget(dml.FilesystemRemote(str(self.other)), expected_tracking_tags=[
            ("release", self.repo.refs.remotes["origin"].tags["release"])])
        with patch.object(porcelain.sync, "endpoint", side_effect=AssertionError("network before definition guard")):
            with self.assertRaises(dml.ConflictError):
                del pinned.refs.tags["release"]

    def test_delete_tag_rejects_self_and_already_open_targets_before_mutation(self):
        self.repo.refs.tags["release"] = self.head
        self.origin.push(self.repo.refs.tags["release"])
        with dml.open(self.remote):
            with self.assertRaises(dml.InvalidStateError):
                del self.origin.refs.tags["release"]
        self.repo.remotes["self"] = dml.FilesystemRemote(str(self.local))
        with self.assertRaises(dml.InvalidArgumentError):
            del self.repo.remotes["self"].refs.tags["release"]
        self.assertEqual(self.remote_tip("tags", "release"), self.head.id)

    def test_replaced_live_repository_path_rejects_prepare_and_resume_before_network(self):
        import os
        operation = self.origin.prepare(self.head, state=self.base / "replace-operation")
        retired = self.base / "retired"
        try:
            self.local.rename(retired)
        except OSError as error:
            if os.name != "nt":
                raise
            self.assertTrue(isinstance(error, PermissionError) or getattr(error, "winerror", None) in (5, 32, 33))
            # Windows may prevent the replacement through native file-sharing
            # rules. Observe that real prevention, then prove the still-original
            # identity remains usable; this is not a skipped changed-path case.
            self.repo._ensure_identity()
            untouched = self.origin.prepare(self.head, state=self.base / "denied-replacement-prepare")
            self.assertTrue(untouched.state_path.exists())
            restored = dml.SyncOperation.load(operation.state_path, repository=self.repo)
            self.assertEqual(restored.resume().id, self.head.id)
            self.assertEqual(self.remote_tip(), self.head.id)
            return
        try:
            with dml.open(self.local, create=True):
                with self.assertRaises(dml.ConflictError):
                    self.origin.prepare(self.head, state=self.base / "replacement-state")
                with self.assertRaises(dml.ConflictError):
                    operation.resume()
                self.assertFalse((self.base / "replacement-state").exists())
                self.assertTrue(operation.state_path.exists())
                with dml.open(self.remote) as remote:
                    self.assertEqual(list(remote.refs.heads), [])
        finally:
            shutil.rmtree(self.local)
            retired.rename(self.local)

    def test_live_repository_registry_rejects_direct_symlink_hardlink_and_endpoint_aliases(self):
        import os
        with self.assertRaises(dml.InvalidStateError):
            dml.open(self.local)
        peer = dml.open(self.remote)
        try:
            with self.assertRaises(dml.InvalidStateError):
                self.origin.prepare(self.head, state=self.base / "live-target")
            self.assertFalse((self.base / "live-target").exists())
            aliases = []
            symlink = self.base / "live-symlink"
            try:
                symlink.symlink_to(self.remote, target_is_directory=True)
                aliases.append(symlink)
            except OSError:
                pass
            hardlink = self.base / "live-hardlink"
            hardlink.mkdir()
            try:
                os.link(self.remote / "data.mdb", hardlink / "data.mdb")
                aliases.append(hardlink)
            except OSError:
                pass
            for index, alias in enumerate(aliases):
                with self.subTest(alias=index), self.assertRaises(dml.InvalidStateError):
                    dml.open(alias)
                self.repo.remotes[f"alias{index}"] = dml.FilesystemRemote(str(alias))
                with self.assertRaises(dml.InvalidStateError):
                    self.repo.remotes[f"alias{index}"].refs.heads["main"].fetch()
        finally:
            peer.close()
        self.assertEqual(self.origin.push(self.head).id, self.head.id)

    def test_registry_is_weak_and_successful_close_releases_identity(self):
        import gc
        import weakref
        peer = dml.open(self.remote)
        reference = weakref.ref(peer)
        peer.close()
        del peer
        gc.collect()
        self.assertIsNone(reference())
        with dml.open(self.remote) as reopened:
            self.assertEqual(list(reopened.refs.heads), [])

    def test_filesystem_self_alias_rejected_before_state_capture(self):
        self.repo.remotes["self"] = dml.FilesystemRemote(str(self.local))
        state = self.base / "self-state"
        with self.assertRaises(dml.InvalidArgumentError):
            self.repo.remotes["self"].prepare(self.head, state=state)
        self.assertFalse(state.exists())
        if hasattr(Path, "symlink_to"):
            alias = self.base / "alias"
            try:
                alias.symlink_to(self.local, target_is_directory=True)
            except OSError:
                return
            self.repo.remotes["alias"] = dml.FilesystemRemote(str(alias))
            with self.assertRaises(dml.InvalidArgumentError):
                self.repo.remotes["alias"].refs.heads["main"].fetch(state=state)
            self.assertFalse(state.exists())


if __name__ == "__main__":
    unittest.main()

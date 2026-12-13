"""Offline state administration over real sealed single and batch operations."""

from dataclasses import FrozenInstanceError
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import _incremental_sync as sync
from daggerml._operation import State
from daggerml._sync_files import SyncError
from runpy import run_path
partial_cleanup = run_path(str(Path(__file__).with_name("admin_fault_adapter.py")))["partial_cleanup"]


class StateAdminTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.path = Path(self.temp.name).resolve()
        self.repo = dml.open(self.path / "local", create=True)
        with dml.open(self.path / "remote", create=True, default_branch=None):
            pass
        self.repo.remotes["origin"] = dml.FilesystemRemote(str(self.path / "remote"))
        self.origin = self.repo.remotes["origin"]
        self.head = self.repo.refs.heads["main"]
        with self.head.dag("value") as dag:
            dag.commit(42)

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def prepare(self, name="state", batch=False):
        return self.origin.prepare([self.head] if batch else self.head, state=self.path / name,
                                   operation_id=name.replace("/", "-"))

    def test_prepared_single_and_batch_require_explicit_unresolved_ack(self):
        for batch in (False, True):
            operation = self.prepare("batch" if batch else "single", batch)
            report = dml.inspect_state(operation.state_path)
            self.assertIsInstance(report, dml.StateReport)
            self.assertEqual(report.entries[0].classification, "paused")
            self.assertIsNotNone(report.token)
            self.assertFalse(report.cleanup_allowed)
            with self.assertRaises(FrozenInstanceError):
                report.token = "bad"
            with self.assertRaises(dml.InvalidStateError):
                operation.discard()
            removed = operation.discard(allow_unresolved=True)
            self.assertEqual(removed.removed_states, 1)
            self.assertGreater(removed.removed_files, 2)
            self.assertFalse(operation.state_path.exists())

    def test_completed_parent_cleanup_exact_path_content_and_identity_token(self):
        parent = self.path / "states"
        parent.mkdir()
        for index, batch in enumerate((False, True)):
            operation = self.prepare(f"states/s{index}", batch)
            operation.resume()
        report = dml.inspect_state(parent)
        self.assertEqual([row.classification for row in report.entries], ["completed", "completed"])
        self.assertTrue(report.cleanup_allowed)
        state = parent / "s0" / "lifecycle.json"
        original = state.read_bytes()
        info = state.stat()
        # Valid canonical state can still change filesystem identity metadata.
        os.utime(state, ns=(info.st_atime_ns, info.st_mtime_ns + 1_000_000_000))
        self.assertEqual(state.read_bytes(), original)
        with self.assertRaises(dml.InvalidStateError):
            dml.cleanup_state(parent, expected=report.token)
        report = dml.inspect_state(parent)
        result = dml.cleanup_state(parent, expected=report.token)
        self.assertEqual(result.removed_states, 2)
        self.assertEqual(list(parent.iterdir()), [])
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, self.head.id)

    def test_noncanonical_saved_json_is_corrupt_and_never_cleaned(self):
        operation = self.prepare("noncanonical")
        token = dml.inspect_state(operation.state_path).token
        seal = operation.state_path / "seal.json"
        seal.write_bytes(seal.read_bytes() + b" ")
        report = dml.inspect_state(operation.state_path)
        self.assertEqual(report.entries[0].classification, "corrupt_or_foreign")
        self.assertIsNone(report.token)
        self.assertFalse(report.cleanup_allowed)
        with self.assertRaises(dml.IntegrityError):
            dml.SyncOperation.load(operation.state_path)
        with self.assertRaises(dml.InvalidStateError):
            dml.cleanup_state(operation.state_path, expected=token, include_unresolved=True)
        self.assertTrue(seal.exists())

    def test_paused_unknown_and_pre_mutation_failures_never_implicitly_retry(self):
        operation = self.prepare("paused")
        with self.assertRaises(dml.PausedError):
            operation.resume(piece_budget=1)
        self.assertEqual(dml.inspect_state(operation.state_path).entries[0].classification, "paused")
        original = sync.LocalEndpoint.publish
        calls = []
        def lost(endpoint, intent):
            calls.append(intent["operation_id"])
            original(endpoint, intent)
            raise SyncError("outcome_unknown", "lost reply")
        unknown = self.prepare("unknown")
        with patch.object(sync.LocalEndpoint, "publish", lost), self.assertRaises(dml.OutcomeUnknownError):
            unknown.resume()
        with patch.object(sync, "endpoint", side_effect=AssertionError("admin opened endpoint")):
            report = dml.inspect_state(unknown.state_path)
            self.assertEqual(report.entries[0].classification, "outcome_unknown")
            with self.assertRaises(dml.InvalidStateError):
                unknown.discard()
            unknown.discard(allow_unresolved=True)
        self.assertEqual(calls, ["unknown"])
        failed = self.prepare("failed")
        with patch.object(sync, "endpoint", side_effect=SyncError("unsupported_profile")):
            with self.assertRaises(dml.UnsupportedProfileError):
                failed.resume()
        self.assertEqual(dml.inspect_state(failed.state_path).entries[0].classification, "pre_mutation_failed")
        failed.discard()

    def test_lifecycle_adapter_preserves_native_failure_without_host_persistence(self):
        from daggerml import core
        operation = self.prepare("atomic-marker")
        state = operation.state_path
        def snapshot():
            return {path.relative_to(state).as_posix(): path.read_bytes()
                    for path in state.rglob("*") if path.is_file()}
        before = snapshot()
        # Native focused tests inject write/fsync/rename faults at the actual owner.
        # This boundary check verifies the adapter does not substitute Python I/O.
        with patch.object(core, "operation_pre_mutation_failed", side_effect=core.Error("storage_error")), \
             patch.object(os, "replace", side_effect=AssertionError("host persistence")), \
             self.assertRaises(core.Error):
            with State(state) as saved:
                saved.mark("pre_mutation_failed")
        self.assertEqual(snapshot(), before)
        with State(state) as saved:
            self.assertEqual(saved.info["classification"], "paused")
            saved.mark("pre_mutation_failed")
            self.assertEqual(saved.info["classification"], "pre_mutation_failed")

    def test_foreign_and_corrupt_entries_block_entire_parent_without_reading_foreign(self):
        parent = self.path / "states"
        parent.mkdir()
        self.prepare("states/valid")
        unknown = parent / "foreign"
        unknown.write_bytes(b"do not touch")
        report = dml.inspect_state(parent)
        self.assertIsNone(report.token)
        self.assertEqual({row.classification for row in report.entries}, {"paused", "corrupt_or_foreign"})
        with self.assertRaises(dml.InvalidStateError):
            dml.cleanup_state(parent, expected="0" * 64, include_unresolved=True)
        self.assertEqual(unknown.read_bytes(), b"do not touch")
        unknown.unlink()
        (parent / "valid" / "seal.json").write_text("{}")
        self.assertEqual(dml.inspect_state(parent).entries[0].classification, "corrupt_or_foreign")
        self.assertTrue((parent / "valid" / "data").exists())

    def test_symlink_hardlink_unknown_nested_and_changed_batch_envelopes_fail_closed(self):
        operation = self.prepare("batch", True)
        state = operation.state_path
        manifest = next((state / "data" / "manifests").iterdir())
        self.assertIn(b"DMLM 1", b"".join(path.read_bytes()[:7] for path in (state / "data" / "manifests").iterdir()))
        outside = self.path / "outside"
        outside.write_bytes(b"untouched")
        try:
            (state / "foreign-link").symlink_to(outside)
        except (OSError, NotImplementedError):
            pass
        else:
            self.assertIsNone(dml.inspect_state(state).token)
            (state / "foreign-link").unlink()
        import os
        try:
            os.link(outside, state / "binding.json")
        except OSError:
            pass
        else:
            self.assertIsNone(dml.inspect_state(state).token)
            (state / "binding.json").unlink()
        nested = state / "data" / "unknown"
        nested.mkdir()
        (nested / "opaque").write_bytes(b"foreign")
        self.assertIsNone(dml.inspect_state(state).token)
        (nested / "opaque").unlink()
        nested.rmdir()
        envelope = state / "intent.json"
        value = json.loads(envelope.read_bytes())
        value["local"]["tracking_expected"][0]["expected"] = "0" * 32
        envelope.write_text(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                       ensure_ascii=True, allow_nan=False))
        self.assertIsNone(dml.inspect_state(state).token)
        self.assertEqual(outside.read_bytes(), b"untouched")
        self.assertTrue(manifest.exists())

    def test_cli_only_single_and_batch_lifecycle_completed_paused_unknown(self):
        from contextlib import redirect_stdout, redirect_stderr
        from io import StringIO
        from daggerml import cli
        for batch in (False, True):
            if batch:
                with self.head.dag("value") as dag:
                    dag.commit(43)
            if batch:
                self.repo.refs.heads["side"] = self.head
                state = self.origin.prepare([self.head, self.repo.refs.heads["side"]],
                                            state=self.path / "raw-batch").state_path
            else:
                state = self.prepare("raw-single").state_path
            value = sync.load_state(state)
            for metadata in state.glob("*.json"):
                metadata.unlink()
            sync.save_state(state, {**value, "local": None})
            with State(state) as saved:
                saved.mark("paused")
            def run(*options):
                with redirect_stdout(StringIO()), redirect_stderr(StringIO()):
                    return cli.main(["--json", *options, "resume", "--state", str(state)])
            self.assertEqual(run("--piece-budget", "1"), 1)
            self.assertEqual(dml.inspect_state(state).entries[0].classification, "paused")
            method = "publish_batch" if batch else "publish"
            original = getattr(sync.LocalEndpoint, method)
            def lost(endpoint, intent):
                original(endpoint, intent)
                raise SyncError("outcome_unknown")
            with patch.object(sync.LocalEndpoint, method, lost):
                self.assertEqual(run(), 1)
            self.assertEqual(dml.inspect_state(state).entries[0].classification, "outcome_unknown")
            # Explicit retry resolves the exact retained receipt; admin never retries.
            self.assertEqual(run(), 0)
            self.assertEqual(dml.inspect_state(state).entries[0].classification, "completed")
            token = dml.inspect_state(state).token
            dml.cleanup_state(state, expected=token)
            if not batch:
                from daggerml import core
                with self.repo._transaction(write=True) as tx:
                    core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", self.head.id, None)

    def test_acknowledgment_cannot_be_downgraded_to_safe_pre_mutation_failure(self):
        from daggerml import core
        from daggerml._sync_files import encoded
        operation = self.prepare("ack-contradiction")
        with self.repo._transaction(write=True) as tx:
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", self.head.id, None)
        with self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertTrue(operation.remote_acknowledged)
        token = dml.inspect_state(operation.state_path).token
        intent = sync.load_state(operation.state_path)
        marker = operation.state_path / "lifecycle.json"
        # Independent contradictory-state fixture, not a production marker builder.
        marker.write_bytes(encoded({"profile": "dml-operation-state-v1", "version": 1,
            "intent_sha256": core.operation_digest(encoded(intent)).hex(),
            "stage": "pre_mutation_failed"}))
        report = dml.inspect_state(operation.state_path)
        self.assertEqual(report.entries[0].classification, "corrupt_or_foreign")
        self.assertIsNone(report.token)
        self.assertFalse(report.cleanup_allowed)
        before = {path.name: path.read_bytes() for path in operation.state_path.glob("*.json")}
        with self.assertRaises(dml.InvalidStateError):
            dml.cleanup_state(operation.state_path, expected=token, include_unresolved=True)
        self.assertEqual(before, {path.name: path.read_bytes() for path in operation.state_path.glob("*.json")})
        with self.assertRaises(dml.IntegrityError):
            dml.SyncOperation.load(operation.state_path)

    def test_ack_then_tracking_conflict_stays_unresolved_and_lifecycle_tamper_blocks(self):
        operation = self.prepare()
        from daggerml import core
        with self.repo._transaction(write=True) as tx:
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", self.head.id, None)
        with self.assertRaises(dml.ConflictError):
            operation.resume()
        self.assertTrue(operation.remote_acknowledged)
        report = dml.inspect_state(operation.state_path)
        self.assertEqual(report.entries[0].classification, "paused")
        with self.assertRaises(dml.InvalidStateError):
            operation.discard()
        marker = operation.state_path / "lifecycle.json"
        value = json.loads(marker.read_bytes())
        value["intent_sha256"] = "0" * 64
        marker.write_text(json.dumps(value, sort_keys=True, separators=(",", ":"),
                                     ensure_ascii=True, allow_nan=False))
        self.assertEqual(dml.inspect_state(operation.state_path).entries[0].classification, "corrupt_or_foreign")

    def test_partial_unlink_requires_reinspection_and_preserves_outside(self):
        operation = self.prepare()
        state = operation.state_path
        report = dml.inspect_state(state)
        before = {path.relative_to(state).as_posix() for path in state.rglob("*") if path.is_file()}
        with partial_cleanup(), self.assertRaises(dml.StorageError) as failure:
            dml.cleanup_state(state, expected=report.token, include_unresolved=True)
        self.assertEqual(failure.exception.cleanup_result["removed_files"], 1)
        self.assertTrue(failure.exception.cleanup_result["reinspection_required"])
        after = {path.relative_to(state).as_posix() for path in state.rglob("*") if path.is_file()}
        self.assertEqual(set(failure.exception.cleanup_paths["files"]), before - after)
        self.assertEqual(failure.exception.cleanup_paths["directories"], ())
        with self.assertRaises(dml.InvalidStateError):
            dml.cleanup_state(state, expected=report.token, include_unresolved=True)
        refreshed = dml.inspect_state(state)
        self.assertNotEqual(refreshed.token, report.token)
        self.assertTrue(state.exists())
        self.assertTrue((self.path / "remote" / "data.mdb").exists())

    def test_invalid_paths_flags_and_root_aliases_reject(self):
        for value in (None, 7, "bad\0path"):
            with self.subTest(path=value), self.assertRaises(dml.InvalidArgumentError):
                dml.inspect_state(value)
        operation = self.prepare()
        token = dml.inspect_state(operation.state_path).token
        with self.assertRaises(dml.InvalidArgumentError):
            dml.cleanup_state(operation.state_path, expected=token, include_unresolved=1)
        alias = self.path / "alias"
        try:
            alias.symlink_to(operation.state_path, target_is_directory=True)
        except (OSError, NotImplementedError):
            pass
        else:
            with self.assertRaises(dml.InvalidStateError):
                dml.inspect_state(alias)
        self.assertTrue(operation.state_path.exists())

    def test_cli_inspect_cleanup_and_strict_tokens(self):
        operation = self.prepare()
        def cli(*args):
            return subprocess.run([sys.executable, "-B", "-m", "daggerml", "--json", "state", *args],
                                  capture_output=True, text=True)
        result = cli("inspect", str(operation.state_path))
        self.assertEqual(result.returncode, 0, result.stderr)
        token = json.loads(result.stdout)["token"]
        for arguments in (("--expected", token), ("--expected", "bad", "--include-unresolved")):
            self.assertNotEqual(cli("cleanup", str(operation.state_path), *arguments).returncode, 0)
        result = cli("cleanup", str(operation.state_path), "--expected", token, "--include-unresolved")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["removed_states"], 1)
        self.assertFalse(operation.state_path.exists())


if __name__ == "__main__":
    unittest.main()

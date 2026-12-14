"""Maintenance porcelain against native repositories and real adapter processes."""

import argparse
from dataclasses import FrozenInstanceError, fields
from io import BytesIO
from hashlib import sha256
import json
import os
import subprocess
from pathlib import Path
import shutil
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core, _incremental_sync as sync

HELPERS = {}


class MaintenanceTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.work = Path(self.temp.name).resolve()
        self.repo = dml.open(self.work / "local", create=True)
        self.main = self.repo.refs.heads["main"]
        self.remote_path = self.work / "remote"
        with dml.open(self.remote_path, create=True, default_branch=None):
            pass
        self.repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote_path))
        self.origin = self.repo.remotes["origin"]

    def tearDown(self):
        self.repo.close()
        self.temp.cleanup()

    def author(self, head=None, value=1):
        head = self.main if head is None else head
        with head.dag("value") as dag:
            return dag.commit(value)

    def test_stats_and_integrity_are_frozen_detached_native_reports(self):
        self.author()
        stats = self.repo.stats()
        self.assertIsInstance(stats, dml.RepoStats)
        self.assertEqual(len(fields(stats)), 25)
        with self.repo._transaction() as tx:
            actual = core.txn_stats(tx)
        for field in fields(stats):
            # Reader occupancy is an environment statistic, not snapshot data.
            if field.name != "num_readers":
                self.assertEqual(getattr(stats, field.name), actual[field.name])
        with self.assertRaises(FrozenInstanceError):
            stats.commits = 10
        report = self.repo.check()
        self.assertIsInstance(report, dml.IntegrityReport)
        self.assertTrue(report.clean)
        self.assertIsNone(report.unreachable)
        selected = self.repo.check(include_unreachable=True)
        self.assertIsInstance(selected.unreachable, tuple)
        with self.assertRaises(FrozenInstanceError):
            selected.refs = 0
        saved = stats.commits
        self.author(value=2)
        self.assertEqual(stats.commits, saved)
        self.repo.close()
        self.assertTrue(report.clean)
        self.assertEqual(stats.commits, saved)

    def test_gc_retains_tags_and_tracking_and_removes_exact_unreachable_objects(self):
        selected = self.author()
        self.repo.refs.tags["keep"] = selected
        self.origin.push(self.main)
        self.repo.refs.heads["loose"] = self.main
        loose = self.author(self.repo.refs.heads["loose"], 99)
        del self.repo.refs.heads["loose"]
        before = self.repo.check(include_unreachable=True)
        self.assertIn((core.REC_COMMIT, loose.id), before.unreachable)
        self.assertGreater(self.repo.gc(), 0)
        after = self.repo.check(include_unreachable=True)
        self.assertTrue(after.clean)
        self.assertEqual(after.unreachable, ())
        self.assertEqual(self.repo.refs.tags["keep"].id, selected.id)
        self.assertEqual(self.repo.refs.remotes["origin"].heads["main"].id, selected.id)
        self.assertEqual(self.repo.gc(), 0)

    def test_compact_readonly_and_collision_guards(self):
        selected = self.author()
        destination = self.work / "copy"
        self.assertIsNone(self.repo.compact(destination))
        with dml.open(destination, read_only=True) as copy:
            self.assertTrue(copy.check().clean)
            self.assertEqual(copy.refs.heads["main"].id, selected.id)
            with self.assertRaises(dml.InvalidStateError):
                self.repo.compact(destination)
        for invalid in (None, 5, "bad\0path"):
            with self.subTest(invalid=invalid), self.assertRaises(dml.InvalidArgumentError):
                self.repo.compact(invalid)
        regular_file = self.work / "not-a-directory"
        regular_file.write_bytes(b"keep")
        with self.assertRaises(dml.DmlError):
            self.repo.compact(regular_file)
        self.assertEqual(regular_file.read_bytes(), b"keep")
        with self.assertRaises(dml.InvalidStateError):
            self.repo.compact(self.repo._path)
        self.repo.close()
        with dml.open(self.work / "local", read_only=True) as readonly:
            readonly.compact(self.work / "readonly-copy")
            self.assertTrue(readonly.check().clean)

    def test_history_parent_order_dedup_limit_raw_ids_and_repository_guard(self):
        root = self.main.commit
        self.repo.refs.heads["side"] = self.main
        first = self.author()
        side = self.author(self.repo.refs.heads["side"], 2)
        merged = self.main.merge(side)
        self.assertEqual(tuple(item.id for item in self.repo.log(merged)), (merged.id, first.id, root.id))
        all_ids = (merged.id, first.id, root.id, side.id)
        self.assertEqual(tuple(item.id for item in merged.history(all_parents=True)), all_ids)
        self.assertEqual(tuple(item.id for item in self.repo.log(merged.id, all_parents=True)), all_ids)
        self.assertEqual(self.repo.log(self.main, limit=0), ())
        self.assertEqual(len(merged.history(limit=2)), 2)
        before = self.repo.stats()
        with patch.object(core, "object_decode", side_effect=AssertionError("Python history walker")):
            self.assertEqual(tuple(item.id for item in self.repo.log(merged, all_parents=True)), all_ids)
        self.assertEqual(self.repo.stats().last_txn_id, before.last_txn_id)
        self.assertEqual(self.repo.stats().index, before.index)
        rows = []
        with self.repo._transaction() as tx:
            cursor = core.history_open(tx, merged.id, True, None)
            try:
                while True:
                    state, row = core.history_next(cursor)
                    if state != "row":
                        break
                    rows.append(row)
            finally:
                core.history_close(cursor)
        cli = subprocess.run([sys.executable, "-B", "-m", "daggerml", "-R", str(self.repo._path),
                              "--json", "log", "--commit", merged.id.hex(), "--all-parents",
                              "--max-count", str((1 << 64) - 1)],
                             capture_output=True, text=True, check=True)
        expected = [{"type": "commit", "id": row["id"].hex(), "tree": row["tree"].hex(),
                     "parents": [parent.hex() for parent in row["parents"]]} for row in rows]
        self.assertEqual(json.loads(cli.stdout), expected)
        self.assertEqual(tuple(row["id"] for row in rows), all_ids)
        for options in ({"limit": -1}, {"limit": True}, {"limit": 1.5}, {"limit": 1 << 64}, {"all_parents": 1}):
            with self.subTest(options=options), self.assertRaises(dml.InvalidArgumentError):
                self.repo.log(merged, **options)
        with dml.open(self.remote_path) as other:
            with self.assertRaises(dml.InvalidArgumentError):
                other.log(merged)
        self.repo.close()
        with self.assertRaises(dml.InvalidStateError):
            merged.history()

    def test_history_cleanup_reports_secondary_failure_without_replacing_primary(self):
        close = core.history_close

        def refusing(cursor):
            close(cursor)
            error = core.Error("resource_error", 5, "private scratch cleanup refused")
            error.cause, error.stage = "storage_error", "history.cleanup"
            error.cleanup_native_code, error.cleanup_detail = 5, "private scratch cleanup refused"
            raise error

        with patch.object(core, "history_close", side_effect=refusing):
            with self.assertRaises(dml.DmlError) as success_cleanup:
                self.repo.log(self.main)
            self.assertEqual(success_cleanup.exception.status, "resource_error")
            self.assertEqual(success_cleanup.exception.cleanup_native_code, 5)
            with self.assertRaises(dml.NotFoundError) as primary:
                self.repo.log(bytes(16))
            self.assertEqual(primary.exception.cause, "not_found")
            self.assertEqual(primary.exception.stage, "history.read")
            self.assertEqual(primary.exception.cleanup_native_code, 5)
            self.assertEqual(primary.exception.cleanup_detail, "private scratch cleanup refused")
        # Both checked-close paths still release the parent snapshot ownership.
        self.assertEqual(len(self.repo.log(self.main)), 1)

        class LockedError(Exception):
            def __setattr__(self, name, value):
                if name in {"cleanup_native_code", "cleanup_detail"}:
                    raise RuntimeError("diagnostic assignment refused")
                super().__setattr__(name, value)

        def memory_failure(cursor):
            close(cursor)
            raise MemoryError("cleanup result conversion")

        for error in (LookupError("primary"), LockedError("primary")):
            with patch.object(core, "history_close", side_effect=memory_failure), \
                    patch.object(core, "history_next", side_effect=error):
                with self.assertRaises(type(error)) as caught:
                    self.repo.log(self.main)
                self.assertIs(caught.exception, error)
            if type(error) is LookupError:
                self.assertEqual(error.cleanup_detail, "MemoryError")
        self.assertEqual(len(self.repo.log(self.main)), 1)

    def test_local_and_remote_receipt_reports_exact_prune_and_age(self):
        self.author()
        self.origin.prepare(self.main, state=self.work / "state", operation_id="receipt").resume()
        receipt = self.origin.receipts.inspect("receipt")
        self.assertIsInstance(receipt, dml.ReceiptInfo)
        self.assertEqual(receipt.updates[0].kind, "head")
        self.assertEqual(receipt.updates[0].target, self.main.id.hex())
        self.assertEqual(receipt.roots, (self.main.id.hex(),))
        self.assertEqual(self.origin.receipts.list(), [receipt])
        with self.assertRaises(FrozenInstanceError):
            receipt.token = "changed"
        stale = bytearray.fromhex(receipt.token)
        stale[8] ^= 1  # Structurally valid receipt with a different timestamp.
        with self.assertRaises(dml.InvalidStateError):
            self.origin.receipts.prune("receipt", expected=stale.hex())
        self.assertEqual(self.origin.receipts.inspect("receipt"), receipt)
        self.assertEqual(self.origin.receipts.prune_older_than("36500d"), 0)
        with patch("time.time", return_value=receipt.created_at + 2):
            self.assertEqual(self.origin.receipts.prune_older_than("1s"), 1)
        self.assertEqual(self.origin.receipts.list(), [])
        self.origin.push([self.main], operation_id="batch")
        batch = self.origin.receipts.inspect("batch")
        self.assertEqual(len(batch.updates), 1)
        self.assertEqual(batch.updates[0].kind, "head")
        self.origin.receipts.prune("batch", expected=batch.token)
        self.assertEqual(self.repo.receipts.list(), [])
        self.repo.close()
        with dml.open(self.remote_path) as peer:
            self.assertEqual(peer.receipts.list(), [])

    def test_local_receipt_list_inspection_and_prune_use_exact_stored_bytes(self):
        self.origin.push(self.main, operation_id="local-receipt")
        with dml.open(self.remote_path) as receiver:
            receipt = receiver.receipts.inspect("local-receipt")
            self.assertIsInstance(receipt, dml.ReceiptInfo)
            self.assertEqual(receiver.receipts.list(), [receipt])
            self.assertEqual(receipt.updates[0].target, self.main.id.hex())
            self.assertTrue(bytes.fromhex(receipt.token).startswith(b"DMLP\x01\x01"))
            receiver.receipts.prune("local-receipt", expected=receipt.token)
            self.assertEqual(receiver.receipts.list(), [])
            self.assertTrue(receiver.check().clean)
            self.assertEqual(receiver.refs.heads["main"].id, self.main.id)

    def test_staging_reports_cleanup_exact_guard_and_foreign_block(self):
        self.author()
        self.origin.push(self.main)
        sync.LocalEndpoint(self.remote_path).select("main", self.main.id.hex())
        report = self.origin.staging.inspect()
        self.assertIsInstance(report, dml.StagingReport)
        self.assertGreater(report.pieces.count, 0)
        self.assertGreater(report.manifests.count, 0)
        with self.assertRaises(FrozenInstanceError):
            report.pieces.count = 0
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.staging.cleanup(expected=report.token, quiescent=False)
        with self.assertRaises(dml.InvalidStateError):
            self.origin.staging.cleanup(expected="0" * 64)
        removed = self.origin.staging.cleanup(expected=report.token)
        self.assertGreater(removed.removed_files, 0)
        with self.assertRaises(dml.InvalidStateError):
            self.origin.staging.cleanup(expected=report.token)
        report = self.repo.staging.inspect()
        self.assertTrue(report.cleanup_allowed)
        self.assertEqual(self.repo.staging.cleanup(expected=report.token).removed_files, 0)
        sidecar = self.work / "local" / ".dml-incremental-sync-v1"
        sidecar.mkdir(exist_ok=True)
        (sidecar / "foreign").write_text("keep")
        blocked = self.repo.staging.inspect()
        self.assertFalse(blocked.cleanup_allowed)
        self.assertIsNone(blocked.token)
        self.assertEqual(blocked.issues[0].reason, "unexpected")
        with self.assertRaises(dml.InvalidStateError):
            self.repo.staging.cleanup(expected=report.token)
        self.assertEqual((sidecar / "foreign").read_text(), "keep")

    def test_remote_gc_native_pinning_self_and_open_target_guards(self):
        self.origin.push(self.main)
        inspected = self.origin.gc_inspect()
        self.assertIsInstance(inspected, dml.GcReport)
        self.assertEqual(inspected.backend, "native")
        self.assertTrue(inspected.clean)
        self.assertTrue(inspected.report.clean)
        self.assertIsInstance(inspected.stats, dml.RepoStats)
        self.assertEqual(self.origin.gc().removed, 0)
        with self.assertRaises(dml.InvalidArgumentError):
            self.origin.gc(expected="0" * 64, quiescent=True)
        self.repo.remotes["self"] = dml.FilesystemRemote(self.repo._path)
        with self.assertRaises(dml.InvalidArgumentError):
            self.repo.remotes["self"].gc_inspect()
        with dml.open(self.remote_path):
            with self.assertRaises(dml.InvalidStateError):
                self.origin.gc_inspect()
        pinned = self.origin
        pinned.retarget(dml.FilesystemRemote(str(self.work / "missing")),
                        expected_tracking=[("main", self.repo.refs.remotes["origin"].heads["main"])])
        with patch.object(sync, "endpoint", side_effect=AssertionError("IO before pin guard")):
            for action in (pinned.gc_inspect, pinned.gc, pinned.staging.inspect, pinned.receipts.list):
                with self.subTest(action=action), self.assertRaises(dml.ConflictError):
                    action()

    def test_readonly_remote_and_local_mutations_reject_before_endpoint(self):
        self.origin.push(self.main)
        self.repo.close()
        with dml.open(self.work / "local", read_only=True) as readonly:
            origin = readonly.remotes["origin"]
            report = readonly.staging.inspect()
            self.assertTrue(origin.gc_inspect().clean)
            self.assertTrue(origin.receipts.list())
            with patch.object(sync, "endpoint", side_effect=AssertionError("readonly network mutation")):
                mutations = [readonly.gc, lambda: readonly.staging.cleanup(expected=report.token), origin.gc,
                             lambda: origin.staging.cleanup(expected=report.token),
                             lambda: origin.receipts.prune("receipt", expected="00"),
                             lambda: origin.receipts.prune_older_than("36500d"),
                             lambda: readonly.receipts.prune_older_than("36500d")]
                for action in mutations:
                    with self.subTest(action=action), self.assertRaises(dml.InvalidStateError):
                        action()


class TransportMaintenanceTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.work = Path(self.temp.name).resolve()
        self.build = Path(core.__file__).resolve().parents[2]
        self.bin = self.work / "bin"
        self.bin.mkdir()
        suffix = ".exe" if os.name == "nt" else ""
        for source, destination in (("cli-ssh", "ssh"), ("dml-remote-testnative", "dml-remote-testnative"),
                                    ("dml-remote-testcas", "dml-remote-testcas")):
            shutil.copy2(HELPERS.get(source, self.build / (source + suffix)), self.bin / (destination + suffix))
        self.remote_path = self.work / "remote"
        with dml.open(self.remote_path, create=True, default_branch=None):
            pass
        self.repo = dml.open(self.work / "local", create=True)
        self.main = self.repo.refs.heads["main"]
        with self.main.dag("payload") as dag:
            dag.commit(bytes(range(256)) * 16)
        self.environment = patch.dict(os.environ, {
            "PATH": str(self.bin) + os.pathsep + os.environ.get("PATH", ""),
            "DML_TEST_PYTHON": sys.executable, "DML_TEST_ADAPTER_PYTHON": sys.executable,
            "DML_TEST_CLI_SSH_FIXTURE": str(Path(__file__).with_name("cli_ssh_fixture.py").resolve()),
            "DML_TEST_CLI_SSH_REPO": str(self.remote_path),
            "DML_TEST_CLI_SSH_LOG": str(self.work / "ssh.jsonl"),
        })
        self.environment.start()

    def tearDown(self):
        self.repo.close()
        self.environment.stop()
        self.temp.cleanup()

    def remote(self, backend, **options):
        name = backend
        if name not in self.repo.remotes:
            descriptor = (dml.SshRemote(host="cli-fixture") if backend == "ssh" else
                          dml.PluginRemote(backend, {"directory": str(self.remote_path if backend == "testnative" else self.work / "cas")}))
            self.repo.remotes[name] = descriptor
        return self.repo.remotes[name].with_options(**options)

    def test_native_transport_privileges_and_real_public_collection_staging_receipts(self):
        for backend in ("ssh", "testnative"):
            fixture = Path(__file__).with_name("remote_adapter_native_fixture.py").resolve()
            with self.subTest(backend=backend), patch.dict(os.environ, {"DML_TEST_ADAPTER_FIXTURE": str(fixture)}):
                origin = self.remote(backend)
                for action in (origin.gc_inspect, origin.gc, origin.staging.inspect,
                               lambda: origin.staging.cleanup(expected="0" * 64)):
                    with self.assertRaises(dml.UnsupportedProfileError):
                        action()
                with patch.dict(os.environ, {"DML_TEST_CLI_ALLOW_GC": "1", "DML_TEST_CLI_ALLOW_STAGING": "1"}):
                    origin = self.remote(backend, runtime_options={"allow_gc": True, "allow_staging_cleanup": True})
                    name = "receipt-" + backend
                    # Separate head names avoid absent-guard conflicts across endpoints sharing storage.
                    self.repo.refs.heads[name] = self.main
                    origin.push(self.repo.refs.heads[name], operation_id=name)
                    receipt = origin.receipts.inspect(name)
                    self.assertEqual(receipt.operation_id, name)
                    self.assertTrue(origin.gc_inspect().clean)
                    self.assertGreaterEqual(origin.gc().removed, 0)
                    report = origin.staging.inspect()
                    self.assertTrue(report.cleanup_allowed)
                    self.assertGreaterEqual(origin.staging.cleanup(expected=report.token).removed_files, 0)
                    origin.receipts.prune(name, expected=receipt.token)
                    with self.assertRaises(dml.NotFoundError):
                        origin.receipts.inspect(name)

    def test_real_cas_gc_token_quiescence_staging_rejection_and_frozen_inventory(self):
        fixture = Path(__file__).with_name("remote_adapter_fixture.py").resolve()
        with patch.dict(os.environ, {"DML_TEST_ADAPTER_FIXTURE": str(fixture)}):
            origin = self.remote("testcas")
            origin.push(self.main, operation_id="receipt")
            for action in (origin.staging.inspect, lambda: origin.staging.cleanup(expected="0" * 64)):
                with self.assertRaises(dml.UnsupportedProfileError):
                    action()
            from daggerml._porcelain_maintenance import _endpoint
            payload = b"unreachable-cas-data"
            with _endpoint(origin) as endpoint:
                endpoint.store.put_immutable("packs/"+sha256(payload).hexdigest(), len(payload),
                                             sha256(payload).hexdigest(), BytesIO(payload))
            report = origin.gc_inspect()
            self.assertEqual(report.backend, "cas")
            self.assertGreater(report.live.count, 0)
            self.assertEqual(report.unreachable.count, 1)
            with self.assertRaises(FrozenInstanceError):
                report.live.count = 0
            for options in ({}, {"expected": report.token}, {"expected": "0" * 64, "quiescent": True}):
                with self.subTest(options=options), self.assertRaises(dml.DmlError):
                    origin.gc(**options)
            removed = origin.gc(expected=report.token, quiescent=True)
            self.assertEqual(removed.removed, 1)
            self.assertEqual(removed.removed_bytes, len(payload))
            after = origin.gc_inspect()
            self.assertEqual(after.live, report.live)
            self.assertEqual(after.unreachable.count, 0)
            self.assertEqual(origin.receipts.inspect("receipt").operation_id, "receipt")
            origin.receipts.prune("receipt", expected=origin.receipts.inspect("receipt").token)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--testnative-exe", type=Path)
    parser.add_argument("--testcas-exe", type=Path)
    parser.add_argument("--ssh-exe", type=Path)
    options, remaining = parser.parse_known_args()
    for option, helper in ((options.testnative_exe, "dml-remote-testnative"),
                           (options.testcas_exe, "dml-remote-testcas"), (options.ssh_exe, "cli-ssh")):
        if option:
            HELPERS[helper] = option.resolve()
    unittest.main(argv=[sys.argv[0], *remaining])

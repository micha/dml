"""Real subprocess/framing regressions for native remote recovery and privileges."""

import argparse
from contextlib import contextmanager
from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import daggerml as dml
from daggerml import core, _incremental_sync as sync, _staging_admin as staging
from daggerml._sync_files import SyncError

HELPERS = {}


class RemoteMaintenanceTransportTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory()
        self.work = Path(self.temp.name).resolve()
        self.build = Path(core.__file__).resolve().parents[2]
        self.bin = self.work / "bin"
        self.bin.mkdir()
        suffix = ".exe" if os.name == "nt" else ""
        for source, destination in (("cli-ssh", "ssh"), ("dml-remote-testnative", "dml-remote-testnative")):
            shutil.copy2(HELPERS.get(source, self.build / (source + suffix)), self.bin / (destination + suffix))
        self.remote = self.work / "remote"
        with dml.open(self.remote, create=True) as repo:
            head = repo.refs.heads["main"]
            repo.refs.heads["side"] = head
            self.author(head, 1)
            self.author(repo.refs.heads["side"], 2)
            self.root = head.id
            self.side = repo.refs.heads["side"].id
        self.environment = patch.dict(os.environ, {
            "PATH": str(self.bin) + os.pathsep + os.environ.get("PATH", ""),
            "DML_TEST_PYTHON": sys.executable,
            "DML_TEST_ADAPTER_PYTHON": sys.executable,
            "DML_TEST_ADAPTER_FIXTURE": str(Path(__file__).with_name("remote_adapter_native_fixture.py").resolve()),
            "DML_TEST_CLI_SSH_FIXTURE": str(Path(__file__).with_name("cli_ssh_fixture.py").resolve()),
            "DML_TEST_CLI_SSH_REPO": str(self.remote),
            "DML_TEST_CLI_SSH_LOG": str(self.work / "ssh.jsonl"),
            "DML_M4_MAINTENANCE_FAULT_TRACE": str(self.work / "maintenance-fault.json"),
        })
        self.environment.start()

    def tearDown(self):
        self.environment.stop()
        self.temp.cleanup()

    @staticmethod
    def author(head, value):
        with head.dag("payload") as dag:
            dag.commit(bytes([value]) * 4096)

    @contextmanager
    def endpoint(self, backend, *, allowed=False, fault=None, recovery=True):
        options = {"allow_gc": allowed, "allow_staging_cleanup": allowed, "reachable_recovery": recovery}
        if fault:
            options["fault"] = fault
        args = SimpleNamespace(map_size=64 << 20, timeout=30, ssh_config=None,
                               manifest_cache=None, runtime_options=options)
        target = ({"backend": "ssh", "host": "cli-fixture"} if backend == "ssh" else
                  {"backend": "testnative", "directory": str(self.remote)})
        with patch.dict(os.environ, {"DML_TEST_CLI_ALLOW_GC": "1" if allowed else "0",
                                    "DML_TEST_CLI_ALLOW_STAGING": "1" if allowed else "0",
                                    "DML_TEST_CLI_SSH_FAULT": fault or "none"}):
            with sync.endpoint(target, args) as remote:
                remote.capabilities()
                yield remote

    def test_default_privileges_reject_before_mutation(self):
        token = staging.inspect(self.remote)["token"]
        for backend in ("ssh", "testnative"):
            for operation in ("gc_inspect", "gc_collect", "staging_inspect", "staging_cleanup"):
                with self.subTest(backend=backend, operation=operation), self.assertRaises(SyncError) as rejected:
                    with self.endpoint(backend) as remote:
                        self.assertNotIn("native_gc", remote.features)
                        self.assertNotIn("staging_admin", remote.features)
                        getattr(remote, operation)(*([token, True] if operation == "staging_cleanup" else []))
                self.assertEqual(rejected.exception.status, "unsupported_profile")
        self.assertEqual(staging.inspect(self.remote)["token"], token)

    def test_enabled_native_maintenance_and_exact_cleanup(self):
        sync.LocalEndpoint(self.remote).select("main", self.root.hex())
        for backend in ("ssh", "testnative"):
            with self.subTest(backend=backend), self.endpoint(backend, allowed=True) as remote:
                report = remote.gc_inspect()
                self.assertTrue(report["clean"])
                self.assertTrue(report["stats"])
                self.assertGreaterEqual(remote.gc_collect()["removed"], 0)
                inspected = remote.staging_inspect()
                self.assertTrue(inspected["cleanup_allowed"])
            with self.assertRaises(SyncError) as rejected:
                with self.endpoint(backend, allowed=True) as remote:
                    remote.staging_cleanup(inspected["token"], False)
            self.assertEqual(rejected.exception.status, "invalid_argument")
            with self.endpoint(backend, allowed=True) as remote:
                removed = remote.staging_cleanup(inspected["token"], True)
                self.assertGreaterEqual(removed["removed_files"], 0)
            # Recreate recognized staging: the inspected token is now stale.
            sync.LocalEndpoint(self.remote).select("main", self.root.hex())
            with self.assertRaises(SyncError) as rejected:
                with self.endpoint(backend, allowed=True) as remote:
                    remote.staging_cleanup(inspected["token"], True)
            self.assertEqual(rejected.exception.status, "invalid_state")

    def test_mutating_rpc_lost_reply_or_close_is_unknown(self):
        for backend in ("ssh", "testnative"):
            for operation in ("gc_collect", "staging_cleanup"):
                for fault in ("crash-before-publish", "crash-after-publish", "bad-publish-reply", "close-nonzero"):
                    with self.subTest(backend=backend, operation=operation, fault=fault):
                        for attempt in range(10):
                            marker = self.work / "maintenance-fault.json"
                            marker.unlink(missing_ok=True)
                            # A changing /tmp ancestor can conservatively reject
                            # no-follow preflight before the injected boundary.
                            # Explicit test-operator recovery ALWAYS reinspects;
                            # never retry an unknown outcome or reuse its token.
                            try:
                                token = staging.inspect(self.remote)["token"] if operation == "staging_cleanup" else None
                            except SyncError as error:
                                if operation == "staging_cleanup" and error.status == "invalid_state":
                                    continue
                                raise
                            with self.assertRaises(SyncError) as rejected:
                                with self.endpoint(backend, allowed=True, fault=fault) as remote:
                                    getattr(remote, operation)(*([token, True] if operation == "staging_cleanup" else []))
                            if operation == "staging_cleanup" and rejected.exception.status == "invalid_state":
                                continue
                            self.assertEqual(rejected.exception.status, "outcome_unknown", str(rejected.exception))
                            self.assertEqual(json.loads(marker.read_text()),
                                             {"backend": backend, "op": operation, "fault": fault})
                            break
                        else:
                            self.fail("injected mutation boundary not reached after 10 fresh inspections")

    def test_paused_single_and_distinct_batch_reconstruct_exact_saved_roots(self):
        for backend in ("ssh", "testnative"):
            for batch in (False, True):
                with self.subTest(backend=backend, batch=batch), dml.open(
                        self.work / (backend + str(batch)), create=True) as local:
                    local.remotes["origin"] = (dml.SshRemote(host="cli-fixture") if backend == "ssh" else
                        dml.PluginRemote("testnative", {"directory": str(self.remote)}))
                    incoming = local.remotes["origin"]
                    state = self.work / (backend + str(batch) + "-state")
                    with self.assertRaises(dml.PausedError):
                        (incoming.fetch if batch else incoming.refs.heads["main"].fetch)(state=state, piece_budget=0)
                    intent = sync.load_state(state)
                    staging.cleanup(self.remote, staging.inspect(self.remote)["token"], True)
                    operation = dml.SyncOperation.load(state, repository=local)
                    result = operation.resume()
                    self.assertEqual(sync.load_state(state), intent)
                    if batch:
                        self.assertEqual(result["heads"]["main"].id, self.root)
                        self.assertEqual(result["heads"]["side"].id, self.side)
                    else:
                        self.assertEqual(result.id, self.root)

    def test_missing_capability_and_one_unreachable_batch_root_preserve_tracking(self):
        for missing_capability in (True, False):
            with dml.open(self.work / ("reject" + str(missing_capability)), create=True) as local:
                local.remotes["origin"] = dml.PluginRemote("testnative", {"directory": str(self.remote)})
                state = self.work / ("reject-state" + str(missing_capability))
                with self.assertRaises(dml.PausedError):
                    local.remotes["origin"].fetch(state=state, piece_budget=0)
                staging.cleanup(self.remote, staging.inspect(self.remote)["token"], True)
                if not missing_capability:
                    sync.LocalEndpoint(self.remote).delete_head("side", self.side.hex())
                operation = dml.SyncOperation.load(state, repository=local,
                    runtime_options={"reachable_recovery": not missing_capability})
                with self.assertRaises(dml.DmlError) as rejected:
                    operation.resume()
                self.assertEqual(rejected.exception.status, "unsupported_profile" if missing_capability else "not_found")
                self.assertFalse(local.refs.remotes["origin"].heads)
                self.assertFalse(local.refs.remotes["origin"].tags)

    def test_malformed_maintenance_reports_reject(self):
        from daggerml._remote_admin import validate_result
        report = sync.LocalEndpoint(self.remote).gc_inspect()
        for section in ("report", "stats"):
            for mutation in ("missing", "extra", "bool", "negative"):
                malformed = deepcopy(report)
                key = next(iter(malformed[section]))
                if mutation == "missing":
                    del malformed[section][key]
                elif mutation == "extra":
                    malformed[section]["foreign"] = 0
                else:
                    malformed[section][key] = True if mutation == "bool" else -1
                with self.subTest(section=section, mutation=mutation), self.assertRaises(SyncError):
                    validate_result("gc_inspect", malformed)
        for removed in (True, -1, "0"):
            with self.subTest(removed=removed), self.assertRaises(SyncError):
                validate_result("gc_collect", {"removed": removed})
        inspected = staging.inspect(self.remote)
        inspected["cleanup_allowed"] = False
        with self.assertRaises(SyncError):
            validate_result("staging_inspect", inspected)

    def test_cli_native_dispatch_and_cas_argument_isolation(self):
        local = self.work / "cli-local"
        with dml.open(local, create=True) as repo:
            repo.remotes["origin"] = dml.FilesystemRemote(str(self.remote))
            repo.remotes["wire"] = dml.PluginRemote("testnative", {"directory": str(self.remote)})
        def cli(*arguments, code=0):
            result = subprocess.run([sys.executable, "-B", "-m", "daggerml", "-R", str(local),
                                     "--json", *arguments], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, code, result.stderr)
            return json.loads(result.stdout) if code == 0 else result.stderr
        self.assertTrue(cli("gc", "--remote", "origin", "--inspect")["clean"])
        self.assertGreaterEqual(cli("gc", "--remote", "origin", "--collect")["removed"], 0)
        self.assertIn("unsupported_profile", cli("gc", "--remote", "wire", "--collect", code=1))
        inspected = cli("staging", "inspect", "--remote", "origin")
        self.assertEqual(cli("staging", "cleanup", "--remote", "origin", "--expected", inspected["token"],
                             "--quiescent")["removed_files"], 0)
        self.assertIn("invalid_argument", cli("gc", "--remote", "origin", "--expected", "0" * 64,
                                               "--quiescent", code=2))
        self.assertIn("invalid_argument", cli("gc", "--remote", "origin", code=2))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--testnative-exe", type=Path)
    parser.add_argument("--ssh-exe", type=Path)
    options, remaining = parser.parse_known_args()
    if options.testnative_exe:
        HELPERS["dml-remote-testnative"] = options.testnative_exe.resolve()
    if options.ssh_exe:
        HELPERS["cli-ssh"] = options.ssh_exe.resolve()
    unittest.main(argv=[sys.argv[0], *remaining])

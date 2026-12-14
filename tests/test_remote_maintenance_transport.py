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
                               pack_cache=None, runtime_options=options)
        target = ({"backend": "ssh", "host": "cli-fixture"} if backend == "ssh" else
                  {"backend": "testnative", "directory": str(self.remote)})
        with patch.dict(os.environ, {"DML_TEST_CLI_ALLOW_GC": "1" if allowed else "0",
                                    "DML_TEST_CLI_ALLOW_STAGING": "1" if allowed else "0",
                                    "DML_TEST_CLI_SSH_FAULT": fault or "none"}):
            with sync.endpoint(target, args) as remote:
                remote.capabilities()
                yield remote

    def test_old_or_mixed_adapter_declarations_reject_before_staging(self):
        from daggerml.remote_adapter import open_adapter
        trace = self.work / "capability-trace.jsonl"
        options = [{"batch": False}, {"list_heads": False}, {"receipts": False},
                   {"atomic_batch": False}, {"typed_refs": False}, {"ref_kinds": ["tag", "head"]}]
        options += [{"capability_fault": fault} for fault in ("unknown-feature", "mixed-mode", "small-batch")]
        for runtime_options in options:
            trace.unlink(missing_ok=True)
            with self.subTest(options=runtime_options), patch.dict(os.environ, {
                    "DML_M4_ADAPTER_TRACE": str(trace)}), self.assertRaises(SyncError) as rejected:
                with open_adapter("testnative", {"directory": str(self.remote)}, runtime_options, 30):
                    self.fail("accepted noncurrent repository declarations")
            self.assertEqual(rejected.exception.status, "unsupported_profile")
            self.assertEqual([json.loads(line)["op"] for line in trace.read_bytes().splitlines()], ["capabilities"])
            self.assertFalse((self.remote / ".dml-incremental-sync-v1").exists())

    def test_scalar_delete_intents_reject_before_staging_or_ref_mutation(self):
        from daggerml._sync_files import encoded
        from test_operation_binding import intent, row
        value = intent([row(op="delete", expected=self.root.hex(), target=None)])
        self.assertEqual(core.operation_canonicalize("intent", encoded(value), True), encoded(value))
        for operation in ("publish_batch", "lookup_batch"):
            self.assertIsNone(core.endpoint_validate_request("ssh", encoded({"op": operation, "intent": value})))
        before = (self.remote / "data.mdb").read_bytes()
        handle = core.endpoint_open(str(self.remote), 64 << 20, 127, 0)
        try:
            core.endpoint_request(handle, encoded({"op": "capabilities", "profile": "dml-incremental-sync-v1"}))
            core.endpoint_advance(handle, b"")
            for operation in ("publish", "lookup"):
                request = encoded({"op": operation, "intent": value})
                with self.subTest(operation=operation):
                    with self.assertRaises(core.Error) as rejected:
                        core.endpoint_validate_request("ssh", request)
                    self.assertEqual(rejected.exception.args[0], "protocol_error")
                    with self.assertRaises(core.Error) as rejected:
                        core.endpoint_request(handle, request)
                    self.assertEqual(rejected.exception.args[0], "protocol_error")
                    self.assertEqual((self.remote / "data.mdb").read_bytes(), before)
                    self.assertFalse((self.remote / ".dml-incremental-sync-v1").exists())
            _, reply, _ = core.endpoint_request(handle, encoded({"op": "list_refs"}))
            self.assertEqual(json.loads(reply)["ok"]["heads"]["main"], self.root.hex())
            core.endpoint_advance(handle, b"")
        finally:
            core.endpoint_close(handle)

    def test_batch_delete_permission_rejects_before_state_and_capture(self):
        with dml.open(self.work / "permission-local", create=True) as local:
            local.remotes["origin"] = dml.PluginRemote("testnative", {"directory": str(self.remote)})
            incoming = local.remotes["origin"]
            incoming.refs.heads["main"].fetch()
            local.refs.heads["outbound"] = local.refs.heads["main"]
            state = self.work / "permission-state"
            with patch("daggerml._atomic_sync.capture_batch", side_effect=AssertionError("capture before permission")):
                with self.assertRaises(dml.DmlError) as rejected:
                    incoming.update(push=[local.refs.heads["outbound"]], delete=[incoming.refs.heads["main"]],
                                     state=state, runtime_options={"head_delete": False})
            self.assertEqual(rejected.exception.status, "unsupported_profile")
            self.assertFalse(state.exists())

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


class NativeProtocolValidationTests(unittest.TestCase):
    """Exercise the installed binding without using the independent wire oracle."""

    @staticmethod
    def repository():
        return {"protocol": "dml-remote-adapter-v1", "mode": "repository", "identity": "1" * 64,
                "ref_kinds": ["head", "tag"],
                "features": ["has_batch", "list_heads", "push_receipts", "atomic_batch"],
                "limits": {"piece_max": (16 << 20) + 24, "manifest_max": 2 << 30,
                           "count_max": 16777216, "total_max": 1 << 40, "batch_max": 256}}

    def test_native_capabilities_require_current_declarations(self):
        from daggerml.remote_adapter import AdapterSession
        from daggerml._sync_files import encoded
        repository = self.repository()
        cas = {"protocol": "dml-remote-adapter-v1", "mode": "cas-store", "identity": "2" * 64,
               "checksum": "sha256", "features": ["head_batch"],
               "limits": {"object_max": 2 << 30, "metadata_max": 1 << 20, "batch_max": 256}}
        ssh = {"profile": sync.PROFILE, "inventory_scope": "typed-sha256", "identity": "3" * 64,
               "ref_kinds": ["head", "tag"], "features": repository["features"], "batch_max": 256,
               **{key: value for key, value in repository["limits"].items() if key != "batch_max"}}
        for kind, valid in (("repository", repository), ("cas-store", cas), ("ssh", ssh)):
            with self.subTest(kind=kind):
                self.assertIsNone(core.endpoint_validate_capabilities(kind, encoded(valid)))
            malformed = [{key: value for key, value in valid.items() if key != field} for field in valid]
            malformed += [{**valid, "features": valid["features"] + [valid["features"][0]]},
                          {**valid, "features": valid["features"] + ["unknown"]},
                          {**valid, "features": []}, {**valid, "foreign": None}]
            malformed += [{**valid, "features": [feature for feature in valid["features"] if feature != missing]}
                          for missing in valid["features"]]
            if kind == "cas-store":
                malformed += [{**valid, "ref_kinds": ["head", "tag"]},
                              {**valid, "features": ["head_batch", "list_page"]},
                              {**valid, "features": ["head_batch", "delete_object"]},
                              {**valid, "checksum": "md5"}]
            else:
                malformed += [{**valid, "ref_kinds": ["tag", "head"]},
                              {**valid, "ref_kinds": ["head"]}]
            for index, value in enumerate(malformed):
                with self.subTest(kind=kind, malformed=index), self.assertRaises(core.Error):
                    core.endpoint_validate_capabilities(kind, encoded(value))
                if kind != "ssh":
                    with self.assertRaises(SyncError) as rejected:
                        AdapterSession._capabilities(value)
                    self.assertEqual(rejected.exception.status, "unsupported_profile")
        for kind, valid in (("repository", repository), ("cas-store", cas)):
            for key, limit in valid["limits"].items():
                for changed in (True, -1, limit - 1, limit + 1):
                    # CAS object/metadata limits are minima; other limits are exact.
                    if kind == "cas-store" and key != "batch_max" and changed == limit + 1:
                        continue
                    value = {**valid, "limits": {**valid["limits"], key: changed}}
                    with self.subTest(kind=kind, key=key, changed=changed), self.assertRaises(SyncError):
                        AdapterSession._capabilities(value)

    def test_native_reply_envelopes_and_cas_shapes(self):
        from daggerml._sync_files import encoded
        fixtures = [
            ("repository", {"op": "has_batch", "kind": "pieces", "items": [{"digest": "1" * 64, "size": 1}]},
             [False], [[], [False, True], [0], {}]),
            ("cas-store", {"op": "head", "key": "pieces/" + "1" * 64},
             {"exists": False}, [{}, {"exists": 0}, {"exists": False, "size": 1}, {"exists": True}]),
            ("cas-store", {"op": "head_batch", "keys": ["pieces/" + "1" * 64]},
             [{"exists": False}], [[], {}, [{"exists": 0}], [{"exists": False}] * 2]),
            ("cas-store", {"op": "get_metadata"},
             {"exists": False}, [{}, {"exists": False, "etag": None}, {"exists": True}]),
            ("cas-store", {"op": "cas_metadata", "expected_etag": None, "size": 2},
             {"published": False}, [{}, {"published": 0}, {"published": False, "extra": None}]),
            ("cas-store", {"op": "put_immutable", "key": "pieces/" + "1" * 64,
                           "size": 1, "sha256": "1" * 64},
             {"created": True}, [{}, {"created": 1}, {"created": True, "extra": None}]),
            ("cas-store", {"op": "list_page", "continuation": None, "limit": 1},
             {"objects": [], "continuation": None},
             [{}, {"objects": [], "continuation": "next"}, {"objects": [], "continuation": None, "extra": None}]),
        ]
        for kind, request, valid, invalid in fixtures:
            with self.subTest(kind=kind, operation=request["op"]):
                request_bytes = encoded(request)
                self.assertIsNone(core.endpoint_validate_reply(kind, request_bytes, encoded({"ok": valid})))
                self.assertIsNone(core.endpoint_validate_reply(kind, request_bytes, encoded({"error": "not_found"})))
                for value in invalid:
                    with self.subTest(value=value), self.assertRaises(core.Error):
                        core.endpoint_validate_reply(kind, request_bytes, encoded({"ok": value}))
                for reply in ({"error": "unknown"}, {"error": "not_found", "terminal": False},
                              {"ok": valid, "error": "not_found"}):
                    with self.subTest(reply=reply), self.assertRaises(core.Error):
                        core.endpoint_validate_reply(kind, request_bytes, encoded(reply))
        request = encoded({"op": "tip", "ref": "main"})
        self.assertIsNone(core.endpoint_validate_reply("ssh", request, encoded({"error": "not_found", "terminal": False})))
        for reply in ({"error": "not_found"}, {"error": "not_found", "terminal": 0}):
            with self.subTest(reply=reply), self.assertRaises(core.Error):
                core.endpoint_validate_reply("ssh", request, encoded(reply))

    def test_native_receipt_reply_matches_complete_token_identity(self):
        from hashlib import sha256
        from fixture_streams import receipt_descriptors, push_receipt
        from daggerml._sync_files import encoded
        updates = [{"kind": "head", "name": "main", "op": "put", "expected": None, "target": "1" * 32}]
        stream_hash = "2" * 64
        value = {"profile": "dml-push-receipt-v1", "operation_id": "operation", "created_at": 7,
                 "updates": updates, "roots": ["1" * 32], "stream_sha256": stream_hash,
                 "updates_sha256": sha256(receipt_descriptors(updates)).hexdigest(),
                 "token": push_receipt(updates, stream_hash, 7).hex()}
        inspect = encoded({"op": "inspect_receipt", "operation_id": "operation"})
        listing = encoded({"op": "list_receipts"})
        self.assertIsNone(core.endpoint_validate_reply("repository", inspect, encoded({"ok": value})))
        self.assertIsNone(core.endpoint_validate_reply("repository", listing, encoded({"ok": [value]})))
        malformed = [{**value, field: altered} for field, altered in (
            ("profile", "unknown"), ("created_at", True), ("created_at", 8),
            ("roots", []), ("roots", ["3" * 32]), ("roots", ["1" * 32, "1" * 32]),
            ("roots", [0]), ("updates_sha256", "0" * 64), ("stream_sha256", "0" * 64),
            ("token", ""), ("token", "0"), ("token", "00"),
            ("updates", [{**updates[0], "target": "3" * 32}]))]
        for index, row in enumerate(malformed):
            for operation, payload in ((inspect, row), (listing, [row])):
                with self.subTest(malformed=index, listing=operation == listing), self.assertRaises(core.Error):
                    core.endpoint_validate_reply("repository", operation, encoded({"ok": payload}))

    def test_two_native_processes_keep_pending_uploads_independent(self):
        from hashlib import sha256
        worker = '''
import json, sys
from daggerml import core
from daggerml._sync_files import encoded
handle = core.endpoint_open(sys.argv[1], 64 << 20, 0, 0)
try:
    core.endpoint_request(handle, encoded({"op":"capabilities","profile":"dml-incremental-sync-v1"}))
    core.endpoint_advance(handle, b"")
    print("ready", flush=True)
    action = core.endpoint_request(handle, encoded(json.loads(sys.stdin.readline())))
    print(json.dumps([action[0], action[2]]), flush=True)
    action = core.endpoint_advance(handle, sys.stdin.readline().rstrip("\\n").encode("ascii"))
    assert action[0] == "reply", action
    assert core.endpoint_advance(handle, b"")[0] == "done"
    print("stored", flush=True)
finally:
    core.endpoint_close(handle)
'''
        with TemporaryDirectory() as temporary:
            path = Path(temporary).resolve(strict=True) / "repository"
            with dml.open(path, create=True):
                pass
            children = [subprocess.Popen([sys.executable, "-B", "-c", worker, str(path)],
                        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                        for _ in range(2)]
            try:
                for child in children:
                    self.assertEqual(child.stdout.readline().strip(), "ready")
                for child, body in zip(children, (b"a", b"b")):
                    request = {"op": "put", "kind": "pieces", "digest": sha256(body).hexdigest(),
                               "size": 1, "scope": None}
                    child.stdin.write(json.dumps(request) + "\n")
                    child.stdin.flush()
                    self.assertEqual(json.loads(child.stdout.readline()), ["read", 1])
                for child, body in zip(children, ("a", "b")):
                    child.stdin.write(body + "\n")
                    child.stdin.flush()
                    self.assertEqual(child.stdout.readline().strip(), "stored")
                    child.stdin.close()
                    self.assertEqual(child.wait(timeout=10), 0, child.stderr.read())
                for body in (b"a", b"b"):
                    self.assertEqual((path / ".dml-incremental-sync-v1/pieces" / sha256(body).hexdigest()).read_bytes(), body)
                self.assertEqual(len(list((path / ".dml-incremental-sync-v1/pieces").iterdir())), 2)
            finally:
                for child in children:
                    if child.poll() is None:
                        child.kill()
                    child.wait(timeout=10)
                    for stream in (child.stdin, child.stdout, child.stderr):
                        stream.close()

    def test_no_scalar_batch_emulation(self):
        from daggerml.remote_adapter import SubprocessRepoEndpoint, SubprocessBlobStore
        from daggerml._object_store import ObjectStoreEndpoint
        from unittest.mock import Mock
        session = SimpleNamespace(caps=self.repository())
        session.caps["features"] = []
        repository = SubprocessRepoEndpoint(session)
        repository.has = Mock()
        with self.assertRaises(SyncError):
            repository.has_batch("pieces", [("1" * 64, 1)])
        repository.has.assert_not_called()
        session.caps["mode"] = "cas-store"
        store = SubprocessBlobStore(session)
        store.head = Mock()
        with self.assertRaises(SyncError):
            store.head_batch(["pieces/" + "1" * 64])
        store.head.assert_not_called()
        endpoint = ObjectStoreEndpoint.__new__(ObjectStoreEndpoint)
        endpoint.store = SimpleNamespace(head=Mock(), batch_max=256)
        with self.assertRaises(SyncError):
            endpoint.available(({"sha256": "1" * 64, "size": 100},))
        endpoint.store.head.assert_not_called()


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

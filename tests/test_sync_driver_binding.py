"""Native sync action ownership, strict progress and installed host integration."""
import gc
import hashlib
from pathlib import Path
import shutil
from types import SimpleNamespace
from runpy import run_path
import sys
from tempfile import TemporaryDirectory
import threading
import unittest

from daggerml import core
from daggerml import _operation as operation
from daggerml import _incremental_sync as sync
from daggerml._sync_files import Files, SyncError, encoded

_vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
TREE, BASE, CHILD, PACKED = (_vectors[name] for name in ("TREE", "BASE", "CHILD", "PACKED"))


class SyncDriverTests(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(prefix="dml-sync-driver-")
        self.directory = Path(self.temporary.name).resolve(strict=True)
        self.files = Files(self.directory / "data")
        self.repo = core.repo_open(self.directory / "repo", True, 32 << 20)
        txn = core.txn_begin(self.repo, core.TXN_WRITE)
        for kind, packed in zip((5, 6, 6), PACKED):
            core.txn_put_object(txn, kind, packed)
        core.txn_ref_create(txn, b"main", CHILD)
        core.txn_commit(txn)
        txn = core.txn_begin(self.repo, core.TXN_READ)
        try:
            self.info = core.manifest_capture(txn, self.files.directory, None, (CHILD,), (), False, False)["union"]
        finally:
            core.txn_abort(txn)
        self.path = self.files.path("manifests", self.info["manifest_sha256"].hex())

    def tearDown(self):
        core.repo_close(self.repo)
        self.temporary.cleanup()

    def transfer(self, **kwargs):
        return core.sync_driver_open(None, self.files.directory, manifest_path=self.path, **kwargs)

    def test_repeatable_copied_actions_and_strict_events(self):
        handle = self.transfer(push=True)
        try:
            action = core.sync_driver_next(handle)
            self.assertEqual(core.sync_driver_next(handle), action)
            with self.assertRaises(core.Error):
                core.sync_driver_event(handle, action["sequence"] + 1, "complete")
            self.assertEqual(core.sync_driver_next(handle), action)
            with self.assertRaises(core.Error):
                core.sync_driver_event(handle, action["sequence"], "complete")
            self.assertEqual(action["kind"], "probe")
            self.assertTrue(action["manifest"])
            self.assertEqual(action["packs"], ())
            with self.assertRaises(TypeError):
                core.sync_driver_event(handle, action["sequence"], "available", available=(1,))
            core.sync_driver_event(handle, action["sequence"], "available", available=(False,))
            next_action = core.sync_driver_next(handle)
            self.assertEqual(next_action["kind"], "stage")
            self.assertEqual(action["rows"][0][2], self.info["manifest_sha256"])
            self.assertEqual(next_action["path"], str(self.path))
        finally:
            core.sync_driver_close(handle)
        core.sync_driver_close(handle)
        with self.assertRaises(RuntimeError):
            core.sync_driver_next(handle)

    def test_missing_piece_budget_and_bounded_probe(self):
        handle = self.transfer(push=True, piece_budget=0)
        seen = []
        try:
            for _ in range(20):
                action = core.sync_driver_next(handle)
                seen.append(action["kind"])
                self.assertLessEqual(len(action["rows"]), 256)
                if action["kind"] == "paused":
                    break
                if action["kind"] == "probe":
                    core.sync_driver_event(handle, action["sequence"], "available",
                                           available=tuple(action["manifest"] for _ in action["rows"]))
                else:
                    core.sync_driver_event(handle, action["sequence"], "complete")
            self.assertEqual(seen[-1], "paused")
            self.assertNotIn("stage", seen)
        finally:
            core.sync_driver_close(handle)

    def test_historical_receipt_does_not_open_missing_source_manifest(self):
        selection = {"root": CHILD.hex(), "manifest_sha256": self.info["manifest_sha256"].hex(),
                     "stream_sha256": self.info["stream_sha256"].hex()}
        intent = operation.scalar("push", {"backend": "filesystem", "repository": str(self.directory / "repo")},
                                  "head", "main", None, selection, operation_id="driver-receipt")
        self.path.unlink()
        handle = core.sync_driver_open(encoded(intent), self.files.directory)
        try:
            action = core.sync_driver_next(handle)
            self.assertEqual(action["kind"], "negotiate")
            core.sync_driver_event(handle, action["sequence"], "capabilities", bytes=encoded(sync.capabilities("a" * 64)))
            action = core.sync_driver_next(handle)
            self.assertEqual(action["kind"], "lookup")
            core.sync_driver_event(handle, action["sequence"], "found")
            action = core.sync_driver_next(handle)
            self.assertEqual(action["kind"], "close")
            core.sync_driver_event(handle, action["sequence"], "closed", close_ack=True, eof=True, exit_ok=True, reaped=True)
            core.sync_driver_event(handle, action["sequence"], "finish")
            self.assertEqual(core.sync_driver_next(handle)["kind"], "local_ready")
        finally:
            core.sync_driver_close(handle)
        with self.assertRaises(core.Error):
            core.sync_driver_open(encoded(intent), self.files.directory, protocol="cas-store")

    def test_paused_push_never_records_a_remote_ack(self):
        remote = self.directory / "remote"
        repository = core.repo_open(remote, True, 32 << 20)
        core.repo_close(repository)
        state = self.directory / "state"
        state.mkdir()
        shutil.copytree(self.files.directory, state / "data")
        selection = {"root": CHILD.hex(), "manifest_sha256": self.info["manifest_sha256"].hex(),
                     "stream_sha256": self.info["stream_sha256"].hex()}
        intent = operation.scalar("push", {"backend": "filesystem", "repository": str(remote)},
                                  "head", "main", None, selection, operation_id="paused-driver")
        args = SimpleNamespace(map_size=32 << 20, piece_budget=0)
        with operation.State(state, intent) as saved:
            with self.assertRaises(SyncError) as caught:
                sync.resume(state, args, saved=saved)
            self.assertEqual(caught.exception.status, "paused")
            self.assertFalse(saved.info["acknowledged"])
            self.assertFalse(saved.info["attempted"])
            args.piece_budget = None
            self.assertEqual(sync.resume(state, args, saved=saved), CHILD.hex())
            self.assertTrue(saved.info["acknowledged"])
            self.assertTrue(saved.info["completed"])

    def test_repository_selection_and_stale_exact_root(self):
        from daggerml._sync_driver import select
        remote = sync.LocalEndpoint(self.directory / "repo", 32 << 20, repo_handle=self.repo)
        target = {"backend": "filesystem", "repository": str(self.directory / "repo")}
        rows = [{"kind": "head", "name": "main", "op": "put", "expected": None, "target": CHILD.hex()}]
        selected = select(remote, rows, target)
        self.assertEqual(selected["roots"], [CHILD.hex()])
        self.assertEqual(selected["manifest_sha256"], self.info["manifest_sha256"].hex())
        self.assertEqual(selected["pointers"][0]["root"], CHILD.hex())
        rows[0]["target"] = BASE.hex()
        with self.assertRaises(core.Error) as caught:
            select(remote, rows, target)
        self.assertEqual(caught.exception.args[0], "invalid_state")

    def test_cas_wrong_root_retains_private_invalid_state_projection(self):
        from daggerml._object_store import ObjectStoreEndpoint
        from daggerml._sync_driver import select_scalar
        metadata = encoded({"profile": "dml-cas-packed-v1", "version": 1,
            "packs": {}, "heads": {"main": CHILD.hex()}, "tags": {}, "receipts": {}})
        class Store:
            identity, batch_max = "a" * 64, 256
            def get_metadata(self):
                return '"original"', metadata
        target = {"backend": "plugin", "label": "selection-boundary"}
        endpoint = ObjectStoreEndpoint(Store(), target, 32 << 20)
        with self.assertRaises(SyncError) as caught:
            select_scalar(endpoint, "head", "main", BASE.hex(), target)
        self.assertEqual(caught.exception.status, "invalid_state")

    def test_validated_integrity_rejection_remains_definite_after_clean_close(self):
        from daggerml._sync_driver import _execute, _report_failure, _close_events
        from daggerml._sync_ssh import _RemoteError
        remote_path = self.directory / "rejecting-remote"
        repository = core.repo_open(remote_path, True, 32 << 20)
        core.repo_close(repository)
        remote = sync.LocalEndpoint(remote_path, 32 << 20)
        intent = operation.scalar("push", {"backend": "filesystem", "repository": str(remote_path)},
            "head", "main", None, {"root": CHILD.hex(), "manifest_sha256": self.info["manifest_sha256"].hex(),
            "stream_sha256": self.info["stream_sha256"].hex()}, operation_id="integrity-rejection")
        def reject(value):
            remote._driver_attempt()
            raise _RemoteError("integrity_error", "validated framed rejection")
        remote.publish = reject
        for clean in (True, False):
            handle = core.sync_driver_open(encoded(intent), self.files.directory)
            try:
                with self.assertRaises(_RemoteError) as caught:
                    _execute(handle, remote, self.files, SimpleNamespace(map_size=32 << 20), intent=intent)
                _report_failure(handle, caught.exception)
                action = core.sync_driver_next(handle)
                _close_events(handle, action["sequence"], remote, clean)
                action = core.sync_driver_next(handle)
                self.assertEqual(action["outcome"], "rejected" if clean else "unknown")
                self.assertEqual(action["failure"], "integrity_error")
                self.assertFalse(action["acknowledged"])
                self.assertEqual(caught.exception.status, "integrity_error")
            finally:
                core.sync_driver_close(handle)

    def test_candidate_validation_failure_precedes_publication_attempt(self):
        from daggerml._sync_driver import _execute, _report_failure, _close_events
        remote_path = self.directory / "candidate-remote"
        repository = core.repo_open(remote_path, True, 32 << 20)
        core.repo_close(repository)
        remote = sync.LocalEndpoint(remote_path, 32 << 20)
        intent = operation.scalar("push", {"backend": "filesystem", "repository": str(remote_path)},
            "head", "main", None, {"root": CHILD.hex(), "manifest_sha256": self.info["manifest_sha256"].hex(),
            "stream_sha256": self.info["stream_sha256"].hex()}, operation_id="bad-candidate")
        publish = remote.publish
        def damaged(value):
            # Staging has finished, but assembly independently checks the actual
            # selected bytes before the native atomic-publication call.
            piece = next(remote.files.directory.joinpath("pieces").iterdir())
            piece.write_bytes(b"damaged")
            return publish(value)
        remote.publish = damaged
        handle = core.sync_driver_open(encoded(intent), self.files.directory)
        try:
            with self.assertRaises(SyncError) as caught:
                _execute(handle, remote, self.files, SimpleNamespace(map_size=32 << 20), intent=intent)
            self.assertFalse(core.sync_driver_next(handle)["attempted"])
            _report_failure(handle, caught.exception)
            action = core.sync_driver_next(handle)
            _close_events(handle, action["sequence"], remote, True)
            self.assertEqual(core.sync_driver_next(handle)["outcome"], "not_attempted")
            with remote._maintenance_repository(read_only=True) as repository:
                txn = core.txn_begin(repository, core.TXN_READ)
                try:
                    self.assertEqual(core.txn_ref_list(txn), [])
                finally:
                    core.txn_abort(txn)
        finally:
            core.sync_driver_close(handle)

    def test_cas_native_packed_plan_and_staging_timeout_uncertainty(self):
        from daggerml._object_store import ObjectStoreEndpoint
        from daggerml._sync_driver import _execute, _report_failure, _close_events
        class DiskStore:
            identity, batch_max = "a" * 64, 3
            def __init__(self, directory):
                self.directory, self.events = directory, []
                directory.mkdir()
            def get_metadata(self):
                self.events.append("read")
                path = self.directory / "metadata.json"
                return ('"original"', path.read_bytes()) if path.exists() else (None, None)
            def cas_metadata(self, expected, data):
                self.events.append("cas")
                if ('"original"' if (self.directory / "metadata.json").exists() else None) != expected: return False
                (self.directory / "metadata.json").write_bytes(data)
                return True
            def head(self, key):
                path = self.directory / key
                return ({"size": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}
                        if path.exists() else None)
            def head_batch(self, keys):
                self.events.append("head_batch")
                self.assert_bound(keys)
                return [self.head(key) for key in keys]
            def assert_bound(self, keys):
                if not 0 < len(keys) <= self.batch_max: raise AssertionError("unbounded probe")
            def get(self, key, stream, limit, *, range=None):
                data = (self.directory / key).read_bytes()
                if range is not None: data = data[range[0]:range[1]+1]
                if len(data) > limit: raise AssertionError("unbounded GET")
                stream.write(data)
                self.events.append("range" if range is not None else "get")
                return {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
            def put_immutable(self, key, size, digest, stream):
                self.events.append("put")
                data = stream.read(size + 1)
                if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
                    raise AssertionError("invalid immutable PUT")
                path = self.directory / key
                path.parent.mkdir(exist_ok=True)
                if path.exists(): return False
                with path.open("xb") as output: output.write(data)
                return True
        target = {"backend": "plugin", "label": "m26-driver"}
        intent = operation.scalar("push", target, "head", "main", None,
            {"root": CHILD.hex(), "manifest_sha256": None,
             "stream_sha256": None}, operation_id="packed-native")
        for mode in ("success", "put_timeout", "cas_conflict", "failed_close"):
            with self.subTest(mode=mode):
                store = DiskStore(self.directory / mode)
                remote = ObjectStoreEndpoint(store, target, 32 << 20)
                files = Files(self.directory / (mode + "-data")); files.directory.mkdir()
                if mode == "put_timeout":
                    def timeout(*args): raise TimeoutError("PUT may have been partially written")
                    store.put_immutable = timeout
                if mode == "cas_conflict":
                    def conflict(*args):
                        store.events.append("cas")
                        return False
                    store.cas_metadata = conflict
                def close():
                    if mode == "failed_close": raise OSError("close failed after acknowledged PUT/CAS")
                handle = core.sync_driver_open(encoded(intent), files.directory, protocol="cas-store", repository=self.repo)
                try:
                    if mode == "success":
                        result = _execute(handle, remote, files, SimpleNamespace(map_size=32 << 20),
                                          intent=intent, close=close)
                        self.assertEqual(result, {"heads": {"main": CHILD.hex()}, "tags": {}})
                        self.assertEqual(core.sync_driver_next(handle)["outcome"], "acknowledged")
                        self.assertNotIn("get", store.events)
                        self.assertNotIn("head_batch", store.events)
                    else:
                        with self.assertRaises((TimeoutError, SyncError, OSError)) as caught:
                            _execute(handle, remote, files, SimpleNamespace(map_size=32 << 20),
                                     intent=intent, close=close)
                        _report_failure(handle, caught.exception)
                        action = core.sync_driver_next(handle)
                        if action["kind"] == "close":
                            _close_events(handle, action["sequence"], remote, mode == "cas_conflict")
                        self.assertEqual(core.sync_driver_next(handle)["outcome"],
                                         "rejected" if mode == "cas_conflict" else "unknown")
                        if mode == "cas_conflict":
                            # Metadata-only lookup, original attempt snapshot,
                            # then one read-only false-CAS classification.
                            self.assertEqual(store.events.count("read"), 3)
                            self.assertEqual(store.events.count("cas"), 1)
                finally:
                    core.sync_driver_close(handle)

    def test_packed_import_capacity_exact_types_floor_and_zero_default(self):
        scalar = run_path(str(Path(__file__).with_name("operation_fixtures.py")))["scalar"]
        target = {"backend": "plugin", "label": "capacity"}
        value = scalar("push", target, "head", "main", None,
                       {"root": CHILD.hex(), "manifest_sha256": None, "stream_sha256": None}, operation_id="capacity")
        directory = self.directory / "capacity"; directory.mkdir()
        def opened(capacity):
            return core.sync_driver_open(encoded(value), directory, protocol="cas-store",
                                         repository=self.repo, import_map_size=capacity)
        for capacity in (True, False, None, 1.5, "1048576"):
            with self.subTest(capacity=capacity), self.assertRaises(TypeError): opened(capacity)
        for capacity in (-1, 1 << 128):
            with self.assertRaises(OverflowError): opened(capacity)
        for capacity in (1, (1 << 20)-1):
            with self.assertRaises(core.Error) as caught: opened(capacity)
            self.assertEqual(caught.exception.args[0], "invalid_bounds")
        for capacity in (0, 1 << 20, 32 << 20):
            handle = opened(capacity)
            try: self.assertEqual(core.sync_driver_next(handle)["kind"], "negotiate")
            finally: core.sync_driver_close(handle)
        self.assertEqual(list(directory.iterdir()), [])

    def test_host_forwards_runtime_map_capacity_without_sealing_it(self):
        from contextlib import contextmanager
        from unittest.mock import patch
        scalar = run_path(str(Path(__file__).with_name("operation_fixtures.py")))["scalar"]
        from daggerml._object_store import ObjectStoreEndpoint
        target = {"backend": "plugin", "label": "forward-capacity"}
        value = scalar("push", target, "head", "main", None,
                       {"root": CHILD.hex(), "manifest_sha256": None, "stream_sha256": None},
                       operation_id="forward-capacity", repository=self.directory / "repo", label=None)
        state = self.directory / "forward-state"; state.mkdir(); sync.save_state(state, value)
        remote = ObjectStoreEndpoint(SimpleNamespace(identity="fixture"), target, 32 << 20)
        @contextmanager
        def endpoint(*args, **kwargs): yield remote
        marker = RuntimeError("stop at native options boundary")
        args = SimpleNamespace(map_size=32 << 20, piece_budget=None, pack_cache=None)
        with patch.object(sync, "endpoint", endpoint), patch.object(core, "sync_driver_open", side_effect=marker) as opened:
            with self.assertRaises(RuntimeError) as caught: sync.resume(state, args, local_handle=self.repo)
            self.assertIs(caught.exception, marker)
        self.assertEqual(opened.call_args.kwargs["import_map_size"], args.map_size)
        self.assertNotIn("import_map_size", sync.load_state(state))

    def test_first_write_hook_ignores_reads_and_preserves_prewrite_failure(self):
        from daggerml._sync_outcome import SessionOutcome
        outcome = SessionOutcome()
        calls = []
        def fail():
            calls.append("attempt")
            raise SyncError("storage_error", "injected persistence failure")
        outcome.on_attempt = fail
        outcome.request("get_metadata")
        outcome.reply(None)
        self.assertEqual(calls, [])
        self.assertFalse(outcome.info()["attempted"])
        with self.assertRaises(SyncError):
            outcome.request("cas_metadata")
        self.assertEqual(calls, ["attempt"])
        self.assertFalse(outcome.info()["attempted"])
        self.assertEqual(outcome.finish()["outcome"], "not_attempted")

    def test_failed_host_close_finalizes_unknown_without_local_reclassification(self):
        from daggerml._sync_driver import _execute, _report_failure
        remote_path = self.directory / "remote"
        repository = core.repo_open(remote_path, True, 32 << 20)
        core.repo_close(repository)
        remote = sync.LocalEndpoint(remote_path, 32 << 20)
        intent = operation.scalar("push", {"backend": "filesystem", "repository": str(remote_path)},
            "head", "main", None, {"root": CHILD.hex(), "manifest_sha256": self.info["manifest_sha256"].hex(),
            "stream_sha256": self.info["stream_sha256"].hex()}, operation_id="failed-close")
        handle = core.sync_driver_open(encoded(intent), self.files.directory)
        def close():
            raise SyncError("outcome_unknown", "injected close failure")
        try:
            with self.assertRaises(SyncError) as caught:
                _execute(handle, remote, self.files, SimpleNamespace(map_size=32 << 20), intent=intent, close=close)
            action = core.sync_driver_next(handle)
            self.assertEqual(action["kind"], "done")
            self.assertEqual(action["outcome"], "unknown")
            self.assertFalse(action["acknowledged"])
            _report_failure(handle, caught.exception)
            self.assertFalse(hasattr(caught.exception, "cleanup_error"))
        finally:
            core.sync_driver_close(handle)

    def test_runtime_probe_bound(self):
        handle = self.transfer(push=True, batch_max=1)
        try:
            for _ in range(30):
                action = core.sync_driver_next(handle)
                self.assertLessEqual(len(action["rows"]), 1)
                if action["kind"] == "done":
                    break
                if action["kind"] == "probe":
                    core.sync_driver_event(handle, action["sequence"], "available", available=(True,))
                else:
                    core.sync_driver_event(handle, action["sequence"], "complete")
            else:
                self.fail("bounded transfer did not finish")
        finally:
            core.sync_driver_close(handle)

    def test_thread_affinity_and_operand_types(self):
        handle = self.transfer(push=False)
        errors = []
        def other():
            try:
                core.sync_driver_next(handle)
            except RuntimeError as error:
                errors.append(error)
        thread = threading.Thread(target=other)
        thread.start(); thread.join()
        self.assertEqual(len(errors), 1)
        core.sync_driver_close(handle)
        for options in ({"push": 1}, {"lookup": 0}, {"piece_budget": True}):
            with self.assertRaises(TypeError):
                self.transfer(**options)
        with self.assertRaises(ValueError):
            self.transfer(protocol="legacy")


def allocation_sweep():
    import _testcapi
    fixture = SyncDriverTests()
    fixture.setUp()
    failures = 0
    directory, path = str(fixture.files.directory), str(fixture.path)
    try:
        for operation_name in ("create", "next", "event"):
            for position in range(100):
                handle = None if operation_name == "create" else fixture.transfer(push=True)
                action = core.sync_driver_next(handle) if operation_name == "event" else None
                available = (False,)
                _testcapi.set_nomemory(position, position + 1)
                try:
                    if operation_name == "create":
                        handle = core.sync_driver_open(None, directory, manifest_path=path, push=True)
                    elif operation_name == "next":
                        core.sync_driver_next(handle)
                    else:
                        core.sync_driver_event(handle, action["sequence"], "available", available=available)
                except MemoryError:
                    failures += 1
                finally:
                    _testcapi.remove_mem_hooks()
                if handle is not None:
                    current = core.sync_driver_next(handle)
                    assert current["kind"] in ("probe", "stage")
                    if operation_name == "next":
                        assert core.sync_driver_next(handle) == current
                    core.sync_driver_close(handle)
        assert failures
        print(f"sync driver allocation: {failures} injected binding failures; 300 create/action/event calls")
    finally:
        fixture.tearDown()


def memory_sweep():
    import tracemalloc
    fixture = SyncDriverTests()
    fixture.setUp()
    def exercise(count):
        for _ in range(count):
            handle = fixture.transfer(push=True)
            try:
                action = core.sync_driver_next(handle)
                core.sync_driver_event(handle, action["sequence"], "available", available=(False,))
                assert core.sync_driver_next(handle)["kind"] == "stage"
            finally:
                core.sync_driver_close(handle)
    try:
        exercise(100); gc.collect(); tracemalloc.start(); exercise(100)
        gc.collect(); before = tracemalloc.get_traced_memory()[0]
        exercise(1000)
        gc.collect(); after, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        assert after - before <= 4096, (before, after, peak)
        print(f"sync driver memory: retained delta {after-before}; peak {peak}; 1200 scoped create/action/event sessions")
    finally:
        fixture.tearDown()


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

"""Native endpoint binding lifetime, bounded actions and scoped host-memory checks."""
import gc
import hashlib
import json
import os
from pathlib import Path
import sys
import struct
from tempfile import TemporaryDirectory
import threading
import unittest

from daggerml import core


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode()


HANDSHAKE = encoded({"op": "capabilities", "profile": "dml-incremental-sync-v1"})
LIST = encoded({"op": "list_refs"})
EMPTY = b""


def fixture(path):
    path.mkdir()
    repo = core.repo_open(path, True, 64 << 20)
    core.repo_close(repo)
    return str(path)


def exchange(handle, request):
    action, data, size = core.endpoint_request(handle, request)
    assert action == "reply" and size == 0
    reply = json.loads(data)
    assert core.endpoint_advance(handle, EMPTY)[0] in ("done", "close")
    return reply["ok"]


class EndpointBindingTests(unittest.TestCase):
    def test_lifetime_grants_and_no_staging_before_validation(self):
        with TemporaryDirectory(prefix="m20-binding-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = Path(directory) / "repo"
            handle = core.endpoint_open(fixture(path), 64 << 20, 0, 0)
            try:
                with self.assertRaises(core.Error):
                    core.endpoint_request(handle, LIST)
                caps = exchange(handle, HANDSHAKE)
                self.assertEqual(set(caps["features"]), {"has_batch", "list_heads", "push_receipts", "atomic_batch"})
                self.assertIsNone(core.endpoint_validate_capabilities("ssh", encoded(caps)))
                for request in ({"op": "gc_collect"}, {"op": "staging_inspect"},
                                {"op": "has_batch", "kind": "pieces", "items": []},
                                {"op": "list_refs", "unknown": None}):
                    with self.subTest(request=request), self.assertRaises(core.Error):
                        core.endpoint_request(handle, encoded(request))
                self.assertFalse((path / ".dml-incremental-sync-v1").exists())
                self.assertEqual(exchange(handle, LIST), {"heads": {}, "tags": {}})
                errors = []
                def other_thread():
                    try:
                        core.endpoint_request(handle, LIST)
                    except RuntimeError as error:
                        errors.append(error)
                thread = threading.Thread(target=other_thread)
                thread.start(); thread.join()
                self.assertEqual(len(errors), 1)
                exchange(handle, encoded({"op": "close"}))
            finally:
                core.endpoint_close(handle)
            core.endpoint_close(handle)
            with self.assertRaises(RuntimeError):
                core.endpoint_request(handle, LIST)

    def test_each_optional_native_grant_is_independent_and_denies_before_staging(self):
        root, digest = "1" * 32, "1" * 64
        force = dict(profile="dml-sync-operation-v1", version=1, action="push", local=None,
                     target={"backend": "plugin", "label": "x"}, operation_id="denied-force",
                     roots=[root], stream_sha256=digest, manifest_sha256=digest,
                     pointers=[dict(ref_kind="head", root=root, manifest_sha256=digest, stream_sha256=digest)],
                     updates=[dict(kind="head", name="main", op="force_put", expected=root, target=root)])
        cases = ((1, "force_push", dict(op="publish_batch", intent=force)),
                 (2, "receipt_expiry", dict(op="prune_receipts_older_than", cutoff=0)),
                 (4, "reachable_recovery", dict(op="recover_select", ref_kind="head", ref="main", root=root,
                                                 stream_sha256=digest, manifest_sha256=digest, updates=None)),
                 (8, "head_delete", dict(op="delete_head", ref="main", expected=root)),
                 (16, "tag_delete", dict(op="delete_tag", ref="main", expected=root)),
                 (32, "native_gc", dict(op="gc_collect")),
                 (64, "staging_admin", dict(op="staging_cleanup", expected=digest, quiescent=True)))
        with TemporaryDirectory(prefix="m20-grants-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = fixture(Path(directory) / "repo")
            denied = core.endpoint_open(path, 64 << 20, 0, 0)
            try:
                exchange(denied, HANDSHAKE)
                for bit, feature, request in cases:
                    with self.subTest(feature=feature), self.assertRaises(core.Error) as rejection:
                        core.endpoint_request(denied, encoded(request))
                    self.assertEqual(rejection.exception.args[0], "unsupported_profile")
                    self.assertEqual(exchange(denied, LIST), {"heads": {}, "tags": {}})
                    self.assertFalse((Path(path) / ".dml-incremental-sync-v1").exists())
                    granted = core.endpoint_open(path, 64 << 20, bit, 0)
                    try:
                        features = set(exchange(granted, HANDSHAKE)["features"])
                        self.assertEqual(features - {"has_batch", "list_heads", "push_receipts", "atomic_batch"}, {feature})
                    finally:
                        core.endpoint_close(granted)
            finally:
                core.endpoint_close(denied)

    def test_open_options_never_mask_privileges_or_unsigned_bounds(self):
        # Invalid complete local operands reject before even resolving the path.
        valid = [64 << 20, 0, 0]
        for index, values in ((0, (-1, 1 << (8 * struct.calcsize("P")))),
                              (1, (-1, 1 << 32, -(1 << 32) + 8, (1 << 32) + 8)),
                              (2, (-1, 1 << 64))):
            for value in (*values, True, False, 1.0, "1", None):
                options = valid.copy()
                options[index] = value
                with self.subTest(index=index, value=value), self.assertRaises((OverflowError, TypeError)):
                    core.endpoint_open("nonexistent-options-must-reject-first", *options)
        with TemporaryDirectory(prefix="m20-options-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = fixture(Path(directory) / "repo")
            handle = core.endpoint_open(path, 64 << 20, 2, (1 << 64) - 1)
            try:
                self.assertIn("receipt_expiry", exchange(handle, HANDSHAKE)["features"])
            finally:
                core.endpoint_close(handle)

    def test_payload_truncation_digest_failure_and_destroy_cleanup(self):
        with TemporaryDirectory(prefix="m20-payload-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = Path(directory) / "repo"
            handle = core.endpoint_open(fixture(path), 64 << 20, 0, 0)
            exchange(handle, HANDSHAKE)
            digest = hashlib.sha256(b"x").hexdigest()
            put = encoded(dict(op="put", kind="pieces", digest=digest, size=1, scope=None))
            for payload in (b"", b"y", b"xx"):
                self.assertEqual(core.endpoint_request(handle, put), ("read", b"", 1))
                with self.assertRaises(core.Error):
                    core.endpoint_advance(handle, payload)
                self.assertEqual(list((path / ".dml-incremental-sync-v1" / "pieces").iterdir()), [])
            self.assertEqual(core.endpoint_request(handle, put), ("read", b"", 1))
            core.endpoint_close(handle)
            self.assertEqual(list((path / ".dml-incremental-sync-v1" / "pieces").iterdir()), [])

    def test_staged_reads_delegate_native_no_follow_checks(self):
        with TemporaryDirectory(prefix="m20-no-follow-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = Path(directory) / "repo"
            handle = core.endpoint_open(fixture(path), 64 << 20, 0, 0)
            exchange(handle, HANDSHAKE)
            outside = Path(directory) / "outside"
            outside.write_bytes(b"x")
            digest = hashlib.sha256(b"x").hexdigest()
            pieces = path / ".dml-incremental-sync-v1" / "pieces"
            pieces.mkdir(parents=True)
            artifact = pieces / digest
            request = encoded(dict(op="has", kind="pieces", digest=digest, size=1, scope=None))
            try:
                os.link(outside, artifact)
                self.assertTrue(exchange(handle, request))
                artifact.unlink()
                if os.name != "nt":
                    artifact.symlink_to(outside)
                    with self.assertRaises(core.Error): core.endpoint_request(handle, request)
                    artifact.unlink()
                self.assertFalse(exchange(handle, request))
            finally:
                core.endpoint_close(handle)

    def test_payload_blocks_and_envelope_bounds(self):
        with TemporaryDirectory(prefix="m20-blocks-") as directory:
            directory = Path(directory).resolve(strict=True)
            path = Path(directory) / "repo"
            handle = core.endpoint_open(fixture(path), 64 << 20, 0, 0)
            exchange(handle, HANDSHAKE)
            payload = b"x" * 100000
            digest = hashlib.sha256(payload).hexdigest()
            try:
                action, _, size = core.endpoint_request(handle, encoded(dict(op="put", kind="pieces", digest=digest, size=len(payload), scope=None)))
                offset = 0
                while action == "read":
                    self.assertGreater(size, 0); self.assertLessEqual(size, 65536)
                    action, _, size = core.endpoint_advance(handle, payload[offset:offset + size])
                    offset = min(offset + 65536, len(payload))
                self.assertEqual(offset, len(payload)); self.assertEqual(action, "reply")
                core.endpoint_advance(handle, EMPTY)
                action, _, _ = core.endpoint_request(handle, encoded(dict(op="get", kind="pieces", digest=digest, size=len(payload), scope=None)))
                self.assertEqual(action, "reply")
                copied = bytearray()
                while True:
                    action, data, _ = core.endpoint_advance(handle, EMPTY)
                    if action == "done": break
                    self.assertEqual(action, "write"); self.assertLessEqual(len(data), 65536)
                    copied.extend(data)
                self.assertEqual(copied, payload)
            finally:
                core.endpoint_close(handle)
        for operation, field, maximum in (("tip", "ref", 4096), ("has_batch", "items", 65536),
                                           ("select_batch", "updates", 256 << 10),
                                           ("prune_receipt", "token", 1 << 20)):
            with self.subTest(operation=operation), self.assertRaises(core.Error) as rejected:
                core.endpoint_validate_request("ssh", encoded({"op": operation, field: "x" * maximum}))
            self.assertEqual(rejected.exception.args[0], "invalid_bounds")
        for kind, maximum in (("pieces", (16 << 20) + 24), ("manifests", 2 << 30)):
            request = dict(op="put", kind=kind, digest="1" * 64, size=maximum, scope=None)
            self.assertIsNone(core.endpoint_validate_request("ssh", encoded(request)))
            for size in (0, maximum + 1, True, -1):
                with self.subTest(kind=kind, size=size), self.assertRaises(core.Error):
                    core.endpoint_validate_request("ssh", encoded({**request, "size": size}))

    def test_reply_status_families_do_not_mix_service_or_adapter_errors_into_ssh(self):
        request = encoded(dict(op="tip", ref="main"))
        for status in ("transport_error", "outcome_unknown", "write_rejected", "conflict", "read_error"):
            with self.subTest(status=status):
                self.assertIsNone(core.endpoint_validate_reply("repository", request, encoded({"error": status})))
                with self.assertRaises(core.Error):
                    core.endpoint_validate_reply("ssh", request, encoded({"error": status, "terminal": False}))
        for status in ("permission_denied", "resource_error", "core_error", "cancelled", "not_attempted"):
            for kind in ("repository", "ssh"):
                reply = {"error": status, **({"terminal": False} if kind == "ssh" else {})}
                with self.subTest(kind=kind, status=status), self.assertRaises(core.Error):
                    core.endpoint_validate_reply(kind, request, encoded(reply))

    def test_request_reply_canonical_bounds_and_bad_arguments(self):
        for value in (b'{"op":"close"} ', b'{"op":"close","op":"close"}', b'{}', b'[]'):
            with self.subTest(value=value), self.assertRaises(core.Error):
                core.endpoint_validate_request("ssh", value)
        with self.assertRaises(core.Error):
            core.endpoint_validate_request("ssh", b" " * (1 << 20))
        for value in (None, "{}", bytearray(b"{}")):
            with self.subTest(value=value), self.assertRaises((TypeError, ValueError)):
                core.endpoint_validate_request("ssh", value)
        with self.assertRaises(ValueError):
            core.endpoint_validate_capabilities("old", b"{}")


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory(prefix="m20-allocation-") as directory:
        directory = Path(directory).resolve(strict=True)
        path = fixture(Path(directory) / "repo")
        failures = 0
        for position in range(100):
            result = None
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = core.endpoint_open(path, 64 << 20, 0, 0)
            except MemoryError:
                failures += 1
            finally:
                _testcapi.remove_mem_hooks()
            if result is not None:
                core.endpoint_close(result)
        for position in range(100):
            handle = core.endpoint_open(path, 64 << 20, 0, 0)
            _testcapi.set_nomemory(position, position + 1)
            try:
                core.endpoint_request(handle, HANDSHAKE)
            except MemoryError:
                failures += 1
            finally:
                _testcapi.remove_mem_hooks()
                core.endpoint_close(handle)
        for position in range(100):
            _testcapi.set_nomemory(position, position + 1)
            try:
                core.endpoint_validate_result("gc_collect", b'{"removed":true}')
            except (MemoryError, core.Error):
                pass
            else:
                raise AssertionError("malformed result accepted")
            finally:
                _testcapi.remove_mem_hooks()
        assert failures
        assert not (Path(path) / ".dml-incremental-sync-v1").exists()
        print(f"endpoint binding allocation: {failures} injected host failures; 300 scoped calls; cleanup passed")


def memory_sweep():
    import tracemalloc
    with TemporaryDirectory(prefix="m20-memory-") as directory:
        directory = Path(directory).resolve(strict=True)
        path = fixture(Path(directory) / "repo")
        def exercise():
            for _ in range(200):
                handle = core.endpoint_open(path, 64 << 20, 0, 0)
                try:
                    caps = exchange(handle, HANDSHAKE)
                    core.endpoint_validate_capabilities("ssh", encoded(caps))
                    exchange(handle, LIST)
                    core.endpoint_validate_result("gc_collect", b'{"removed":0}')
                finally:
                    core.endpoint_close(handle)
        exercise(); gc.collect(); tracemalloc.start(); exercise(); gc.collect()
        before = tracemalloc.get_traced_memory()[0]
        for _ in range(3):
            exercise(); gc.collect()
        after, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        assert after - before <= 4096, (before, after, peak)
        print(f"endpoint binding memory: retained delta {after-before} bytes; peak {peak}; 1000 scoped sessions")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

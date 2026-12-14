"""Regression checks for the test-only opaque repository/CAS protocol fixture."""
from hashlib import sha256
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

from remote_adapter_fixture import PROTOCOL, encoded


class FixtureTests(unittest.TestCase):
    def exchange(self, directory, backend, operations=(), *, handshake=None):
        handshake = handshake or {"op": "capabilities", "protocol": PROTOCOL, "backend": backend,
                                  "target": {"directory": str(directory)}, "runtime_options": {}}
        wire = encoded(handshake) + b"\n"
        for operation, payload in operations:
            wire += encoded(operation) + b"\n" + payload
        return subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("remote_adapter_fixture.py"))],
                              input=wire, capture_output=True, timeout=10)

    def test_timeout_fault_blocks_instead_of_crashing_before_handshake(self):
        with TemporaryDirectory() as temporary:
            for backend in ("testrepo", "testcas"):
                with self.subTest(backend=backend):
                    directory = Path(temporary) / backend
                    handshake = {"op": "capabilities", "protocol": PROTOCOL, "backend": backend,
                                 "target": {"directory": str(directory)}, "runtime_options": {"fault": "timeout"}}
                    with self.assertRaises(subprocess.TimeoutExpired) as expired:
                        subprocess.run([sys.executable, "-B", str(Path(__file__).with_name("remote_adapter_fixture.py"))],
                                       input=encoded(handshake) + b"\n", capture_output=True, timeout=1)
                    self.assertFalse(expired.exception.stdout)
                    self.assertFalse(expired.exception.stderr)
                    traced = json.loads((directory / "trace.jsonl").read_text())
                    self.assertIs(type(traced.pop("pid")), int)
                    self.assertEqual(traced, handshake)

    def test_handshake_rejects_old_protocol_wrong_backend_and_noncapabilities(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "never-created"
            valid = {"op": "capabilities", "protocol": PROTOCOL, "backend": "testcas",
                     "target": {"directory": str(directory)}, "runtime_options": {}}
            for changes in ({"protocol": "dml-remote-adapter-v0"}, {"backend": "wrong"}, {"op": "head"}):
                with self.subTest(changes=changes):
                    result = self.exchange(directory, "testcas", handshake={**valid, **changes})
                    self.assertEqual(json.loads(result.stdout), {"error": "unsupported_profile"})
                    self.assertFalse(directory.exists())

    def test_cas_invalid_keys_and_batch_bounds_are_framed_and_closeable(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "remote"
            operations = [({"op": "head", "key": key}, b"") for key in ("../escape", "/absolute")]
            operations += [({"op": "head_batch", "keys": keys}, b"") for keys in ([], ["x"] * 257)]
            operations += [({"op": "unknown"}, b""), ({"op": "close"}, b"")]
            result = self.exchange(directory, "testcas", operations)
            replies = [json.loads(line) for line in result.stdout.splitlines()]
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(replies[1:], [{"error": "invalid_argument"}] * 2 +
                             [{"error": "invalid_bounds"}] * 2 + [{"error": "protocol_error"}, {"ok": None}])
            self.assertFalse((directory.parent / "escape").exists())

    def test_cas_gc_paginated_namespace_and_exact_delete_guards(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "remote"
            objects = directory / "objects"
            (objects / "packs").mkdir(parents=True)
            key = "packs/" + "a" * 64
            (objects / key).write_bytes(b"orphan")
            (objects / "metadata.json").write_bytes(b"{}")
            (objects / "foreign").write_bytes(b"protected")
            operations = [({"op": "list_page", "continuation": None, "limit": 1}, b""),
                          ({"op": "list_page", "continuation": "1", "limit": 1}, b""),
                          ({"op": "list_page", "continuation": "2", "limit": 1}, b""),
                          ({"op": "delete_object", "key": "metadata.json"}, b""),
                          ({"op": "delete_object", "key": "foreign"}, b""),
                          ({"op": "delete_object", "key": "pieces/"+"a"*64}, b""),
                          ({"op": "delete_object", "key": "manifests/"+"a"*64}, b""),
                          ({"op": "delete_object", "key": key}, b""), ({"op": "close"}, b"")]
            result = self.exchange(directory, "testcas", operations)
            replies = [json.loads(line) for line in result.stdout.splitlines()]
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(set(replies[0]["ok"]["features"]), {"head_batch", "get_range", "list_page", "delete_object"})
            self.assertEqual(replies[1:4], [{"ok": {"objects": [{"key": "foreign", "size": 9}], "continuation": "1"}},
                                          {"ok": {"objects": [{"key": "metadata.json", "size": 2}], "continuation": "2"}},
                                          {"ok": {"objects": [{"key": key, "size": 6}], "continuation": None}}])
            self.assertEqual(replies[4:], [{"error": "invalid_argument"}]*4 + [{"ok": None}, {"ok": None}])
            self.assertEqual((objects / "metadata.json").read_bytes(), b"{}")
            self.assertEqual((objects / "foreign").read_bytes(), b"protected")
            self.assertFalse((objects / key).exists())

    def test_cas_old_gc_capabilities_and_partial_delete_fault(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "old"
            handshake = {"op": "capabilities", "protocol": PROTOCOL, "backend": "testcas",
                         "target": {"directory": str(directory)}, "runtime_options": {"gc": False}}
            result = self.exchange(directory, "testcas", [({"op": "list_page", "continuation": None, "limit": 1}, b""),
                                   ({"op": "delete_object", "key": "packs/" + "a" * 64}, b""), ({"op": "close"}, b"")],
                                   handshake=handshake)
            replies = [json.loads(line) for line in result.stdout.splitlines()]
            self.assertEqual(replies[0]["ok"]["features"], ["head_batch", "get_range"])
            self.assertEqual(replies[1:], [{"error": "unsupported_profile"}] * 2 + [{"ok": None}])
            directory = Path(temporary) / "partial"
            (directory / "objects/packs").mkdir(parents=True)
            keys = ["packs/" + char * 64 for char in "ab"]
            for key in keys:
                (directory / "objects" / key).write_bytes(b"orphan")
            handshake.update(target={"directory": str(directory)}, runtime_options={"fault": "gc-delete-partial"})
            result = self.exchange(directory, "testcas", [*[( {"op": "delete_object", "key": key}, b"") for key in keys],
                                                         ({"op": "close"}, b"")], handshake=handshake)
            replies = [json.loads(line) for line in result.stdout.splitlines()]
            self.assertEqual(replies[1:], [{"ok": None}, {"error": "write_rejected"}, {"ok": None}])
            self.assertFalse((directory / "objects" / keys[0]).exists())
            self.assertTrue((directory / "objects" / keys[1]).exists())

    def test_cas_ranges_slice_sha_and_invalid_forms_are_closeable(self):
        from io import BytesIO
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "remote"
            objects = directory / "objects"
            objects.mkdir(parents=True)
            data = b"first\x00\nlast"
            (objects / "key").write_bytes(data)
            bounds = ([0, 0], [len(data) - 1] * 2, [0, len(data) - 1])
            invalid = (None, True, [], [0], [0, 1, 2], [True, 0], [-1, 0], [1, 0], [0, 1 << 64], [0, 2 << 30])
            operations = [({"op": "get", "key": "key", "range": value}, b"") for value in (*bounds, *invalid)]
            operations += [({"op": "get_metadata", "range": [0, 0]}, b""), ({"op": "close"}, b"")]
            result = self.exchange(directory, "testcas", operations)
            self.assertEqual(result.returncode, 0, result.stderr)
            output = BytesIO(result.stdout)
            self.assertIn("get_range", json.loads(output.readline())["ok"]["features"])
            for start, end in bounds:
                expected = data[start:end + 1]
                self.assertEqual(json.loads(output.readline()), {"ok": {"size": len(expected), "sha256": sha256(expected).hexdigest()}})
                self.assertEqual(output.read(len(expected)), expected)
            for _ in invalid:
                self.assertEqual(json.loads(output.readline()), {"error": "invalid_bounds"})
            self.assertEqual(json.loads(output.readline()), {"error": "protocol_error"})
            self.assertEqual(json.loads(output.readline()), {"ok": None})
            self.assertFalse(output.read())
            handshake = {"op": "capabilities", "protocol": PROTOCOL, "backend": "testcas",
                         "target": {"directory": str(directory)}, "runtime_options": {"get_range": False}}
            result = self.exchange(directory, "testcas", [({"op": "get", "key": "key", "range": [0, 0]}, b""),
                                                           ({"op": "close"}, b"")], handshake=handshake)
            self.assertEqual([json.loads(line) for line in result.stdout.splitlines()][1:],
                             [{"error": "unsupported_profile"}, {"ok": None}])

    def test_repository_bad_put_never_replaces_completed_object(self):
        with TemporaryDirectory() as temporary:
            directory = Path(temporary) / "remote"
            body = b'original\x00\n{"op":"close"}\xff'
            digest = sha256(body).hexdigest()
            fields = {"kind": "pieces", "digest": digest, "size": len(body)}
            operations = [({"op": "put", **fields}, body),
                          ({"op": "put", **fields}, b"x" * len(body)),
                          ({"op": "has", **fields}, b""), ({"op": "close"}, b"")]
            result = self.exchange(directory, "testrepo", operations)
            replies = [json.loads(line) for line in result.stdout.splitlines()]
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(replies[1:], [{"ok": None}, {"error": "integrity_error"}, {"ok": True}, {"ok": None}])
            self.assertEqual((directory / "objects" / "pieces" / digest).read_bytes(), body)
            self.assertEqual([file.name for file in (directory / "objects" / "pieces").iterdir()], [digest])

    def test_truncated_put_cleans_temporary_files(self):
        with TemporaryDirectory() as temporary:
            for backend in ("testrepo", "testcas"):
                with self.subTest(backend=backend):
                    directory = Path(temporary) / backend
                    fields = ({"kind": "pieces", "digest": "0" * 64} if backend == "testrepo" else
                              {"key": "pieces/" + "0" * 64, "sha256": "0" * 64})
                    operation = "put" if backend == "testrepo" else "put_immutable"
                    result = self.exchange(directory, backend, [({"op": operation, "size": 100, **fields}, b"short")])
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(list((directory / "objects" / "pieces").iterdir()), [])


if __name__ == "__main__":
    unittest.main()

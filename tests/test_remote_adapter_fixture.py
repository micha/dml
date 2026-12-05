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

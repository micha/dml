"""Independent canonical DMLL/DMLM vectors, not production-generated oracles."""

from hashlib import sha256
from io import BytesIO
from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from daggerml import core
from daggerml._atomic_sync import split_stream as split_batch
from daggerml._incremental_files import Manifest, CanonicalManifest, native_manifest, split_stream
from daggerml._sync_files import Files, SyncError, encoded

TREE = bytes.fromhex("3d59a6a9e972e506439764c073478164")
BASE = bytes.fromhex("d371ef52cac51307726f79c02f367a56")
CHILD = bytes.fromhex("964f70d29d2e06523c0fded8f1d94528")
PACKED = [bytes.fromhex(value) for value in (
    "444d4c310100050018000000000000000000000000000000",
    "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
    "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56")]
FRAMES = [struct.pack("<HHI16s", kind, 0, len(packed), identifier) + packed
          for kind, identifier, packed in zip((5, 6, 6), (TREE, BASE, CHILD), PACKED)]


def vector(roots, frames):
    stream = (struct.pack("<4sIIIQ", b"DMLL", 1, len(roots), 0, len(frames))
              + b"".join(roots) + b"".join(frames))
    manifest = f"DMLM 1 {len(roots)} {len(frames)} {len(stream)} {sha256(stream).hexdigest()}\n".encode()
    manifest += b"".join(f"root {root.hex()}\n".encode() for root in roots)
    for frame in frames:
        kind, _, _, identifier = struct.unpack_from("<HHI16s", frame)
        manifest += f"{kind} {identifier.hex()} {sha256(frame).hexdigest()} {len(frame)}\n".encode()
    return stream, manifest


class StreamGrammarTests(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(prefix="dml-m14-grammar-")
        self.directory = Path(self.temporary.name).resolve(strict=True)
        self.files = Files(self.directory / "data")
        self.index = 0

    def tearDown(self):
        self.temporary.cleanup()

    def path(self, data):
        self.index += 1
        result = self.directory / str(self.index)
        result.write_bytes(data)
        return result

    def test_independent_single_shared_and_delete_only(self):
        for roots, frames in (([BASE], FRAMES[:2]), (sorted([BASE, CHILD]), FRAMES), ([], [])):
            with self.subTest(roots=roots):
                stream, raw = vector(roots, frames)
                manifest = CanonicalManifest(self.path(raw))
                self.assertEqual(manifest.roots, [root.hex() for root in roots])
                self.assertEqual(manifest.total, len(stream))
                self.assertEqual(native_manifest(core.manifest_validate_reader, BytesIO(raw))["manifest_bytes"], len(raw))
                for frame in frames:
                    self.files.put("pieces", sha256(frame).hexdigest(), len(frame), BytesIO(frame))
                output = self.directory / f"assembled-{self.index}"
                manifest.assemble(self.files, output)
                self.assertEqual(output.read_bytes(), stream)
                output_manifest = self.directory / f"manifest-{self.index}"
                result = split_batch(self.path(stream), self.files, output_manifest)
                self.assertEqual(result.path.read_bytes(), raw)
                if len(roots) == 1:
                    self.assertEqual(Manifest(manifest.path).root, roots[0].hex())
                    scalar = split_stream(self.path(stream), self.files, self.directory / f"scalar-{self.index}")
                    self.assertEqual(scalar.path.read_bytes(), raw)
                else:
                    with self.assertRaises(SyncError):
                        Manifest(manifest.path)
                    with self.assertRaises(SyncError):
                        split_stream(self.path(stream), self.files, self.directory / f"scalar-{self.index}")
        empty = CanonicalManifest(self.path(vector([], [])[1]))
        from runpy import run_path
        batch = run_path(str(Path(__file__).with_name("operation_fixtures.py")))["batch"]
        row = {"kind": "head", "name": "main", "op": "delete", "expected": BASE.hex(), "target": None}
        intent = batch("push", {"backend": "plugin", "label": "grammar"}, [row],
                       {"pointers": [], "manifest_sha256": empty.digest, "stream_sha256": empty.stream_hash})
        core.operation_canonicalize("intent", encoded(intent))
        empty.check_intent(intent)
        # Admissibility is checked by the native operation owner, never by a
        # Python manifest subtype or a partial saved-intent grammar.
        for change in ({"action": "fetch"}, {"updates": []}, {"updates": [{**row, "op": "put"}]}):
            with self.assertRaises(core.Error):
                core.operation_canonicalize("intent", encoded({**intent, **change}))
        for key in ("stream_sha256", "manifest_sha256"):
            with self.assertRaises(SyncError):
                empty.check_intent({**intent, key: "0" * 64})

    def test_empty_fetch_cannot_be_looked_up_as_publication(self):
        from daggerml import _atomic_sync as batch, _incremental_sync as sync
        from runpy import run_path
        batch_operation = run_path(str(Path(__file__).with_name('operation_fixtures.py')))["batch"]
        intent = batch_operation("fetch", {"backend": "filesystem", "repository": str(self.directory / "remote")},
                                 [], {"pointers": [], "stream_sha256": "0" * 64, "manifest_sha256": "0" * 64},
                                 repository=self.directory / "local", label="origin")
        # Empty fetch is rejected by the native operation owner before any saved
        # checkpoint exists; there is no partial intent to reinterpret as a push.
        with self.assertRaises(SyncError) as rejected:
            sync.save_state(self.directory, intent)
        self.assertEqual(rejected.exception.status, "invalid_argument")
        self.assertFalse((self.directory / "intent.json").exists())

    def test_manifest_rejections(self):
        _, raw = vector([BASE], FRAMES[:2])
        header, root, *rows = raw.splitlines(keepends=True)
        negatives = [raw.replace(b"DMLM 1", f"DMLM {version}".encode(), 1) for version in (2, 3, 4)]
        negatives += [raw[:-1], raw + b"\n", raw.replace(b"DMLM 1 1", b"DMLM 1 01", 1),
                      raw.replace(b"DMLM 1 1", b"DMLM 1 +1", 1),
                      raw.replace(b"DMLM 1 1", b"DMLM 1 -1", 1),
                      raw.replace(b"DMLM 1 1", b"DMLM 1  1", 1),
                      header.rstrip(b"\n") + b" extra\n" + root + b"".join(rows),
                      raw.replace(b"\n5 ", b"\n1 "), raw.replace(b" 48\n", b" 048\n"),
                      raw.replace(b" 2 152 ", b" 2 153 "),
                      b"DMLM 1 " + b"1" * 250 + b"\n", raw.replace(b" 1 2 ", b" 257 2 ", 1),
                      raw.replace(b" 1 2 ", b" 1 16777217 ", 1),
                      raw.replace(b" 152 ", b" 1099511627777 ", 1)]
        _, multi = vector(sorted([BASE, CHILD]), FRAMES)
        lines = multi.splitlines(keepends=True)
        negatives += [lines[0] + lines[1] + lines[1] + b"".join(lines[3:]),
                      lines[0] + lines[2] + lines[1] + b"".join(lines[3:])]
        for invalid in negatives:
            with self.subTest(invalid=invalid[:90]), self.assertRaises((SyncError, UnicodeError)):
                CanonicalManifest(self.path(invalid))
            with self.assertRaises((SyncError, UnicodeError)):
                native_manifest(core.manifest_validate_reader, BytesIO(invalid))
        # The actual size guard runs before hashing a sparse oversized file.
        sparse = self.path(b"")
        with sparse.open("r+b") as output:
            output.truncate((2 << 30) + 1)
        with self.assertRaises(SyncError):
            CanonicalManifest(sparse)

    def test_hashes_do_not_replace_typed_identity_or_native_closure(self):
        stream, raw = vector([CHILD], FRAMES)
        for frame in FRAMES:
            self.files.put("pieces", sha256(frame).hexdigest(), len(frame), BytesIO(frame))
        for invalid in (raw.replace(b"\n5 ", b"\n3 "), raw.replace(TREE.hex().encode(), b"0" * 32),
                        raw.replace(sha256(stream).hexdigest().encode(), b"0" * 64)):
            manifest = CanonicalManifest(self.path(invalid))
            with self.assertRaises(SyncError):
                manifest.assemble(self.files, self.directory / f"bad-{self.index}")
        # All these streams/manifests have honest SHA-256 values. Native import
        # must still reject missing/duplicate/reordered/extra records and roots.
        broken = [([CHILD], FRAMES[1:]), ([CHILD], [FRAMES[1], FRAMES[0], FRAMES[2]]),
                  ([CHILD], [FRAMES[0], *FRAMES]), ([BASE], FRAMES), ([TREE], FRAMES[:1]),
                  ([bytes(16)], FRAMES), (sorted([BASE, bytes(16)]), FRAMES)]
        repo = core.repo_open(self.directory / "repo", True, 32 << 20)
        try:
            for roots, frames in broken:
                data, _ = vector(roots, frames)
                with self.subTest(roots=roots), self.assertRaises(core.Error):
                    core.repo_import_file(repo, self.path(data), self.directory / f"scratch-{self.index}")
            old = struct.pack("<4sI16sQ", b"DMLL", 1, CHILD, 3) + b"".join(FRAMES)
            version2 = stream[:4] + struct.pack("<I", 2) + stream[8:]
            for invalid in (old, version2, stream + b"\0"):
                with self.assertRaises(SyncError):
                    split_batch(self.path(invalid), self.files, self.directory / f"bad-split-{self.index}")
        finally:
            core.repo_close(repo)


if __name__ == "__main__":
    unittest.main()

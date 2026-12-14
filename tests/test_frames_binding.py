"""DMLF public/installed binding: independent bytes and poisoning boundaries."""

from pathlib import Path
import os
import struct
from tempfile import TemporaryDirectory
from threading import Thread
import unittest

from daggerml import core

TREE = bytes.fromhex("3d59a6a9e972e506439764c073478164")
BASE = bytes.fromhex("d371ef52cac51307726f79c02f367a56")
CHILD = bytes.fromhex("964f70d29d2e06523c0fded8f1d94528")
PACKED = [bytes.fromhex(value) for value in (
    "444d4c310100050018000000000000000000000000000000",
    "444d4c31010006002800000000000000000000003d59a6a9e972e506439764c07347816400000000",
    "444d4c31010006003800000000000000000000003d59a6a9e972e506439764c07347816401000000d371ef52cac51307726f79c02f367a56")]
FRAMES = [struct.pack("<HHI16s", kind, 0, len(packed), identifier) + packed
          for kind, identifier, packed in zip((5, 6, 6), (TREE, BASE, CHILD), PACKED)]


def vector(frames):
    return struct.pack("<4sIQ", b"DMLF", 1, len(frames)) + b"".join(frames)


class BytesPath:
    def __init__(self, path):
        self.path = path

    def __fspath__(self):
        return os.fsencode(self.path)


class FramesBindingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(prefix="dml-frames-binding-")
        self.directory = Path(self.temporary.name).resolve()
        self.repo = core.repo_open(self.directory / "repo", True, 32 << 20)
        self.file = self.directory / "frames.dmlf"

    def tearDown(self):
        core.repo_close(self.repo)
        self.temporary.cleanup()

    def seed(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        core.txn_put_object(tx, core.REC_TREE, PACKED[0])
        core.txn_put_object(tx, core.REC_COMMIT, PACKED[1])
        core.txn_commit(tx)

    def error(self, status, call):
        with self.assertRaises(core.Error) as caught:
            call()
        self.assertEqual(caught.exception.args[0], status)

    def absent_child(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            self.error("not_found", lambda: core.txn_get_object(tx, core.REC_COMMIT, CHILD))
        finally:
            core.txn_abort(tx)

    def test_pathlike_bytes_str_repeated_reuse_and_atomic_tracking(self):
        self.seed()
        # This delta deliberately omits the locally present tree and parent.
        self.file.write_bytes(vector([FRAMES[2], FRAMES[2]]))
        for path in (self.file, str(self.file), os.fsencode(self.file), BytesPath(self.file)):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            self.assertIsNone(core.txn_import_frames_file(tx, path))
            self.assertEqual(core.txn_get_object(tx, core.REC_COMMIT, CHILD), PACKED[2])
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", CHILD, None)
            core.txn_tracking_tag_advance_expected(tx, b"origin", b"release", CHILD, None)
            core.txn_abort(tx)
            self.absent_child()
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        core.txn_import_frames_file(tx, self.file)
        core.txn_tracking_ref_advance_expected(tx, b"origin", b"main", CHILD, None)
        core.txn_tracking_tag_advance_expected(tx, b"origin", b"release", CHILD, None)
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            self.assertEqual(core.txn_get_object(tx, core.REC_COMMIT, CHILD), PACKED[2])
            self.assertEqual(core.txn_tracking_ref_get(tx, b"origin", b"main"), CHILD)
            self.assertEqual(core.txn_tracking_tag_get(tx, b"origin", b"release"), CHILD)
        finally:
            core.txn_abort(tx)

    def test_empty_dmlf_does_not_end_writer(self):
        self.file.write_bytes(vector([]))
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        core.txn_import_frames_file(tx, self.file)
        self.assertEqual(core.txn_put_object(tx, core.REC_TREE, PACKED[0]), TREE)
        core.txn_commit(tx)

    def test_pre_c_path_conversion_errors_leave_writer_usable(self):
        class RaisingPath:
            def __fspath__(self):
                raise LookupError("conversion failed before C")

        for path, exception in ((None, TypeError), (42, TypeError), (object(), TypeError),
                                ("bad\0path", ValueError), (b"bad\0path", ValueError),
                                (RaisingPath(), LookupError)):
            with self.subTest(path=type(path).__name__):
                tx = core.txn_begin(self.repo, core.TXN_WRITE)
                with self.assertRaises(exception):
                    core.txn_import_frames_file(tx, path)
                self.assertEqual(core.txn_put_object(tx, core.REC_TREE, PACKED[0]), TREE)
                core.txn_commit(tx)

    def test_entered_native_failure_poison_rolls_back_caller_and_import_writes(self):
        self.seed()
        for payload, status in ((vector(FRAMES) + b"!", "invalid_bounds"),
                                (vector([FRAMES[2]]), "ok"),
                                (vector([FRAMES[2]])[:-1], "invalid_bounds"),
                                (b"", "invalid_bounds"),
                                (b"NOPE" + vector([])[4:], "invalid_header")):
            self.file.write_bytes(payload)
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            core.txn_tracking_ref_advance_expected(tx, b"origin", b"before", BASE, None)
            if status == "ok":
                core.txn_import_frames_file(tx, self.file)
                core.txn_abort(tx)
            else:
                self.error(status, lambda: core.txn_import_frames_file(tx, self.file))
                self.error("invalid_state", lambda: core.txn_import_frames_file(tx, self.file))
                self.error("invalid_state", lambda: core.txn_commit(tx))
            self.absent_child()
            read = core.txn_begin(self.repo, core.TXN_READ)
            try:
                self.assertEqual(core.txn_get_object(read, core.REC_COMMIT, BASE), PACKED[1])
                self.error("not_found", lambda: core.txn_tracking_ref_get(read, b"origin", b"before"))
            finally:
                core.txn_abort(read)

    def test_empty_and_missing_paths_poison_after_native_entry(self):
        for path, status in (("", "invalid_argument"), (self.file, "storage_error")):
            tx = core.txn_begin(self.repo, core.TXN_WRITE)
            core.txn_put_object(tx, core.REC_TREE, PACKED[0])
            self.error(status, lambda: core.txn_import_frames_file(tx, path))
            self.error("invalid_state", lambda: core.txn_commit(tx))
            read = core.txn_begin(self.repo, core.TXN_READ)
            try:
                self.error("not_found", lambda: core.txn_get_object(read, core.REC_TREE, TREE))
            finally:
                core.txn_abort(read)

    def test_read_closed_foreign_and_cross_thread_handles(self):
        self.seed()
        self.file.write_bytes(vector([]))
        tx = core.txn_begin(self.repo, core.TXN_READ)
        self.error("invalid_state", lambda: core.txn_import_frames_file(tx, self.file))
        self.assertEqual(core.txn_get_object(tx, core.REC_COMMIT, BASE), PACKED[1])
        core.txn_abort(tx)
        self.error("invalid_state", lambda: core.txn_import_frames_file(tx, self.file))
        with self.assertRaises(TypeError):
            core.txn_import_frames_file(self.repo, self.file)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        outcomes = []

        def misuse():
            try:
                core.txn_import_frames_file(tx, self.file)
            except RuntimeError:
                outcomes.append("rejected")

        thread = Thread(target=misuse)
        thread.start()
        thread.join()
        self.assertEqual(outcomes, ["rejected"])
        core.txn_import_frames_file(tx, self.file)
        core.txn_commit(tx)


if __name__ == "__main__":
    unittest.main()

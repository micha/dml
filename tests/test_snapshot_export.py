"""Native export binding/lifetime checks with independent DMLL byte vectors."""

from hashlib import sha256
from pathlib import Path
import os
import struct
from tempfile import TemporaryDirectory
import subprocess
import sys
import unittest

from daggerml import core
from daggerml._record_stream import export_stream
from daggerml import _staging_admin

# Frozen independently encoded records/IDs, not production-generated expected bytes.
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
    return (struct.pack("<4sIIIQ", b"DMLL", 1, len(roots), 0, len(frames))
            + b"".join(roots) + b"".join(frames))


class SnapshotExportTests(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(prefix="dml-m15-export-")
        self.directory = Path(self.temporary.name).resolve()
        self.repo = core.repo_open(self.directory / "repo", True, 32 << 20)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        self.assertEqual(core.txn_put_object(tx, core.REC_TREE, PACKED[0]), TREE)
        self.assertEqual(core.txn_put_object(tx, core.REC_COMMIT, PACKED[1]), BASE)
        self.assertEqual(core.txn_put_object(tx, core.REC_COMMIT, PACKED[2]), CHILD)
        core.txn_ref_create(tx, b"same", CHILD)
        core.txn_tag_create(tx, b"same", BASE)
        core.txn_commit(tx)
        self.number = 0

    def tearDown(self):
        core.repo_close(self.repo)
        self.temporary.cleanup()

    def path(self):
        self.number += 1
        return self.directory / f"export-{self.number}.dmll"

    def call(self, tx, roots=(), selections=(), reachable=False, *, path=None, parent=None):
        path = self.path() if path is None else path
        result = core.txn_export_file(tx, path, self.directory if parent is None else parent,
                                      roots, selections, reachable)
        self.assertFalse(list(self.directory.glob(".dml-export-*")))
        return path, result

    def check_vector(self, path, result, roots, frames):
        stream = vector(roots, frames)
        self.assertEqual(path.read_bytes(), stream)
        self.assertEqual(result, {"roots": tuple(roots), "record_count": len(frames),
                                  "total_bytes": len(stream), "sha256": sha256(stream).digest()})

    def test_independent_bytes_empty_scalar_shared_union_and_copied_result(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            for supplied, roots, frames in (((), [], []), ((BASE,), [BASE], FRAMES[:2]),
                    ((CHILD, BASE, CHILD), sorted([BASE, CHILD]), FRAMES)):
                path, result = self.call(tx, supplied)
                self.check_vector(path, result, roots, frames)
            retained = result
        finally:
            core.txn_abort(tx)
        core.repo_close(self.repo)
        self.repo = core.repo_open(self.directory / "repo", False, 32 << 20)
        self.check_vector(path, retained, sorted([BASE, CHILD]), FRAMES)

    def test_head_tag_selection_and_assertion_before_target_lookup(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            for kind, root, frames in ((core.REF_HEAD, CHILD, FRAMES),
                                       (core.REF_TAG, BASE, FRAMES[:2])):
                path, result = self.call(tx, (), ((kind, b"same", None),))
                self.check_vector(path, result, [root], frames)
            path, result = self.call(tx, (CHILD,), ((core.REF_HEAD, b"same", CHILD),))
            self.check_vector(path, result, [CHILD], FRAMES)
            path = self.path()
            with self.assertRaises(core.Error) as caught:
                self.call(tx, (bytes(16),), ((core.REF_HEAD, b"same", BASE),), path=path)
            self.assertEqual(getattr(caught.exception, "cause", None), "invalid_state")
            self.assertFalse(path.exists())
            self.assertFalse(list(self.directory.glob(".dml-export-*")))
            self.assertEqual(core.txn_ref_get(tx, b"same"), CHILD)
            path = self.path()
            with self.assertRaises(core.Error) as absent:
                self.call(tx, (bytes(16),), ((core.REF_HEAD, b"absent", BASE),), path=path)
            self.assertEqual(absent.exception.args[0], "not_found")
            self.assertEqual(absent.exception.stage, "export.selection")
            self.assertFalse(path.exists())
        finally:
            core.txn_abort(tx)
        self.assertEqual(export_stream(self.repo, None, self.path(), b"same", ref_kind="tag"), BASE)
        self.assertEqual(export_stream(self.repo, None, self.path(), roots=[CHILD, BASE, CHILD]),
                         sorted([BASE, CHILD]))
        with self.assertRaises(core.Error) as caught:
            export_stream(self.repo, None, self.path(), roots=[bytes(16)],
                          selections=[("head", "same", BASE)])
        self.assertEqual(caught.exception.args[0], "invalid_state")
        self.assertEqual(caught.exception.cause, "invalid_state")

    def test_recovery_authorizes_only_live_head_tag_ancestry(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path, result = self.call(tx, (BASE,), reachable=True)
            self.check_vector(path, result, [BASE], FRAMES[:2])
        finally:
            core.txn_abort(tx)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        core.txn_ref_delete_expected(tx, b"same", CHILD)
        core.txn_tag_delete_expected(tx, b"same", BASE)
        core.txn_index_create(tx, b"retained", CHILD)
        core.txn_tracking_ref_advance_expected(tx, b"origin", b"retained", CHILD, None)
        core.txn_tracking_tag_advance_expected(tx, b"origin", b"retained", CHILD, None)
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path = self.path()
            with self.assertRaises(core.Error) as caught:
                self.call(tx, (BASE,), reachable=True, path=path)
            self.assertEqual(caught.exception.args[0], "not_found")
            self.assertFalse(path.exists())
            # Explicit trusted local export is independent of live authorization.
            path, result = self.call(tx, (BASE,))
            self.check_vector(path, result, [BASE], FRAMES[:2])
        finally:
            core.txn_abort(tx)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        core.txn_tag_create(tx, b"live", CHILD)
        core.txn_commit(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path, result = self.call(tx, (BASE,), reachable=True)
            self.check_vector(path, result, [BASE], FRAMES[:2])
        finally:
            core.txn_abort(tx)

    def test_snapshot_does_not_adopt_concurrent_source_ref_movement(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        writer = subprocess.run([sys.executable, "-B", "-c", """
from daggerml import core
import sys
repo = core.repo_open(sys.argv[1], False, 32 << 20)
tx = core.txn_begin(repo, core.TXN_WRITE)
core.txn_ref_update(tx, b'same', bytes.fromhex(sys.argv[2]))
core.txn_commit(tx)
core.repo_close(repo)
""", str(self.directory / "repo"), BASE.hex()], capture_output=True, text=True, timeout=30)
        try:
            self.assertEqual(writer.returncode, 0, writer.stderr)
            path, result = self.call(tx, (), ((core.REF_HEAD, b"same", CHILD),))
            self.check_vector(path, result, [], [])
            path, result = self.call(tx, (), ((core.REF_HEAD, b"same", None),))
            self.check_vector(path, result, [CHILD], FRAMES)
        finally:
            core.txn_abort(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path, result = self.call(tx, (), ((core.REF_HEAD, b"same", None),))
            self.check_vector(path, result, [BASE], FRAMES[:2])
        finally:
            core.txn_abort(tx)

    def test_existing_output_missing_root_wrong_type_and_failed_scratch_preserve_reader(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path = self.path()
            path.write_bytes(b"unrelated caller file")
            with self.assertRaises(core.Error):
                self.call(tx, (BASE,), path=path)
            self.assertEqual(path.read_bytes(), b"unrelated caller file")
            for root in (bytes(16), TREE):
                path = self.path()
                with self.assertRaises(core.Error):
                    self.call(tx, (root,), path=path)
                self.assertFalse(path.exists())
            path = self.path()
            parent = self.directory / "absent-parent"
            with self.assertRaises(core.Error):
                self.call(tx, (BASE,), path=path, parent=parent)
            self.assertFalse(path.exists())
            self.assertFalse(parent.exists())
            self.assertEqual(core.txn_ref_get(tx, b"same"), CHILD)
        finally:
            core.txn_abort(tx)

    def test_strict_frozen_binding_shapes_and_handle_lifetimes(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        path = self.path()
        try:
            invalid = [([BASE], (), False), ((BASE,), [], False), ((BASE,), (), 1),
                       ((BASE.hex(),), (), False), ((b"short",), (), False),
                       ((BASE,), ([core.REF_HEAD, b"same", None],), False),
                       ((BASE,), ((True, b"same", None),), False),
                       ((BASE,), ((core.REF_HEAD, "same", None),), False),
                       ((BASE,), ((core.REF_HEAD, b"same", "text ID"),), False),
                       ((BASE,), ((2, b"same", None),), False)]
            for roots, selections, reachable in invalid:
                with self.subTest(roots=roots, selections=selections), self.assertRaises((TypeError, ValueError)):
                    core.txn_export_file(tx, path, self.directory, roots, selections, reachable)
                self.assertFalse(path.exists())
            for roots, selections in (((BASE,) * 257, ()),
                                      ((), ((core.REF_HEAD, b"same", None),) * 257)):
                with self.assertRaises(core.Error) as caught:
                    core.txn_export_file(tx, path, self.directory, roots, selections, False)
                self.assertEqual(caught.exception.args[0], "invalid_bounds")
                self.assertFalse(path.exists())
        finally:
            core.txn_abort(tx)
        with self.assertRaises(RuntimeError):
            core.txn_export_file(tx, path, self.directory, (BASE,), (), False)
        writer = core.txn_begin(self.repo, core.TXN_WRITE)
        try:
            with self.assertRaises(core.Error) as caught:
                core.txn_export_file(writer, path, self.directory, (BASE,), (), False)
            self.assertEqual(caught.exception.cause, "invalid_state")
            self.assertEqual(core.txn_ref_get(writer, b"same"), CHILD)
        finally:
            core.txn_abort(writer)

    def test_aggregate_root_dedup_precedes_distinct_selected_root_limit(self):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            path, result = self.call(tx, (BASE,) * 256, ((core.REF_HEAD, b"same", None),))
            self.check_vector(path, result, sorted([BASE, CHILD]), FRAMES)
        finally:
            core.txn_abort(tx)

    def test_path_conversion_revalidates_transaction_and_rejects_nul(self):
        path = self.path()
        tx = core.txn_begin(self.repo, core.TXN_READ)
        class AbortPath:
            def __fspath__(self):
                core.txn_abort(tx)
                return str(path)
        try:
            with self.assertRaises((core.Error, RuntimeError)):
                core.txn_export_file(tx, AbortPath(), self.directory, (BASE,), (), False)
            self.assertFalse(path.exists())
        finally:
            core.txn_abort(tx)
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            for output, parent in ((str(path) + "\0ignored", self.directory),
                                   (path, str(self.directory) + "\0ignored")):
                with self.assertRaises(ValueError):
                    core.txn_export_file(tx, output, parent, (BASE,), (), False)
                self.assertFalse(path.exists())
            self.assertEqual(core.txn_ref_get(tx, b"same"), CHILD)
        finally:
            core.txn_abort(tx)

    def test_external_staging_closed_native_scratch_grammar(self):
        sidecar = self.directory / "repo" / _staging_admin.SIDECAR
        capture = sidecar / ".capture-abcdefgh"
        for name in (".dml-export-Abcd12", ".dml-export-123-456-789"):
            child = capture / name
            child.mkdir(parents=True)
            (child / "index").write_bytes(b"partial LMDB index")
        report = _staging_admin.inspect(self.directory / "repo")
        self.assertTrue(report["cleanup_allowed"])
        self.assertEqual(report["temporary"]["files"], 2)
        _staging_admin.cleanup(self.directory / "repo", report["token"], True)
        self.assertFalse(capture.exists())
        for name, child_name in ((".dml-records-abcdefgh", "index.sqlite"),
                                 (".dml-export-Abcd12", "index-lock"),
                                 (".dml-export-Abcd12", "index.sqlite"),
                                 (".dml-export-too-long", "index")):
            child = capture / name
            child.mkdir(parents=True)
            file = child / child_name
            file.write_bytes(b"unrelated")
            report = _staging_admin.inspect(self.directory / "repo")
            self.assertFalse(report["cleanup_allowed"])
            self.assertIsNone(report["token"])
            with self.assertRaises(_staging_admin.SyncError):
                _staging_admin.cleanup(self.directory / "repo", report["token"], True)
            self.assertEqual(file.read_bytes(), b"unrelated")
            file.unlink()
            child.rmdir()


def allocation_sweep():
    """Test-only CPython allocation failures, including copied native results."""
    import _testcapi
    with TemporaryDirectory(prefix="dml-m15-export-alloc-") as directory:
        directory = Path(directory).resolve()
        output_parent, scratch_parent = directory / "output", directory / "scratch"
        output_parent.mkdir()
        scratch_parent.mkdir()
        path = output_parent / "stream.dmll"
        repo = core.repo_open(directory / "repo", True, 32 << 20)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        core.txn_put_object(tx, core.REC_TREE, PACKED[0])
        core.txn_put_object(tx, core.REC_COMMIT, PACKED[1])
        core.txn_put_object(tx, core.REC_COMMIT, PACKED[2])
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        args = (tx, str(path), str(scratch_parent), (BASE, CHILD), (), False)
        expected = {"roots": tuple(sorted([BASE, CHILD])), "record_count": 3,
                    "total_bytes": len(vector(sorted([BASE, CHILD]), FRAMES)),
                    "sha256": sha256(vector(sorted([BASE, CHILD]), FRAMES)).digest()}
        failures = copied_result_failures = 0
        before = core.txn_stats(tx)
        try:
            for position in range(128):
                # Scratch lives elsewhere. A changed output-parent timestamp on
                # MemoryError therefore proves native output was created and the
                # subsequent Python result-copy failure removed that owned file.
                os.utime(output_parent, ns=(1_000_000_000, 1_000_000_000))
                timestamp = output_parent.stat().st_mtime_ns
                failed = False
                result = service_error = None
                _testcapi.set_nomemory(position, position + 1)
                try:
                    result = core.txn_export_file(*args)
                except MemoryError:
                    failed = True
                except core.Error as error:
                    failed, service_error = True, error
                finally:
                    _testcapi.remove_mem_hooks()
                if service_error is not None:
                    assert service_error.args[0] == "resource_error"
                    assert service_error.cause == "out_of_memory"
                assert not list(scratch_parent.iterdir()), "allocation failure left native scratch"
                assert core.txn_stats(tx) == before, "export allocation failure changed repository"
                if failed:
                    failures += 1
                    copied_result_failures += output_parent.stat().st_mtime_ns != timestamp
                    assert not path.exists(), "allocation failure left owned output"
                    assert core.txn_export_file(*args) == expected, "reader unusable after failure"
                else:
                    assert result == expected
                assert path.read_bytes() == vector(sorted([BASE, CHILD]), FRAMES)
                path.unlink()
            assert failures > 0, "empty allocation sweep"
            assert copied_result_failures > 0, "no result-copy failure after native export"
        finally:
            core.txn_abort(tx)
            core.repo_close(repo)
        print(f"txn_export_file: {failures} allocation failures, "
              f"{copied_result_failures} after native output; cleanup/reader/recovery passed")


def tracemalloc_sweep():
    """Measure host allocations only; native maps/cache are separate costs."""
    import tracemalloc
    with TemporaryDirectory(prefix="dml-m15-export-traced-") as directory:
        directory = Path(directory).resolve()
        repo = core.repo_open(directory / "repo", True, 32 << 20)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        core.txn_put_object(tx, core.REC_TREE, PACKED[0])
        tip = core.txn_put_object(tx, core.REC_COMMIT, PACKED[1])
        roots = []
        for position in range(4096):
            tip = core.txn_put_object(tx, core.REC_COMMIT,
                core.object_encode(core.REC_COMMIT, TREE, tip))
            if position >= 3840:
                roots.append(tip)
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        path = directory / "stream.dmll"
        inputs = ((BASE,), tuple(roots))
        samples = []
        tracemalloc.start()
        try:
            for roots in inputs:
                args = (tx, str(path), str(directory), roots, (), False)
                tracemalloc.reset_peak()
                before = tracemalloc.get_traced_memory()[0]
                result = core.txn_export_file(*args)
                peak = tracemalloc.get_traced_memory()[1] - before
                assert peak < 128 << 10, "host export allocations grew to stream-sized memory"
                samples.append((len(roots), result["record_count"], result["total_bytes"], peak))
                path.unlink()
            assert samples[1][2] > 2 * (128 << 10), "traced fixture too small"
        finally:
            tracemalloc.stop()
            core.txn_abort(tx)
            core.repo_close(repo)
        print(f"txn_export_file host-only traced (roots,records,stream_bytes,peak_bytes): {samples}")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
        tracemalloc_sweep()
    else:
        unittest.main()

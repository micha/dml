"""Native manifest binding parity, lifetimes and bounded host adapters."""
from hashlib import sha256
from io import BytesIO
from pathlib import Path
from tempfile import TemporaryDirectory
import gc
import os
import struct
import sys
import unittest
from unittest.mock import patch

from daggerml import core
from daggerml import _atomic_sync as batch
from daggerml._incremental_files import CanonicalManifest, capture, materialize
from daggerml._sync_files import Files, SyncError, encoded
from runpy import run_path
_vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
TREE, BASE, CHILD, PACKED, FRAMES, vector = (_vectors[name] for name in
    ("TREE", "BASE", "CHILD", "PACKED", "FRAMES", "vector"))


class NativeManifestTests(unittest.TestCase):
    def setUp(self):
        self.temp = TemporaryDirectory(prefix="dml-m16-binding-")
        self.directory = Path(self.temp.name).resolve()
        self.files = Files(self.directory / "data")
        self.repo = core.repo_open(self.directory / "repo", True, 32 << 20)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        for kind, packed in zip((5, 6, 6), PACKED):
            core.txn_put_object(tx, kind, packed)
        core.txn_ref_create(tx, b"child", CHILD)
        core.txn_tag_create(tx, b"base", BASE)
        core.txn_commit(tx)

    def tearDown(self):
        core.repo_close(self.repo)
        self.temp.cleanup()

    def capture(self, roots=(BASE, CHILD), *, per_root=True):
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            return core.manifest_capture(tx, self.files.directory, None, roots, (), False, per_root)
        finally:
            core.txn_abort(tx)

    def test_independent_union_and_per_root_bytes_inventory_and_copied_rows(self):
        result = self.capture()
        for info in (result["union"], *result["per_root"]):
            roots = list(info["roots"])
            expected_frames = FRAMES if CHILD in roots else FRAMES[:2]
            stream, manifest_bytes = vector(roots, expected_frames)
            path = self.files.path("manifests", info["manifest_sha256"].hex())
            self.assertEqual(path.read_bytes(), manifest_bytes)
            self.assertEqual(info["manifest_bytes"], len(manifest_bytes))
            handle = core.manifest_open(path, sha256(manifest_bytes).digest())
            try:
                self.assertEqual(core.manifest_info(handle), info)
                rows = []
                while (row := core.manifest_next(handle)) is not None:
                    rows.append(row)
                self.assertIsNone(core.manifest_next(handle))
                self.assertEqual(rows, [(kind, identifier, sha256(frame).digest(), len(frame))
                    for kind, identifier, frame in zip((5, 6, 6), (TREE, BASE, CHILD), expected_frames)])
                output = self.directory / (info["manifest_sha256"].hex() + ".dmll")
                core.manifest_assemble(handle, self.files.directory, output, None)
                self.assertEqual(output.read_bytes(), stream)
            finally:
                core.manifest_close(handle)
                core.manifest_close(handle)
            with self.assertRaises(RuntimeError):
                core.manifest_next(handle)
            manifest = CanonicalManifest(path)
            inventory = Files(self.directory / "inventory")
            materialize(None, inventory, manifest, 32 << 20, repo_handle=self.repo)
            copied = self.directory / (info["manifest_sha256"].hex() + ".inventory.dmll")
            manifest.assemble(inventory, copied)
            self.assertEqual(copied.read_bytes(), stream)
        self.assertEqual(self.capture(), result)
        core.repo_close(self.repo)
        self.repo = core.repo_open(self.directory / "repo", False, 32 << 20)
        self.assertEqual(result["union"]["record_count"], 3)
        self.assertEqual(rows[0][1], TREE)

    def test_batch_and_pointer_union_do_not_import_or_recapture_repository(self):
        updates = [{"kind": kind, "name": name, "op": "put", "expected": None, "target": root.hex()}
                   for kind, name, root in (("head", "child", CHILD), ("tag", "base", BASE))]
        with patch.object(core, "repo_apply_batch_file_receipt", side_effect=AssertionError("disposable import")), \
             patch.object(core, "repo_import_file", side_effect=AssertionError("disposable import")), \
             patch.object(core, "repo_open", side_effect=AssertionError("disposable repo")):
            selected = batch.capture_batch(None, updates, self.files, 32 << 20,
                                           repo_handle=self.repo, selections=True)
            info = core.manifest_union(tuple(self.files.path("manifests", pointer["manifest_sha256"])
                                            for pointer in selected["pointers"]),
                                       self.files.directory, self.directory / "selected-union", None)
            united = CanonicalManifest(self.files.path("manifests", info["manifest_sha256"].hex()))
        self.assertEqual(united.digest, selected["manifest_sha256"])
        reversed_paths = tuple(self.files.path("manifests", pointer["manifest_sha256"])
                               for pointer in reversed(selected["pointers"]))
        reordered = core.manifest_union(reversed_paths, self.files.directory,
                                         self.directory / "reordered-union", None)
        self.assertEqual(reordered["manifest_sha256"].hex(), united.digest)
        empty = self.capture(())
        self.assertEqual(empty["union"]["roots"], ())
        self.assertEqual(empty["union"]["record_count"], 0)
        self.assertEqual(empty["per_root"], ())

    def test_scalar_source_conflict_preserves_terminal_host_error_family(self):
        with self.assertRaises(SyncError) as moved:
            capture(None, BASE, self.files, 32 << 20, ref="child", repo_handle=self.repo)
        self.assertEqual(moved.exception.status, "invalid_state")
        updates = [{"kind": "head", "name": "child", "op": "put",
                    "expected": None, "target": BASE.hex()}]
        with self.assertRaises(core.Error) as batch_moved:
            batch.capture_batch(None, updates, self.files, 32 << 20,
                                repo_handle=self.repo, selections=True)
        self.assertEqual(batch_moved.exception.args[0], "invalid_state")
        self.assertEqual(batch_moved.exception.cause, "invalid_state")
        self.assertFalse(any(self.files.directory.rglob("*")))

    def test_root_array_limit_and_missing_inventory_are_bounded_hints(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        roots = []
        tip = BASE
        for _ in range(256):
            tip = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, TREE, tip))
            roots.append(tip)
        core.txn_commit(tx)
        result = self.capture(tuple(roots))
        self.assertEqual(len(result["union"]["roots"]), 256)
        self.assertEqual(len(result["per_root"]), 256)
        self.assertEqual([info["roots"][0] for info in result["per_root"]], sorted(roots))
        # A receiver with no matching records may report no availability. It
        # never imports the source and does not claim a thin complete closure.
        receiver = core.repo_open(self.directory / "empty-repo", True, 32 << 20)
        try:
            manifest = CanonicalManifest(self.files.path("manifests", result["union"]["manifest_sha256"].hex()))
            hints = Files(self.directory / "empty-hints")
            materialize(None, hints, manifest, 32 << 20, repo_handle=receiver)
            self.assertFalse(any(hints.directory.rglob("*")))
        finally:
            core.repo_close(receiver)

    def test_every_kind_large_record_and_digest_valid_wrong_identity(self):
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        datum = core.txn_put_datum(tx, core.datum_encode(core.DATUM_BYTES, b"payload" * 11000))
        node = core.txn_put_object(tx, core.REC_NODE, core.object_encode(core.REC_NODE, datum))
        dag = core.txn_put_object(tx, core.REC_DAG, core.object_encode(core.REC_DAG, node))
        tree = core.txn_put_object(tx, core.REC_TREE, core.object_encode(core.REC_TREE, b"all", dag))
        root = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, tree))
        core.txn_commit(tx)
        info = self.capture((root,))["union"]
        manifest = CanonicalManifest(self.files.path("manifests", info["manifest_sha256"].hex()))
        rows = list(manifest.records())
        self.assertEqual([row[0] for row in rows], [2, 3, 4, 5, 6])
        self.assertGreater(rows[0][3], 64 << 10)
        for kind, identifier, digest, size in rows:
            path = self.files.path("pieces", digest)
            core.manifest_check_piece(path, kind, identifier, bytes.fromhex(digest), size)
            with self.assertRaises(core.Error):
                core.manifest_check_piece(path, kind, bytes(16), bytes.fromhex(digest), size)
            with self.assertRaises(core.Error):
                core.manifest_check_piece(path, 2 if kind == 6 else kind + 1,
                                          identifier, bytes.fromhex(digest), size)
            altered = manifest.path.read_bytes().replace(identifier.hex().encode(), b"0" * 32)
            wrong = self.directory / f"wrong-{kind}"
            wrong.write_bytes(altered)
            handle = core.manifest_open(wrong)
            output = self.directory / f"wrong-{kind}.dmll"
            try:
                with self.assertRaises(core.Error):
                    core.manifest_assemble(handle, self.files.directory, output, None)
                self.assertFalse(output.exists())
            finally:
                core.manifest_close(handle)

    def test_independently_framed_invalid_closures_and_owned_outputs(self):
        broken = [([CHILD], FRAMES[1:]), ([CHILD], [FRAMES[1], FRAMES[0], FRAMES[2]]),
                  ([CHILD], [FRAMES[0], *FRAMES]), ([BASE], FRAMES), ([TREE], FRAMES[:1]),
                  ([bytes(16)], FRAMES), (sorted([BASE, bytes(16)]), FRAMES)]
        for index, (roots, frames) in enumerate(broken):
            stream_bytes, manifest_bytes = vector(roots, frames)
            source = self.directory / f"bad-stream-{index}"
            source.write_bytes(stream_bytes)
            output = self.directory / f"bad-manifest-{index}"
            with self.assertRaises(core.Error) as rejected:
                core.manifest_split(source, self.files.directory, output, None)
            self.assertEqual(rejected.exception.args[0], "integrity_error")
            self.assertEqual(rejected.exception.cause, "invalid_payload")
            self.assertFalse(output.exists())
            source.write_bytes(manifest_bytes)
            handle = core.manifest_open(source)
            try:
                with self.assertRaises(core.Error):
                    core.manifest_assemble(handle, self.files.directory, output, None)
                self.assertFalse(output.exists())
            finally:
                core.manifest_close(handle)
        self.assertFalse(list(self.directory.glob(".dml-manifest-*")))

    def test_published_closure_damage_keeps_integrity_context(self):
        for frame in FRAMES[:2]:
            self.files.put("pieces", sha256(frame).hexdigest(), len(frame), BytesIO(frame))
        # Honest stream/manifest hashes, but no listed CHILD commit in its frames.
        stream, raw = vector([CHILD], FRAMES[:2])
        source = self.directory / "published-damage"
        source.write_bytes(raw)
        manifest = CanonicalManifest(source)
        output = self.directory / "published-damage.dmll"
        with self.assertRaises(SyncError) as candidate:
            manifest.assemble(self.files, output)
        self.assertEqual(candidate.exception.status, "invalid_payload")
        self.assertFalse(output.exists())
        # Published closure context is now native GC authority, not a Python
        # exception-rewriting helper. Keep this same independent damaged vector.
        encode_pack = run_path(str(Path(__file__).with_name("pack_vectors.py")))["encode"]
        body = encode_pack([(int.from_bytes(frame[:2], "little"), frame[8:24], frame)
                            for frame in FRAMES[:2]], compressed=True)
        offset, = struct.unpack_from("<Q", body, len(body)-24)
        digest = sha256(body).hexdigest()
        metadata = encoded(dict(profile="dml-cas-packed-v1", version=1,
            heads={"live": CHILD.hex()}, tags={}, receipts={}, packs={digest: dict(
                size=len(body), index_offset=offset, index_sha256=sha256(body[offset:]).hexdigest(), records=2)}))
        objects = {"packs/" + digest: body}
        inventory = sorted([dict(key=key, size=len(data)) for key, data in objects.items()] +
                           [dict(key="metadata.json", size=len(metadata))], key=lambda row: row["key"])
        page = encoded(dict(objects=inventory, continuation=None))
        snapshot = core.cas_snapshot_open(metadata, b'"published"',
                                          encoded(dict(backend="plugin", label="manifest-damage")))
        try:
            plan = core.cas_gc_open(snapshot, False, self.directory, 32 << 20)
        finally:
            core.cas_snapshot_close(snapshot)
        def fetch(digest, size, ranged, start, end, destination):
            data = objects["packs/" + digest]
            Path(destination).write_bytes(data[start:end+1] if ranged else data)
        try:
            with self.assertRaises(core.Error) as published:
                core.cas_gc_inspect(plan, lambda *args: page, fetch,
                                    lambda packs: tuple(True for _ in packs), lambda: (metadata, b'"published"'))
            self.assertEqual(published.exception.args[0], "integrity_error")
            self.assertEqual(published.exception.cause, "integrity_error")
        finally:
            core.cas_gc_close(plan)
        self.assertFalse(output.exists())
        self.assertFalse(list(self.directory.glob(".dml-cas-*")))

    def test_missing_manifest_and_piece_have_distinct_statuses(self):
        with self.assertRaises(core.Error) as absent:
            core.manifest_open(self.directory / "absent-manifest")
        self.assertEqual(absent.exception.args[0], "not_found")
        self.assertEqual(absent.exception.cause, "not_found")
        info = self.capture((BASE,))["union"]
        path = self.files.path("manifests", info["manifest_sha256"].hex())
        manifest = CanonicalManifest(path)
        digest, _ = next(manifest.rows())
        self.files.path("pieces", digest).unlink()
        handle = core.manifest_open(path)
        output = self.directory / "missing-piece.dmll"
        try:
            with self.assertRaises(core.Error) as damaged:
                core.manifest_assemble(handle, self.files.directory, output, None)
            self.assertEqual(damaged.exception.args[0], "integrity_error")
            self.assertEqual(damaged.exception.cause, "integrity_error")
            self.assertFalse(output.exists())
        finally:
            core.manifest_close(handle)

    def test_advertised_resource_bounds_and_current_incoming_cleanup_grammar(self):
        _, raw = vector([BASE], FRAMES[:2])
        for invalid in (raw.replace(b"DMLM 1 1 2", b"DMLM 1 257 2", 1),
                        raw.replace(b"DMLM 1 1 2", b"DMLM 1 1 16777217", 1),
                        raw.replace(b" 152 ", b" 1099511627777 ", 1),
                        raw.replace(b" 48\n", b" 16777241\n", 1),
                        b"DMLM 1 " + b"1" * 250 + b"\n"):
            self.assertNotEqual(invalid, raw, "negative vector replacement was a no-op")
            with self.subTest(invalid=invalid[:90]), self.assertRaises(core.Error):
                core.manifest_validate_reader(BytesIO(invalid))
        from daggerml import _staging_admin as admin
        sidecar = self.directory / "repo" / admin.SIDECAR
        pieces = sidecar / "pieces"
        pieces.mkdir(parents=True)
        for name in (".incoming-abcdefgh", ".incoming-Abcd12", ".incoming-123-456-789"):
            path = pieces / name
            path.write_bytes(b"partial")
            report = admin.inspect(self.directory / "repo")
            self.assertTrue(report["cleanup_allowed"], report)
            self.assertEqual(report["temporary"]["files"], 1)
            admin.cleanup(self.directory / "repo", report["token"], True)
            self.assertFalse(path.exists())
            pieces.mkdir(parents=True, exist_ok=True)
        path = pieces / ".incoming-foreign-shape"
        path.write_bytes(b"unrelated")
        report = admin.inspect(self.directory / "repo")
        self.assertFalse(report["cleanup_allowed"])
        self.assertEqual(path.read_bytes(), b"unrelated")

    def test_reader_short_blocks_exceptions_and_strict_shapes(self):
        _, manifest = vector([BASE], FRAMES[:2])
        class Reader:
            def __init__(self): self.source = BytesIO(manifest)
            def read(self, size):
                if not 0 < size <= 64 << 10: raise AssertionError("unbounded native read")
                return self.source.read(min(size, 7))
        info = core.manifest_validate_reader(Reader())
        self.assertEqual(info["manifest_sha256"], sha256(manifest).digest())
        class Broken:
            def read(self, size): raise OSError("injected reader")
        with self.assertRaisesRegex(OSError, "injected reader"):
            core.manifest_validate_reader(Broken())
        class Oversized:
            def read(self, size): return b"x" * (size + 1)
        with self.assertRaises(TypeError): core.manifest_validate_reader(Oversized())
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            for roots, selections, reachable, per_root in (([BASE], (), False, False),
                    ((BASE,), [], False, False), ((BASE,), (), 1, False),
                    ((BASE,), (), False, 1), ((BASE,), ((True, b"base", None),), False, False)):
                with self.assertRaises((TypeError, ValueError)):
                    core.manifest_capture(tx, self.files.directory, None, roots, selections, reachable, per_root)
            with self.assertRaises(core.Error):
                core.manifest_capture(tx, self.files.directory, None, (BASE,) * 257, (), False, False)
        finally:
            core.txn_abort(tx)
        with self.assertRaises(RuntimeError):
            core.manifest_capture(tx, self.files.directory, None, (BASE,), (), False, False)
        with self.assertRaises(ValueError): core.manifest_open("bad\0path")
        with self.assertRaises(TypeError): core.manifest_union([], self.files.directory, "unused", None)

    def test_pathlike_revalidation_and_owned_failure_cleanup(self):
        info = self.capture()["union"]
        source = self.files.path("manifests", info["manifest_sha256"].hex())
        handle = core.manifest_open(source)
        output = self.directory / "out.dmll"
        class ClosePath:
            def __fspath__(self):
                core.manifest_close(handle)
                return str(output)
        with self.assertRaises(RuntimeError): core.manifest_assemble(handle, self.files.directory, ClosePath(), None)
        self.assertFalse(output.exists())
        tx = core.txn_begin(self.repo, core.TXN_READ)
        class AbortPath:
            def __fspath__(self):
                core.txn_abort(tx)
                return str(self.directory / "unused")
        # Capture closure sees an already invalid transaction after conversion.
        abort_path = AbortPath()
        abort_path.directory = self.directory
        with self.assertRaises(RuntimeError):
            core.manifest_capture(tx, abort_path, None, (BASE,), (), False, False)
        handle = core.manifest_open(source)
        try:
            output.write_bytes(b"unrelated")
            with self.assertRaises(core.Error): core.manifest_assemble(handle, self.files.directory, output, None)
            self.assertEqual(output.read_bytes(), b"unrelated")
        finally:
            core.manifest_close(handle)


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory(prefix="dml-m16-alloc-") as temporary:
        directory = Path(temporary).resolve(strict=True)
        repo = core.repo_open(directory / "repo", True, 32 << 20)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        for kind, packed in zip((5, 6, 6), PACKED): core.txn_put_object(tx, kind, packed)
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        data = directory / "data"
        captured = core.manifest_capture(tx, data, None, (BASE, CHILD), (), False, True)
        info = captured["union"]
        source = data / "manifests" / info["manifest_sha256"].hex()
        stream = directory / "stream.dmll"
        stream.write_bytes(vector(sorted([BASE, CHILD]), FRAMES)[0])
        failures = {}
        before = core.txn_stats(tx)
        try:
            for operation in ("open", "info", "next", "capture", "split", "union", "reader", "assemble", "inventory"):
                count = 0
                for position in range(96):
                    handle = core.manifest_open(source)
                    output = directory / "out"
                    # Frozen arguments avoid unrelated Python allocations under hooks.
                    calls = {
                        "open": (core.manifest_open, (str(source),)),
                        "info": (core.manifest_info, (handle,)),
                        "next": (core.manifest_next, (handle,)),
                        "capture": (core.manifest_capture, (tx, str(data), None, (BASE, CHILD), (), False, True)),
                        "split": (core.manifest_split, (str(stream), str(data), str(output), None)),
                        "union": (core.manifest_union, ((str(source),), str(data), str(output), None)),
                        "reader": (core.manifest_validate_reader, (BytesIO(source.read_bytes()),)),
                        "assemble": (core.manifest_assemble, (handle, str(data), str(output), None)),
                        "inventory": (core.manifest_inventory, (tx, handle, str(directory / "inventory"), None)),
                    }
                    call, args = calls[operation]
                    failed = False
                    result = None
                    _testcapi.set_nomemory(position, position + 1)
                    try:
                        result = call(*args)
                    except MemoryError:
                        failed = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    if failed:
                        count += 1
                        if operation in ("split", "union", "assemble"):
                            assert not output.exists(), "binding failure stranded fresh output"
                        if operation == "next":
                            assert core.manifest_next(handle)[1] == TREE, "allocation failure skipped iterator row"
                    if operation == "open" and result is not None: core.manifest_close(result)
                    core.manifest_close(handle)
                    output.unlink(missing_ok=True)
                    del calls, result
                    gc.collect()
                    assert core.txn_stats(tx) == before
                failures[operation] = count
            assert all(failures[name] > 0 for name in ("open", "info", "next", "capture", "split", "union", "reader"))
            assert not list(directory.glob(".dml-manifest-*"))
        finally:
            core.txn_abort(tx)
            core.repo_close(repo)
        print("manifest allocation sweep failures:", failures)


def memory_sweep():
    import tracemalloc
    with TemporaryDirectory(prefix="dml-m16-memory-") as temporary:
        directory = Path(temporary).resolve(strict=True)
        repo = core.repo_open(directory / "repo", True, 32 << 20)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        core.txn_put_object(tx, core.REC_TREE, PACKED[0])
        tip = core.txn_put_object(tx, core.REC_COMMIT, PACKED[1])
        for _ in range(4096):
            tip = core.txn_put_object(tx, core.REC_COMMIT, core.object_encode(core.REC_COMMIT, TREE, tip))
        core.txn_commit(tx)
        samples = []
        tracemalloc.start()
        try:
            tx = core.txn_begin(repo, core.TXN_READ)
            for root in (BASE, tip):
                tracemalloc.reset_peak()
                before = tracemalloc.get_traced_memory()[0]
                info = core.manifest_capture(tx, directory / "data", None, (root,), (), False, False)["union"]
                capture_peak = tracemalloc.get_traced_memory()[1] - before
                assert capture_peak < 2 << 20, "host capture memory exceeded fixed result bound"
                path = directory / "data" / "manifests" / info["manifest_sha256"].hex()
                tracemalloc.reset_peak()
                before = tracemalloc.get_traced_memory()[0]
                manifest = CanonicalManifest(path)
                count = sum(1 for _ in manifest.records())
                rows_peak = tracemalloc.get_traced_memory()[1] - before
                assert rows_peak < 128 << 10, "host traversal grew to manifest-sized memory"
                assert count == info["record_count"]
                samples.append((count, info["manifest_bytes"], capture_peak, rows_peak))
            assert samples[-1][1] > 256 << 10
        finally:
            tracemalloc.stop()
            core.txn_abort(tx)
            core.repo_close(repo)
        print("manifest host-only memory (records,manifest_bytes,capture_peak,rows_peak):", samples)


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

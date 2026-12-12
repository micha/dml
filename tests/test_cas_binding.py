"""Independent CAS metadata-v1 vectors and the bounded callback binding."""
import copy
import gc
import hashlib
import json
import os
from pathlib import Path
from runpy import run_path
import sys
from tempfile import TemporaryDirectory
import tracemalloc
import unittest

from daggerml import core

TARGET = {"backend": "plugin", "label": "x"}
HASH = "01" * 32
ID = "01" * 16


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def pointer(kind="head", root=ID, manifest=HASH, stream=HASH):
    return dict(ref_kind=kind, root=root, manifest_sha256=manifest, stream_sha256=stream)


def metadata():
    return dict(profile="dml-cas-typed-refs-v1", inventory_scope="typed-sha256", version=1,
                heads={}, tags={}, receipts={})


def receipt(root=ID, manifest=HASH, stream=HASH):
    return dict(created_at=(1 << 64) - 1, intent=dict(
        profile="dml-sync-operation-v1", version=1, action="push", target=TARGET,
        operation_id="op", updates=[dict(kind="head", name="main", op="put", expected=None, target=root)],
        roots=[root], pointers=[pointer(root=root, manifest=manifest, stream=stream)],
        manifest_sha256=manifest, stream_sha256=stream, local=None))


class CasBindingTests(unittest.TestCase):
    def open(self, value=None):
        return core.cas_snapshot_open(None if value is None else encoded(value),
                                      None if value is None else b'"original"', encoded(TARGET))

    def test_empty_and_copied_metadata_etag_target_and_typed_receipt_roots(self):
        handle = self.open()
        info = core.cas_snapshot_info(handle)
        core.cas_snapshot_close(handle)
        core.cas_snapshot_close(handle)
        self.assertEqual(info, dict(metadata=encoded(metadata()), etag=None,
                                   target=encoded(TARGET), pointers=()))
        with self.assertRaises(RuntimeError): core.cas_snapshot_info(handle)
        value = metadata()
        value["heads"]["main"] = pointer()
        value["tags"]["release"] = pointer("tag")
        value["receipts"]["op"] = receipt()
        value["receipt_ttl_seconds"] = (1 << 64) - 1
        handle = self.open(value)
        info = core.cas_snapshot_info(handle)
        core.cas_snapshot_close(handle)
        self.assertEqual(info["metadata"], encoded(value))
        self.assertEqual(info["etag"], b'"original"')
        self.assertEqual(info["pointers"], (pointer(), pointer("tag")))
        value["heads"].clear(); value["tags"].clear()
        handle = self.open(value)
        try: self.assertEqual(core.cas_snapshot_info(handle)["pointers"], (pointer(),))
        finally: core.cas_snapshot_close(handle)

    def test_version_unknown_damaged_pointer_foreign_bad_receipt_and_local_reject(self):
        cases = []
        value = metadata(); value["version"] = 2; cases.append(value)
        value = metadata(); value["unknown"] = None; cases.append(value)
        for change in (lambda p: p.pop("ref_kind"), lambda p: p.update(ref_kind="tag"),
                       lambda p: p.update(root="0" * 31), lambda p: p.update(manifest_sha256="x" * 64),
                       lambda p: p.update(extra=None)):
            value = metadata(); value["heads"]["main"] = pointer(); change(value["heads"]["main"]); cases.append(value)
        for change in (lambda r: r["intent"]["target"].update(label="foreign"),
                       lambda r: r["intent"].update(operation_id="other"),
                       lambda r: r.update(created_at=-1), lambda r: r.update(created_at=True),
                       lambda r: r["intent"].update(local={}),
                       lambda r: r["intent"]["pointers"].clear()):
            value = metadata(); value["receipts"]["op"] = copy.deepcopy(receipt()); change(value["receipts"]["op"]); cases.append(value)
        for value in cases:
            with self.subTest(value=value), self.assertRaises(core.Error): self.open(value)
        for raw in (b"{}", b" " + encoded(metadata()), b'{"version":1,"version":1}', b"null"):
            with self.assertRaises(core.Error): core.cas_snapshot_open(raw, b'"x"', encoded(TARGET))

    def test_cross_pointer_conflict_is_readable_but_rejected_before_plan_io(self):
        value = metadata()
        value["heads"]["main"] = pointer()
        value["heads"]["other"] = pointer(root="02" * 16)
        handle = self.open(value)
        try:
            before = core.cas_snapshot_info(handle)
            self.assertEqual(len(before["pointers"]), 2)
            def forbidden(*args): raise AssertionError("conflicting plan performed callback IO")
            with TemporaryDirectory(prefix="dml-m25-conflict-") as directory:
                with self.assertRaises(core.Error) as caught:
                    core.cas_snapshot_validate(handle, forbidden, forbidden, directory, 8 << 20)
                self.assertEqual(caught.exception.args[0], "integrity_error")
                self.assertEqual(list(Path(directory).iterdir()), [])
            self.assertEqual(core.cas_snapshot_info(handle), before)
        finally: core.cas_snapshot_close(handle)

    def test_unicode_target_receipt_canonical_ascii_roundtrip(self):
        target = dict(backend="plugin", label="é🚀")
        value = metadata(); value["receipts"]["op"] = copy.deepcopy(receipt())
        value["receipts"]["op"]["intent"]["target"] = target
        handle = core.cas_snapshot_open(encoded(value), b'"x"', encoded(target))
        try:
            info = core.cas_snapshot_info(handle)
            self.assertEqual(info["metadata"], encoded(value))
            self.assertEqual(info["target"], encoded(target))
        finally: core.cas_snapshot_close(handle)

    def test_limits_etag_and_binding_arguments(self):
        self.assertEqual(core.CAS_METADATA_MAX_SIZE, 1 << 20)
        with self.assertRaises(core.Error) as caught:
            core.cas_snapshot_open(b" " * ((1 << 20) + 1), b'"x"', encoded(TARGET))
        self.assertEqual(caught.exception.args[0], "invalid_bounds")
        value = metadata()
        for i in range(257):
            value["heads"][f"n{i}"] = pointer(root=i.to_bytes(16, "big").hex(), manifest=i.to_bytes(32, "big").hex())
        with self.assertRaises(core.Error) as caught: self.open(value)
        self.assertEqual(caught.exception.args[0], "invalid_bounds")
        value["heads"].pop("n256")
        handle = self.open(value)
        try: self.assertEqual(len(core.cas_snapshot_info(handle)["pointers"]), 256)
        finally: core.cas_snapshot_close(handle)
        for etag in (None, b"x", b'"a b"', b'"a\\b"\n', b'"' + b"x"*255 + b'"'):
            with self.assertRaises(core.Error): core.cas_snapshot_open(encoded(metadata()), etag, encoded(TARGET))
        with self.assertRaises(core.Error): core.cas_snapshot_open(None, b'"x"', encoded(TARGET))
        with self.assertRaises(TypeError): core.cas_snapshot_open("{}", None, encoded(TARGET))
        handle = self.open()
        try:
            with self.assertRaises(TypeError): core.cas_snapshot_validate(handle, None, None, None, 8 << 20)
            with self.assertRaises(TypeError): core.cas_snapshot_validate(handle, lambda *a: None, None, None, True)
            with self.assertRaises(ValueError): core.cas_snapshot_validate(handle, lambda *a: None, None, "bad\0path", 8 << 20)
        finally: core.cas_snapshot_close(handle)

    def test_callback_all_parent_closure_failure_cleanup_reentrancy_and_cache_probe(self):
        vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
        root, frames, vector = vectors["CHILD"], vectors["FRAMES"], vectors["vector"]
        stream, manifest = vector([root], frames)
        manifest_digest, stream_digest = hashlib.sha256(manifest).hexdigest(), hashlib.sha256(stream).hexdigest()
        objects = {("manifests", manifest_digest): manifest}
        objects.update({("pieces", hashlib.sha256(frame).hexdigest()): frame for frame in frames})
        value = metadata(); value["receipts"]["op"] = receipt(root.hex(), manifest_digest, stream_digest)
        handle = self.open(value)
        with TemporaryDirectory(prefix="dml-m25-python-") as directory:
            parent = Path(directory)
            probes, fetches = [], []
            active = [handle]
            def fetch(kind, digest, size, destination):
                with self.assertRaises(RuntimeError): core.cas_snapshot_close(active[0])
                with self.assertRaises(RuntimeError): core.cas_snapshot_info(active[0])
                self.assertEqual(size == 0, kind == "manifests")
                Path(destination).write_bytes(objects[kind, digest])
                fetches.append((kind, digest))
            def probe(kind, rows):
                self.assertLessEqual(len(rows), 256)
                for digest, size in rows:
                    self.assertEqual(size, len(objects[kind, digest]))
                    probes.append((kind, digest))
            try:
                core.cas_snapshot_validate(handle, fetch, probe, parent, 8 << 20)
                self.assertEqual(set(fetches), set(objects)); self.assertEqual(len(fetches), len(objects))
                self.assertEqual(set(probes), set(objects)); self.assertEqual(len(probes), len(objects))
                self.assertEqual(list(parent.iterdir()), [])
                class TransportFailure(Exception): pass
                def failed(*args):
                    if len(args) == 4: Path(args[-1]).write_bytes(b"partial")
                    raise TransportFailure("native callback")
                for callback, availability in ((failed, probe), (fetch, failed)):
                    with self.assertRaises(TransportFailure): core.cas_snapshot_validate(handle, callback, availability, parent, 8 << 20)
                    self.assertEqual(list(parent.iterdir()), [])
                def invalid_return(*args): return False
                with self.assertRaises(TypeError): core.cas_snapshot_validate(handle, invalid_return, None, parent, 8 << 20)
                self.assertEqual(list(parent.iterdir()), [])
                # Honest hashes but an incomplete all-parent closure cannot pass.
                bad_stream, bad_manifest = vector([root], frames[::2])
                bad_digest = hashlib.sha256(bad_manifest).hexdigest()
                objects["manifests", bad_digest] = bad_manifest
                damaged = metadata(); damaged["heads"]["bad"] = pointer(root=root.hex(), manifest=bad_digest,
                    stream=hashlib.sha256(bad_stream).hexdigest())
                bad = self.open(damaged)
                active[0] = bad
                try:
                    with self.assertRaises(core.Error) as caught: core.cas_snapshot_validate(bad, fetch, probe, parent, 8 << 20)
                    self.assertEqual(caught.exception.args[0], "integrity_error")
                    self.assertEqual(list(parent.iterdir()), [])
                finally: core.cas_snapshot_close(bad)
            finally: core.cas_snapshot_close(handle)


def allocation_sweep():
    import _testcapi
    raw, target = encoded(metadata()), encoded(TARGET)
    def open_info():
        handle = core.cas_snapshot_open(raw, b'"original"', target)
        try: return core.cas_snapshot_info(handle)
        finally: core.cas_snapshot_close(handle)
    vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
    root, frames = vectors["BASE"], vectors["FRAMES"][:2]
    stream, manifest = vectors["vector"]([root], frames)
    digest = hashlib.sha256(manifest).hexdigest()
    objects = {("manifests", digest): manifest}
    objects.update({("pieces", hashlib.sha256(frame).hexdigest()): frame for frame in frames})
    value = metadata()
    value["heads"]["main"] = pointer(root=root.hex(), manifest=digest, stream=hashlib.sha256(stream).hexdigest())
    handle = core.cas_snapshot_open(encoded(value), b'"x"', target)
    def fetch(kind, digest, size, destination):
        descriptor = os.open(destination, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try: os.write(descriptor, objects[kind, digest])
        finally: os.close(descriptor)
    def probe(kind, rows): return None
    try:
        calls = [(open_info, ()), (core.cas_snapshot_info, (handle,)),
                 (core.cas_snapshot_validate, (handle, fetch, probe, None, 8 << 20))]
        for function, args in calls:
            expected = function(*args)
            failures = 0
            for position in range(128):
                try:
                    _testcapi.set_nomemory(position, position + 1)
                    try: actual = function(*args)
                    finally: _testcapi.remove_mem_hooks()
                except MemoryError:
                    failures += 1
                else:
                    if actual != expected: raise AssertionError((function, position, actual))
            if failures == 0: raise AssertionError("allocation sweep did not inject failures")
    finally: core.cas_snapshot_close(handle)
    print("CAS binding allocation sweep passed")


def memory_sweep():
    vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
    root, frames = vectors["BASE"], vectors["FRAMES"][:2]
    stream, manifest = vectors["vector"]([root], frames)
    digest = hashlib.sha256(manifest).hexdigest()
    objects = {("manifests", digest): manifest}
    objects.update({("pieces", hashlib.sha256(frame).hexdigest()): frame for frame in frames})
    value = metadata()
    value["heads"]["main"] = pointer(root=root.hex(), manifest=digest, stream=hashlib.sha256(stream).hexdigest())
    target, raw = encoded(TARGET), encoded(value)
    def fetch(kind, digest, size, destination):
        descriptor = os.open(destination, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try: os.write(descriptor, objects[kind, digest])
        finally: os.close(descriptor)
    def probe(kind, rows): return None
    def cycle():
        handle = core.cas_snapshot_open(raw, b'"x"', target)
        try:
            core.cas_snapshot_info(handle)
            core.cas_snapshot_validate(handle, fetch, probe, None, 8 << 20)
        finally: core.cas_snapshot_close(handle)
    for _ in range(16): cycle()
    gc.collect(); tracemalloc.start(); baseline = tracemalloc.get_traced_memory()[0]
    for _ in range(256): cycle()
    gc.collect(); retained, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
    if retained - baseline > 64 << 10: raise AssertionError((baseline, retained, peak))
    print("CAS binding memory sweep passed", retained - baseline, "retained bytes")


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-sweep"]: allocation_sweep()
    elif sys.argv[1:] == ["--memory-sweep"]: memory_sweep()
    else: unittest.main()

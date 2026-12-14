"""Independent GC token vectors and native callback/lifetime observations."""
from contextlib import contextmanager
import copy
import gc
import hashlib
import json
import os
from pathlib import Path
from runpy import run_path
import sys
from tempfile import TemporaryDirectory
import threading
import tracemalloc
import unittest
from unittest.mock import patch

from daggerml import core
from daggerml._sync_files import SyncError


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


class Fixture:
    def __init__(self, parent, live=True):
        self.parent = os.fsencode(parent)
        self.target = encoded({"backend": "plugin", "label": "gc"})
        self.etag = b'"original"'
        self.state = dict(profile="dml-cas-packed-v1", packs={},
                          version=1, heads={}, tags={}, receipts={})
        self.objects = {}
        if live:
            graph = run_path(str(Path(__file__).with_name("test_cas_binding.py")))["graph"]
            with TemporaryDirectory(prefix="gc-vector-") as temporary:
                repo, root, pack, body, state = graph(Path(temporary))
                core.repo_close(repo)
            self.state["packs"] = state["packs"]
            self.state["heads"]["main"] = root.hex()
            self.state["receipts"]["pin"] = dict(created_at=0, intent=dict(
                profile="dml-sync-operation-v1", version=1, action="push",
                target=json.loads(self.target), operation_id="pin", roots=[root.hex()],
                updates=[dict(kind="head", name="old", op="put", expected=None, target=root.hex())],
                pointers=[], manifest_sha256=None, stream_sha256=None, local=None))
            self.objects["packs/" + pack["sha256"]] = body
        self.garbage = []
        for suffix in ("first", "second"):
            data = ("unpublished " + suffix).encode()
            key = "packs/" + hashlib.sha256(data).hexdigest()
            self.objects[key] = data
            self.garbage.append(key)
        self.deleted = []
        self.cas_calls = []
        self.refresh()

    def refresh(self):
        self.raw = encoded(self.state)
        self.inventory = sorted([dict(key=key, size=len(value)) for key, value in self.objects.items()] +
                                [dict(key="metadata.json", size=len(self.raw))], key=lambda row: row["key"].encode())
        self.page = encoded(dict(objects=self.inventory, continuation=None))

    def open(self, *, deep=False):
        snapshot = core.cas_snapshot_open(self.raw, self.etag, self.target)
        try:
            return core.cas_gc_open(snapshot, deep, self.parent, 8 << 20)
        finally:
            core.cas_snapshot_close(snapshot)

    def listing(self, cursor, limit):
        assert cursor is None and limit == 128
        return self.page

    def read(self):
        return self.raw, self.etag

    def fetch(self, digest, size, ranged, start, end, path):
        data = self.objects["packs/" + digest]
        if ranged:
            data = data[start:end+1]
        descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try:
            os.write(descriptor, data)
        finally:
            os.close(descriptor)

    def available(self, packs):
        result = []
        for pack in packs:
            data = self.objects.get("packs/" + pack["sha256"])
            if data is not None and (len(data) != pack["size"] or hashlib.sha256(data).hexdigest() != pack["sha256"]):
                raise SyncError("integrity_error", "HEAD size/checksum mismatch")
            result.append(data is not None)
        return tuple(result)

    def remove(self, key):
        self.deleted.append(key)
        del self.objects[key]

    def cas(self, etag, raw):
        assert etag == self.etag
        self.cas_calls.append((etag, raw))
        self.raw, self.state, self.etag = raw, json.loads(raw), b'"projected"'
        self.refresh()
        return True

    def token(self, *, deep=False):
        value = hashlib.sha256(encoded(dict(profile="dml-cas-gc-v1", target=json.loads(self.target),
                                           metadata_etag=self.etag.decode(), metadata=self.state, deep=deep)))
        for row in self.inventory:
            value.update(encoded(row) + b"\n")
        return value.hexdigest()

    def inspect(self, plan, listing=None, fetch=None, read=None):
        return json.loads(core.cas_gc_inspect(plan, listing or self.listing, fetch or self.fetch,
                                             self.available, read or self.read))

    def collect(self, plan, token, now=0, remove=None, quiescent=True):
        return json.loads(core.cas_gc_collect(plan, token.encode(), quiescent, now,
                         self.listing, self.fetch, self.available, self.read, lambda: None, self.cas,
                         remove or self.remove))


class CasGcBindingTests(unittest.TestCase):
    def test_exact_independent_token_catalog_retention_and_sweep(self):
        with TemporaryDirectory(prefix="m28-binding-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent)
            plan = fixture.open()
            try:
                report = fixture.inspect(plan)
                self.assertEqual(report["token"], fixture.token())
                self.assertEqual((report["heads"], report["tags"], report["receipts"]), (1, 0, 1))
                self.assertFalse(report["deep"])
                self.assertEqual(report["target"], json.loads(fixture.target))
                self.assertEqual(report["unreachable"], dict(count=2, bytes=sum(len(fixture.objects[k]) for k in fixture.garbage)))
                self.assertEqual(json.loads(core.cas_gc_report(plan)), report)
                result = fixture.collect(plan, report["token"])
                self.assertEqual(fixture.deleted, sorted(fixture.garbage))
                self.assertEqual(result["removed"], 2)
                self.assertEqual([core.cas_gc_removed_key(plan, i).decode() for i in range(2)], fixture.deleted)
                core.cas_gc_finish(plan, True)
                info = core.cas_gc_info(plan)
                self.assertTrue(info["closed"] and info["terminal"] and info["attempted"])
                self.assertFalse(info["unknown"])
                with self.assertRaises(core.Error): fixture.collect(plan, report["token"])
            finally:
                core.cas_gc_close(plan)
                core.cas_gc_close(plan)
            self.assertEqual(list(Path(parent).iterdir()), [])
            self.assertEqual(report["profile"], "dml-cas-gc-v1")

    def test_default_verified_tail_does_not_certify_remote_body_and_depth_token(self):
        with TemporaryDirectory(prefix="packed-depth-") as parent:
            fixture = Fixture(Path(parent).resolve())
            default = fixture.open()
            report = fixture.inspect(default)
            core.cas_gc_close(default)
            deep = fixture.open(deep=True)
            try:
                audited = fixture.inspect(deep)
                self.assertTrue(audited["deep"])
                self.assertEqual(audited["token"], fixture.token(deep=True))
                self.assertNotEqual(report["token"], audited["token"])
                with self.assertRaises(core.Error): fixture.collect(deep, report["token"])
                self.assertEqual(fixture.deleted, [])
            finally: core.cas_gc_close(deep)
            key = next(key for key in fixture.objects if key not in fixture.garbage)
            damaged = bytearray(fixture.objects[key]); damaged[12] ^= 1
            fixture.objects[key] = bytes(damaged)
            # Exact HEAD assertions cannot certify actual body bytes. An
            # independent deep GET must still catch this corrupted chunk.
            fixture.available = lambda packs: tuple(True for _ in packs)
            default = fixture.open()
            try: self.assertFalse(fixture.inspect(default)["deep"])
            finally: core.cas_gc_close(default)
            deep = fixture.open(deep=True)
            try:
                with self.assertRaises(core.Error): fixture.inspect(deep)
            finally: core.cas_gc_close(deep)

    def test_foreign_findings_and_invalid_page_shapes_order_duplicate_cycles(self):
        with TemporaryDirectory(prefix="m28-pages-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent, live=False)
            fixture.objects["../foreign"] = b"foreign"
            fixture.refresh()
            plan = fixture.open()
            try:
                report = fixture.inspect(plan)
                self.assertFalse(report["collectible"])
                self.assertIsNone(report["token"])
                self.assertEqual(report["foreign_keys"], ["../foreign"])
            finally: core.cas_gc_close(plan)
            del fixture.objects["../foreign"]; fixture.refresh()
            pages = [dict(objects=fixture.inventory * 2, continuation=None),
                     dict(objects=fixture.inventory[::-1], continuation=None),
                     dict(objects=[], continuation="next"),
                     dict(objects=[dict(key="x", size=True)], continuation=None),
                     dict(objects=[dict(key="x" * 1025, size=0)], continuation=None),
                     dict(objects=[], continuation=" " )]
            for page in pages:
                with self.subTest(page=page):
                    plan = fixture.open()
                    try:
                        with self.assertRaises(core.Error): fixture.inspect(plan, listing=lambda *a: encoded(page))
                    finally: core.cas_gc_close(plan)
            plan = fixture.open()
            def cycle(cursor, limit):
                key = "a" if cursor is None else "b"
                return encoded(dict(objects=[dict(key=key, size=0)], continuation="same"))
            try:
                with self.assertRaises(core.Error): fixture.inspect(plan, listing=cycle)
            finally: core.cas_gc_close(plan)
            self.assertEqual(list(Path(parent).iterdir()), [])

    def test_stale_metadata_token_quiescence_and_damaged_live_data(self):
        with TemporaryDirectory(prefix="m28-guards-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent)
            for mode in ("token", "quiescence", "etag", "damaged", "missing"):
                plan = fixture.open()
                before = copy.deepcopy(fixture.objects)
                try:
                    token = fixture.token()
                    if mode == "etag": fixture.etag = b'"changed"'
                    if mode == "damaged":
                        key = next(k for k in fixture.objects if k.startswith("packs/") and k not in fixture.garbage)
                        fixture.objects[key] = b"damaged"
                    if mode == "missing":
                        key = next(k for k in fixture.objects if k.startswith("packs/") and k not in fixture.garbage)
                        del fixture.objects[key]
                    with self.assertRaises((core.Error, KeyError, SyncError)) as raised:
                        fixture.collect(plan, "0" * 64 if mode == "token" else token, quiescent=mode != "quiescence")
                    if mode == "damaged": self.assertEqual(raised.exception.status, "integrity_error")
                    self.assertEqual(fixture.deleted, [])
                finally:
                    fixture.etag = b'"original"'; fixture.objects = before
                    core.cas_gc_close(plan)
            self.assertEqual(list(Path(parent).iterdir()), [])

    def test_partial_unknown_exact_ack_subset_spent_token_and_close_loss(self):
        with TemporaryDirectory(prefix="m28-partial-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent, live=False)
            plan = fixture.open()
            token = fixture.token()
            class Failure(Exception): pass
            def remove(key):
                if fixture.deleted:
                    raise Failure("unknown second delete")
                fixture.remove(key)
            try:
                with self.assertRaises(Failure): fixture.collect(plan, token, remove=remove)
                info = core.cas_gc_info(plan)
                self.assertEqual(info["removed"], 1)
                self.assertEqual(core.cas_gc_removed_key(plan, 0).decode(), fixture.deleted[0])
                self.assertTrue(info["unknown"] and info["terminal"])
                with self.assertRaises(core.Error): fixture.collect(plan, token)
                core.cas_gc_finish(plan, True)
                self.assertTrue(core.cas_gc_info(plan)["unknown"])
            finally: core.cas_gc_close(plan)
            fixture.refresh(); plan = fixture.open()
            try:
                fixture.collect(plan, fixture.token())
                with self.assertRaises(core.Error): core.cas_gc_finish(plan, False)
                self.assertTrue(core.cas_gc_info(plan)["unknown"])
            finally: core.cas_gc_close(plan)
            self.assertEqual(list(Path(parent).iterdir()), [])

    def test_strict_ttl_boundary_and_native_expiry_projection(self):
        for now, expires in ((10, False), (11, True)):
            with self.subTest(now=now), TemporaryDirectory(prefix="m28-expiry-") as parent:
                parent = Path(parent).resolve(strict=True)
                fixture = Fixture(parent)
                fixture.state["receipt_ttl_seconds"] = 10; fixture.refresh()
                plan = fixture.open()
                try:
                    fixture.collect(plan, fixture.token(), now=now)
                    self.assertEqual(bool(fixture.cas_calls), expires)
                    self.assertEqual(fixture.state["receipts"] == {}, expires)
                    self.assertEqual(len(fixture.objects), 1)  # catalog, not receipt, retains pack
                finally: core.cas_gc_close(plan)
                self.assertEqual(list(Path(parent).iterdir()), [])

    def test_thin_endpoint_preserves_primary_failure_and_numeric_partial_evidence(self):
        from daggerml._object_store import ObjectStoreEndpoint
        with TemporaryDirectory(prefix="m28-endpoint-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent, live=False)
            class Failure(Exception): pass
            class Store:
                gc_supported = True
                def get_metadata(self): return fixture.etag.decode(), fixture.raw
                def list_page(self, cursor, limit): return json.loads(fixture.listing(cursor, limit))
                def cas_metadata(self, etag, data): return fixture.cas(etag.encode(), data)
                def delete_object(self, key):
                    if fixture.deleted: raise Failure("primary delete failure")
                    fixture.remove(key)
            endpoint = ObjectStoreEndpoint(Store(), json.loads(fixture.target), 8 << 20)
            report = endpoint.gc_inspect()
            with self.assertRaises(Failure) as caught:
                endpoint.gc_collect(report["token"], True)
            self.assertEqual(str(caught.exception), "primary delete failure")
            self.assertEqual(caught.exception.gc_report["removed"], 1)
            self.assertTrue(caught.exception.gc_report["unknown"])
            self.assertTrue(caught.exception.gc_report["terminal"])
            # The public facade must restore evidence even when its error
            # translator replaces the callback's original exception.
            from daggerml import _porcelain_maintenance as maintenance
            from daggerml._sync_files import SyncError
            from types import SimpleNamespace
            fixture = Fixture(parent, live=False)
            endpoint = ObjectStoreEndpoint(Store(), json.loads(fixture.target), 8 << 20)
            token = endpoint.gc_inspect()["token"]
            @contextmanager
            def translated(*args, **kwargs):
                try:
                    yield endpoint
                except Failure:
                    raise SyncError("outcome_unknown", "translated primary failure") from None
            remote = SimpleNamespace(_repo=SimpleNamespace(_ensure_writable=lambda: None))
            with patch.object(maintenance, "_endpoint", translated):
                with self.assertRaises(SyncError) as public:
                    maintenance.remote_gc(remote, expected=token, quiescent=True)
            self.assertEqual(public.exception.gc_report["removed"], 1)
            self.assertTrue(public.exception.gc_report["unknown"])

    def test_public_report_conversion_preserves_evidence_after_failed_session_close(self):
        from daggerml._object_store import ObjectStoreEndpoint
        from daggerml import _porcelain_maintenance as maintenance
        from daggerml._sync_files import SyncError
        from types import SimpleNamespace
        with TemporaryDirectory(prefix="m28-public-close-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent, live=False)
            class Store:
                gc_supported = True
                def get_metadata(self): return fixture.etag.decode(), fixture.raw
                def list_page(self, cursor, limit): return json.loads(fixture.listing(cursor, limit))
                def cas_metadata(self, etag, data): return fixture.cas(etag.encode(), data)
                def delete_object(self, key): fixture.remove(key)
            endpoint = ObjectStoreEndpoint(Store(), json.loads(fixture.target), 8 << 20)
            inspection = endpoint.gc_inspect()
            token = inspection["token"]
            @contextmanager
            def session(*args, **kwargs):
                yield endpoint
                raise SyncError("outcome_unknown", "failed final close")
            remote = SimpleNamespace(_repo=SimpleNamespace(_ensure_writable=lambda: None))
            with patch.object(maintenance, "_endpoint", session):
                with self.assertRaises(SyncError) as caught:
                    maintenance.remote_gc(remote, expected=token, quiescent=True)
            self.assertEqual(caught.exception.status, "outcome_unknown")
            self.assertEqual(caught.exception.gc_report["removed"], 2)
            self.assertTrue(caught.exception.gc_report["unknown"])
            self.assertEqual(caught.exception.gc_report["removed_bytes"], inspection["unreachable"]["bytes"])

    def test_binding_types_callback_returns_thread_affinity_and_reentrancy(self):
        with TemporaryDirectory(prefix="m28-shapes-") as parent:
            parent = Path(parent).resolve(strict=True)
            fixture = Fixture(parent, live=False)
            plan = fixture.open()
            try:
                for token, quiet in ((b"0" * 64, 1), ("0" * 64, True)):
                    with self.assertRaises(TypeError): core.cas_gc_validate(token, quiet)
                with self.assertRaises(TypeError): core.cas_gc_inspect(plan, None, fixture.fetch, fixture.available, fixture.read)
                def reentrant(cursor, limit):
                    with self.assertRaises(RuntimeError): core.cas_gc_close(plan)
                    with self.assertRaises(RuntimeError): core.cas_gc_info(plan)
                    return fixture.listing(cursor, limit)
                fixture.inspect(plan, listing=reentrant)
                failures = []
                def other_thread():
                    try: core.cas_gc_info(plan)
                    except RuntimeError: failures.append(True)
                thread = threading.Thread(target=other_thread); thread.start(); thread.join()
                self.assertEqual(failures, [True])
            finally: core.cas_gc_close(plan)
            for listing, read in ((lambda *a: None, fixture.read),
                                  (fixture.listing, lambda: [fixture.raw, fixture.etag]),
                                  (fixture.listing, lambda: (True, fixture.etag))):
                plan = fixture.open()
                try:
                    with self.assertRaises(TypeError): fixture.inspect(plan, listing=listing, read=read)
                finally: core.cas_gc_close(plan)
            with self.assertRaises(RuntimeError): core.cas_gc_info(plan)
            self.assertEqual(list(Path(parent).iterdir()), [])


def cycle(fixture):
    plan = fixture.open()
    try:
        core.cas_gc_inspect(plan, fixture.listing, fixture.fetch, fixture.available, fixture.read)
        result = core.cas_gc_collect(plan, fixture.token_bytes, True, 0, fixture.listing,
                                     fixture.fetch, fixture.available, fixture.read, fixture.noop, fixture.noop,
                                     fixture.noop)
        core.cas_gc_finish(plan, True)
        core.cas_gc_info(plan)
        core.cas_gc_report(plan)
        core.cas_gc_removed_key(plan, 0)
        return result
    finally: core.cas_gc_close(plan)


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory(prefix="m28-allocation-") as parent:
        parent = Path(parent).resolve(strict=True)
        fixture = Fixture(parent)
        fixture.token_bytes = fixture.token().encode()
        fixture.noop = lambda *args: None
        expected = cycle(fixture)
        failures = 0
        for position in range(256):
            try:
                _testcapi.set_nomemory(position, position + 1)
                try: result = cycle(fixture)
                finally: _testcapi.remove_mem_hooks()
            except MemoryError:
                failures += 1
            else:
                if result != expected: raise AssertionError((position, result))
            if list(Path(parent).iterdir()): raise AssertionError("GC allocation failure leaked scratch")
        if not failures: raise AssertionError("GC allocation sweep injected no failures")
    print("CAS GC binding allocation sweep passed", failures, "injected failures")


def memory_sweep():
    with TemporaryDirectory(prefix="m28-memory-") as parent:
        parent = Path(parent).resolve(strict=True)
        fixture = Fixture(parent)
        fixture.token_bytes = fixture.token().encode()
        fixture.noop = lambda *args: None
        for _ in range(16): cycle(fixture)
        gc.collect(); tracemalloc.start(); baseline = tracemalloc.get_traced_memory()[0]
        for _ in range(256): cycle(fixture)
        gc.collect(); retained, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        if retained - baseline > 64 << 10: raise AssertionError((baseline, retained, peak))
        if list(Path(parent).iterdir()): raise AssertionError("GC memory sweep leaked scratch")
    print("CAS GC binding memory sweep passed", retained - baseline, "retained bytes")


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-sweep"]: allocation_sweep()
    elif sys.argv[1:] == ["--memory-sweep"]: memory_sweep()
    else: unittest.main()

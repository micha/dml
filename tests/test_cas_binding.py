"""Independent CAS metadata-v1 vectors and the bounded callback binding."""
import copy
import gc
import hashlib
import json
import os
from pathlib import Path
from runpy import run_path
import sys
import struct
from tempfile import TemporaryDirectory
import tracemalloc
import unittest
from unittest.mock import patch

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
                directory = Path(directory).resolve(strict=True)
                with self.assertRaises(core.Error) as caught:
                    core.cas_snapshot_validate(handle, forbidden, forbidden, directory, 8 << 20)
                self.assertEqual(caught.exception.args[0], "integrity_error")
                self.assertEqual(list(Path(directory).iterdir()), [])
            self.assertEqual(core.cas_snapshot_info(handle), before)
        finally: core.cas_snapshot_close(handle)

    @unittest.skipIf(os.name == "nt", "POSIX temporary-directory aliases")
    def test_default_private_scratch_resolves_temp_alias_but_preserves_caller_parent(self):
        vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
        root, frames = vectors["BASE"], vectors["FRAMES"][:2]
        stream, manifest = vectors["vector"]([root], frames)
        digest = hashlib.sha256(manifest).hexdigest()
        objects = {("manifests", digest): manifest}
        objects.update({("pieces", hashlib.sha256(frame).hexdigest()): frame for frame in frames})
        value = metadata()
        value["heads"]["main"] = pointer(root=root.hex(), manifest=digest,
                                          stream=hashlib.sha256(stream).hexdigest())
        destinations = []
        def fetch(kind, digest, size, destination):
            destinations.append(Path(destination))
            Path(destination).write_bytes(objects[kind, digest])
        def probe(kind, rows):
            for digest, size in rows:
                self.assertEqual(size, len(objects[kind, digest]))
        with TemporaryDirectory(prefix="dml-temp-alias-") as temporary:
            directory = Path(temporary).resolve(strict=True)
            physical = directory / ("private-" + "f" * 48)
            physical.mkdir()
            alias = directory / "alias"
            alias.symlink_to(physical, target_is_directory=True)
            handle = self.open(value)
            try:
                with patch.dict(os.environ, {"TMPDIR": str(alias)}):
                    core.cas_snapshot_validate(handle, fetch, probe, None, 8 << 20)
                self.assertTrue(destinations)
                self.assertTrue(all(path.is_relative_to(physical) for path in destinations))
                self.assertEqual(list(physical.iterdir()), [])
                # Trusted scratch parents keep their spelling; actual no-follow
                # subjects still reject the very same caller-supplied alias.
                destinations.clear()
                core.cas_snapshot_validate(handle, fetch, probe, alias, 8 << 20)
                self.assertTrue(destinations)
                self.assertTrue(all(path.is_relative_to(alias) for path in destinations))
                with self.assertRaises(core.Error):
                    core.operation_path_identity(alias)
                self.assertTrue(alias.is_symlink())
                self.assertEqual(list(physical.iterdir()), [])
            finally:
                core.cas_snapshot_close(handle)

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
            directory = Path(directory).resolve(strict=True)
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


class CasAdminBindingTests(unittest.TestCase):
    def open(self, value=None):
        return core.cas_snapshot_open(None if value is None else encoded(value),
                                      None if value is None else b'"original"', encoded(TARGET))

    def plan(self, snapshot, kind, *, name=None, token=None, ref_kind=0,
             expected=None, value=0, enabled=False):
        return core.cas_admin_open(snapshot, kind, name, token, ref_kind, expected, value, enabled)

    def test_copied_exact_projection_list_lookup_collision_and_token(self):
        value = metadata(); stored = receipt(); value["receipts"]["op"] = stored
        snapshot = self.open(value)
        try:
            row = json.loads(core.cas_receipt_inspect(snapshot, b"op"))
            self.assertEqual(row["token"], encoded(stored).hex())
            self.assertEqual(row["created_at"], (1 << 64) - 1)
            self.assertEqual(row["roots"], [ID])
            self.assertEqual(json.loads(core.cas_receipt_list(snapshot)), [row])
            self.assertEqual(json.loads(core.cas_receipt_inspect_value(b"op", encoded(stored))), row)
            self.assertEqual(json.loads(core.cas_receipt_lookup(snapshot, encoded(stored["intent"]))), row)
            other = copy.deepcopy(stored["intent"]); other["updates"][0]["name"] = "other"
            with self.assertRaises(core.Error) as caught: core.cas_receipt_lookup(snapshot, encoded(other))
            self.assertEqual(caught.exception.cause, "invalid_state")
            with self.assertRaises(core.Error) as caught: core.cas_receipt_inspect(snapshot, b"absent")
            self.assertEqual(caught.exception.args[0], "not_found")
            plan = self.plan(snapshot, 0, name=b"op", token=row["token"].encode("ascii"))
        finally: core.cas_snapshot_close(snapshot)
        calls = []
        try:
            core.cas_admin_apply(plan, lambda: None, lambda etag, data: calls.append((etag, data)) or True)
            core.cas_admin_finish(plan, True)
            self.assertEqual(calls[0][0], b'"original"')
            self.assertEqual(json.loads(calls[0][1])["receipts"], {})
            self.assertEqual(core.cas_admin_info(plan)["removed"], 1)
            with self.assertRaises(core.Error): core.cas_admin_apply(plan, lambda: None, lambda *a: True)
        finally:
            core.cas_admin_close(plan); core.cas_admin_close(plan)
        self.assertEqual(row["token"], encoded(stored).hex())

    def test_inclusive_expiry_uint64_ttl_and_dangling_head_tag_deletion(self):
        value = metadata(); value["receipts"]["op"] = receipt()
        value["heads"]["main"] = pointer(); value["tags"]["release"] = pointer("tag", root="02" * 16)
        for kind, kwargs in ((1, {"value": (1 << 64) - 1}),
                             (2, {"value": (1 << 64) - 1, "enabled": True}),
                             (2, {}),
                             (3, {"name": b"main", "expected": bytes.fromhex(ID)}),
                             (3, {"name": b"release", "ref_kind": 1, "expected": bytes.fromhex("02" * 16)})):
            with self.subTest(kind=kind, kwargs=kwargs):
                snapshot = self.open(value)
                try: plan = self.plan(snapshot, kind, **kwargs)
                finally: core.cas_snapshot_close(snapshot)
                writes = []
                try:
                    core.cas_admin_apply(plan, lambda: None, lambda etag, data: writes.append(json.loads(data)) or True)
                    core.cas_admin_finish(plan, True)
                    self.assertTrue(core.cas_admin_info(plan)["closed"])
                    if kind == 1: self.assertEqual(writes[0]["receipts"], {})
                    if kind == 2 and kwargs: self.assertEqual(writes[0]["receipt_ttl_seconds"], (1 << 64) - 1)
                    if kind == 3:
                        namespace = "tags" if kwargs.get("ref_kind") else "heads"
                        self.assertEqual(writes[0][namespace], {})
                        self.assertEqual(writes[0]["receipts"], value["receipts"])
                finally: core.cas_admin_close(plan)

    def test_one_shot_rejection_unknown_bad_close_and_callback_contract(self):
        for mode in ("reject", "timeout", "bad_close", "invalid_return"):
            snapshot = self.open()
            try: plan = self.plan(snapshot, 2, value=1, enabled=True)
            finally: core.cas_snapshot_close(snapshot)
            writes = []
            def cas(etag, data):
                writes.append(etag)
                with self.assertRaises(RuntimeError): core.cas_admin_close(plan)
                with self.assertRaises(RuntimeError): core.cas_admin_info(plan)
                if mode == "timeout": raise TimeoutError("attempted write")
                return None if mode == "invalid_return" else mode != "reject"
            try:
                if mode == "bad_close": core.cas_admin_apply(plan, lambda: None, cas)
                else:
                    with self.assertRaises({"reject": core.Error, "timeout": TimeoutError,
                                            "invalid_return": TypeError}[mode]):
                        core.cas_admin_apply(plan, lambda: None, cas)
                if mode == "bad_close":
                    with self.assertRaises(core.Error): core.cas_admin_finish(plan, False)
                else: core.cas_admin_finish(plan, True)
                self.assertEqual(core.cas_admin_info(plan)["unknown"], mode != "reject")
                with self.assertRaises(core.Error): core.cas_admin_apply(plan, lambda: None, cas)
                self.assertEqual(writes, [None])
            finally: core.cas_admin_close(plan)

    def test_invalid_operands_and_stale_token_root(self):
        value = metadata(); value["receipts"]["op"] = receipt(); value["heads"]["main"] = pointer()
        snapshot = self.open(value)
        try:
            for ttl in (True, 1.0, -1, 1 << 64):
                with self.assertRaises((TypeError, OverflowError)): self.plan(snapshot, 2, value=ttl, enabled=True)
            with self.assertRaises(core.Error): self.plan(snapshot, 2, value=0, enabled=True)
            with self.assertRaises(TypeError): self.plan(snapshot, 3, name=b"main")
            for token in (b"", b"f", b"GG", b"00", encoded(receipt()).hex().upper().encode()):
                with self.assertRaises(core.Error): self.plan(snapshot, 0, name=b"op", token=token)
            changed = receipt(); changed["created_at"] = 1
            with self.assertRaises(core.Error) as caught:
                self.plan(snapshot, 0, name=b"op", token=encoded(changed).hex().encode())
            self.assertEqual(caught.exception.cause, "invalid_state")
            with self.assertRaises(core.Error) as caught:
                self.plan(snapshot, 3, name=b"main", expected=bytes(16))
            self.assertEqual(caught.exception.cause, "invalid_state")
        finally: core.cas_snapshot_close(snapshot)
        with self.assertRaises(RuntimeError): core.cas_receipt_list(snapshot)


    def test_host_admin_is_metadata_only_and_local_validation_precedes_get(self):
        from daggerml._object_store import ObjectStoreEndpoint
        from daggerml._sync_files import SyncError
        from daggerml._push_receipts import inspection
        class Store:
            def __init__(self):
                self.value = metadata(); self.value["receipts"]["op"] = receipt()
                self.value["heads"]["main"] = pointer()
                self.value["tags"]["release"] = pointer("tag")
                self.gets, self.writes = 0, []
            def get_metadata(self):
                self.gets += 1
                return '"original"', encoded(self.value)
            def cas_metadata(self, etag, data):
                self.writes.append((etag, data)); self.value = json.loads(data)
                return True
        store = Store(); endpoint = ObjectStoreEndpoint(store, TARGET, 8 << 20)
        for call in (lambda: endpoint.prune_receipt("op", "z"),
                     lambda: endpoint.set_receipt_ttl(True),
                     lambda: endpoint.set_receipt_ttl(0),
                     lambda: endpoint.prune_receipts_older_than(1.0)):
            with self.assertRaises(SyncError): call()
        self.assertEqual((store.gets, store.writes), (0, []))
        row = endpoint.inspect_receipt("op")
        self.assertEqual(row, inspection("op", encoded(store.value["receipts"]["op"])))
        self.assertEqual(endpoint.list_receipts(), [row])
        self.assertEqual(endpoint.lookup_batch(store.value["receipts"]["op"]["intent"]),
                         {"heads": {"main": ID}, "tags": {}})
        endpoint.delete_head("main", ID); endpoint.delete_tag("release", ID)
        endpoint.set_receipt_ttl((1 << 64) - 1)
        endpoint.prune_receipt("op", row["token"])
        self.assertEqual(store.value["heads"], {}); self.assertEqual(store.value["tags"], {})
        self.assertEqual(store.value["receipts"], {})
        self.assertTrue(all(etag == '"original"' for etag, _ in store.writes))
        before = len(store.writes)
        self.assertEqual(endpoint.prune_receipts_older_than((1 << 64) - 1), 0)
        self.assertEqual(len(store.writes), before)
        store = Store(); endpoint = ObjectStoreEndpoint(store, TARGET, 8 << 20)
        other = copy.deepcopy(receipt()["intent"]); other["target"]["label"] = "foreign"
        with self.assertRaises(SyncError): endpoint.lookup_batch(other)
        self.assertEqual(store.gets, 0)
        def ambiguous(etag, data):
            store.writes.append((etag, data))
            raise SyncError("conflict", "callback failed after attempted CAS")
        store.cas_metadata = ambiguous
        with self.assertRaises(SyncError) as caught: endpoint.delete_head("main", ID)
        self.assertEqual(caught.exception.status, "outcome_unknown")
        self.assertEqual((store.gets, len(store.writes)), (1, 1))
        self.assertEqual(caught.exception.__cause__.status, "conflict")


def admin_fixture():
    value = metadata(); value["receipts"]["op"] = receipt()
    stored = encoded(value["receipts"]["op"])
    return encoded(value), encoded(TARGET), encoded(value["receipts"]["op"]["intent"]), stored, stored.hex().encode()


def admin_noop(): return None


def admin_cas(*args): return True


def admin_cycle(raw=None, target=None, intent=None, stored=None, token=None):
    if raw is None: raw, target, intent, stored, token = admin_fixture()
    snapshot = core.cas_snapshot_open(raw, b'"original"', target)
    try:
        core.cas_admin_validate(target, 0, b"op", token, 0, None, 0, False)
        core.cas_receipt_inspect(snapshot, b"op")
        core.cas_receipt_list(snapshot)
        core.cas_receipt_lookup_validate(intent, target)
        core.cas_receipt_lookup(snapshot, intent)
        core.cas_receipt_inspect_value(b"op", stored)
        plan = core.cas_admin_open(snapshot, 0, b"op", token, 0, None, 0, False)
    finally: core.cas_snapshot_close(snapshot)
    try:
        core.cas_admin_info(plan)
        core.cas_admin_apply(plan, admin_noop, admin_cas)
        core.cas_admin_finish(plan, True)
        core.cas_admin_info(plan)
    finally: core.cas_admin_close(plan)


class PublicationFixture:
    """Independent wire vectors; the callbacks only store immutable bytes."""
    def __init__(self, directory):
        vectors = run_path(str(Path(__file__).with_name("test_stream_grammar.py")))
        self.root, frames = vectors["BASE"], vectors["FRAMES"][:2]
        stream, manifest = vectors["vector"]([self.root], frames)
        self.directory = Path(directory)
        self.objects, self.local, self.rows = {}, {}, []
        for kind, data in [("manifests", manifest), *[("pieces", frame) for frame in frames]]:
            digest = hashlib.sha256(data).hexdigest()
            path = self.directory / digest
            path.write_bytes(data)
            if kind == "pieces":
                record_kind, _, _, identifier = struct.unpack_from("<HHI16s", data)
            else:
                record_kind, identifier = 0, bytes(16)
            self.rows.append((kind, (record_kind, identifier, bytes.fromhex(digest), len(data)), path))
            self.local[kind, digest] = data
        self.intent = receipt(self.root.hex(), hashlib.sha256(manifest).hexdigest(), hashlib.sha256(stream).hexdigest())["intent"]
        self.intent_bytes, self.target_bytes = encoded(self.intent), encoded(TARGET)
        self.directory_bytes = os.fsencode(self.directory)
        self.decode_metadata = True
        self.writes, self.attempts, self.cas_calls, self.data = [], 0, [], None

    def open(self, value=None, etag=b'"original"'):
        snapshot = core.cas_snapshot_open(None if value is None else encoded(value),
                                          None if value is None else etag, self.target_bytes)
        try: return core.cas_publication_open(snapshot, self.intent_bytes, 10, self.directory_bytes, 8 << 20)
        finally: core.cas_snapshot_close(snapshot)

    def fetch(self, kind, digest, size, destination):
        descriptor = os.open(destination, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try: os.write(descriptor, self.local[kind, digest])
        finally: os.close(descriptor)

    def available(self, kind, rows):
        return [self.objects.get((kind, digest)) == self.local[kind, digest] for digest, _ in rows]

    def probe(self, kind, rows):
        if not all(self.available(kind, rows)): raise OSError("missing published object")

    def attempt(self):
        self.attempts += 1

    def put(self, kind, digest, size, path):
        descriptor = os.open(path, os.O_RDONLY)
        try: self.objects[kind, digest] = os.read(descriptor, size)
        finally: os.close(descriptor)
        self.writes.append((kind, digest))

    def cas(self, etag, data):
        self.cas_calls.append(etag)
        self.data = json.loads(data) if self.decode_metadata else data
        return True

    def stage(self, handle):
        for kind, row, path in self.rows:
            core.cas_publication_stage(handle, kind, row, path, self.rows[0][2], self.available, self.attempt, self.put)


class CasPublicationBindingTests(unittest.TestCase):
    def test_native_publication_copies_snapshot_stages_absent_only_and_retries_exact_receipt(self):
        with TemporaryDirectory(prefix="m26-binding-") as directory:
            directory = Path(directory).resolve(strict=True)
            fixture = PublicationFixture(directory)
            handle = fixture.open()
            try:
                self.assertFalse(core.cas_publication_info(handle)["prepared"])
                core.cas_publication_prepare(handle, fixture.fetch, fixture.probe)
                fixture.stage(handle); fixture.stage(handle)
                self.assertEqual(len(fixture.writes), 3)
                core.cas_publication_publish(handle, fixture.fetch, fixture.probe, fixture.attempt, fixture.cas, 10)
                info = core.cas_publication_info(handle)
                self.assertTrue(info["published"] and info["terminal"])
                self.assertFalse(info["unknown"])
                self.assertEqual(fixture.cas_calls, [None])
                self.assertEqual(fixture.data["heads"]["main"]["root"], fixture.root.hex())
                with self.assertRaises(core.Error): fixture.stage(handle)
            finally:
                core.cas_publication_close(handle)
                core.cas_publication_close(handle)
            historical = fixture.open(fixture.data)
            try:
                core.cas_publication_prepare(historical, fixture.fetch, fixture.probe)
                core.cas_publication_publish(historical, fixture.fetch, fixture.probe, fixture.attempt, fixture.cas, 10)
                self.assertTrue(core.cas_publication_info(historical)["historical"])
                self.assertEqual(fixture.cas_calls, [None])
            finally: core.cas_publication_close(historical)
            self.assertEqual(sorted(Path(directory).iterdir()), sorted(path for _, _, path in fixture.rows))

    def test_prepared_native_plan_rejects_wrong_typed_piece_and_callback_failure_is_terminal_unknown(self):
        with TemporaryDirectory(prefix="m26-binding-fault-") as directory:
            directory = Path(directory).resolve(strict=True)
            fixture = PublicationFixture(directory)
            for operation in ("wrong_type", "put", "cas", "stale"):
                with self.subTest(operation=operation):
                    handle = fixture.open()
                    try:
                        core.cas_publication_prepare(handle, fixture.fetch, fixture.probe)
                        def failure(*args): raise TimeoutError("injected callback timeout")
                        if operation == "wrong_type":
                            kind, row, path = fixture.rows[1]
                            with self.assertRaises(core.Error):
                                core.cas_publication_stage(handle, kind, (6, *row[1:]), path, fixture.rows[0][2],
                                                           fixture.available, fixture.attempt, fixture.put)
                            self.assertFalse(core.cas_publication_info(handle)["attempted"])
                        elif operation == "put":
                            kind, row, path = fixture.rows[0]
                            fixture.objects.clear()
                            with self.assertRaises(TimeoutError):
                                core.cas_publication_stage(handle, kind, row, path, fixture.rows[0][2],
                                                           fixture.available, fixture.attempt, failure)
                            self.assertTrue(core.cas_publication_info(handle)["unknown"])
                            with self.assertRaises(core.Error): fixture.stage(handle)
                        else:
                            fixture.stage(handle)
                            callback = failure if operation == "cas" else lambda *args: False
                            with self.assertRaises(TimeoutError if operation == "cas" else core.Error):
                                core.cas_publication_publish(handle, fixture.fetch, fixture.probe,
                                                             fixture.attempt, callback, 11)
                            info = core.cas_publication_info(handle)
                            self.assertTrue(info["terminal"])
                            self.assertEqual(info["unknown"], operation == "cas")
                            with self.assertRaises(core.Error):
                                core.cas_publication_publish(handle, fixture.fetch, fixture.probe,
                                                             fixture.attempt, fixture.cas, 11)
                    finally: core.cas_publication_close(handle)

    def test_binding_shape_callback_contract_and_reentrancy(self):
        with TemporaryDirectory(prefix="m26-binding-shape-") as directory:
            directory = Path(directory).resolve(strict=True)
            fixture = PublicationFixture(directory)
            handle = fixture.open()
            try:
                with self.assertRaises(TypeError): core.cas_publication_prepare(handle, None, fixture.probe)
                core.cas_publication_prepare(handle, fixture.fetch, fixture.probe)
                kind, row, path = fixture.rows[0]
                for malformed in ((True, *row[1:]), (*row[:3], True), row[:3]):
                    with self.assertRaises(TypeError):
                        core.cas_publication_stage(handle, kind, malformed, path, fixture.rows[0][2],
                                                   fixture.available, fixture.attempt, fixture.put)
                with self.assertRaises(ValueError):
                    core.cas_publication_stage(handle, kind, row, "bad\0path", fixture.rows[0][2],
                                               fixture.available, fixture.attempt, fixture.put)
                def reentrant():
                    with self.assertRaises(RuntimeError): core.cas_publication_info(handle)
                    with self.assertRaises(RuntimeError): core.cas_publication_close(handle)
                core.cas_publication_stage(handle, kind, row, path, fixture.rows[0][2], fixture.available, reentrant, fixture.put)
            finally: core.cas_publication_close(handle)
            with self.assertRaises(RuntimeError): core.cas_publication_info(handle)


def publication_cycle(fixture):
    fixture.objects.clear(); fixture.writes.clear(); fixture.cas_calls.clear()
    handle = fixture.open()
    try:
        core.cas_publication_info(handle)
        core.cas_publication_prepare(handle, fixture.fetch, fixture.probe)
        fixture.stage(handle)
        core.cas_publication_publish(handle, fixture.fetch, fixture.probe, fixture.attempt, fixture.cas, 10)
        core.cas_publication_info(handle)
    finally: core.cas_publication_close(handle)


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
    with TemporaryDirectory(prefix="m26-binding-allocation-") as directory:
        directory = Path(directory).resolve(strict=True)
        fixture = PublicationFixture(directory)
        fixture.decode_metadata = False
        fixture.rows = [(kind, row, os.fsencode(path)) for kind, row, path in fixture.rows]
        expected_paths = sorted(Path(os.fsdecode(path)) for _, _, path in fixture.rows)
        failures = 0
        for position in range(256):
            try:
                _testcapi.set_nomemory(position, position + 1)
                try: publication_cycle(fixture)
                finally: _testcapi.remove_mem_hooks()
            except MemoryError:
                failures += 1
            if sorted(Path(directory).iterdir()) != expected_paths:
                raise AssertionError("publication allocation failure leaked scratch")
        if failures == 0: raise AssertionError("publication allocation sweep injected no failures")
    failures = 0
    admin_args = admin_fixture()  # Never inject into CPython's JSON fixture encoder.
    for position in range(256):
        try:
            _testcapi.set_nomemory(position, position + 1)
            try: admin_cycle(*admin_args)
            finally: _testcapi.remove_mem_hooks()
        except MemoryError: failures += 1
    if failures == 0: raise AssertionError("admin allocation sweep injected no failures")
    print("CAS snapshot/publication/administration binding allocation sweep passed")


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
    print("CAS snapshot binding memory sweep passed", retained - baseline, "retained bytes")
    with TemporaryDirectory(prefix="m26-binding-memory-") as directory:
        directory = Path(directory).resolve(strict=True)
        fixture = PublicationFixture(directory)
        for _ in range(16): publication_cycle(fixture)
        gc.collect(); tracemalloc.start(); baseline = tracemalloc.get_traced_memory()[0]
        for _ in range(256): publication_cycle(fixture)
        gc.collect(); retained, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        if retained - baseline > 64 << 10: raise AssertionError((baseline, retained, peak))
        if sorted(Path(directory).iterdir()) != sorted(path for _, _, path in fixture.rows):
            raise AssertionError("publication memory cycle leaked scratch")
        print("CAS publication binding memory sweep passed", retained - baseline, "retained bytes")
    for _ in range(16): admin_cycle()
    gc.collect(); tracemalloc.start(); baseline = tracemalloc.get_traced_memory()[0]
    for _ in range(256): admin_cycle()
    gc.collect(); retained, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
    if retained - baseline > 64 << 10: raise AssertionError((baseline, retained, peak))
    print("CAS administration binding memory sweep passed", retained - baseline, "retained bytes")


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-sweep"]: allocation_sweep()
    elif sys.argv[1:] == ["--memory-sweep"]: memory_sweep()
    else: unittest.main()

"""Independent packed metadata/wire vectors and native callback/lifetime checks."""
import copy
import gc
import hashlib
import json
import os
from pathlib import Path
from runpy import run_path
import struct
import sys
import tracemalloc
from tempfile import TemporaryDirectory
from threading import Thread
import unittest

from daggerml import core
encode = run_path(str(Path(__file__).with_name("pack_vectors.py")))["encode"]

TARGET = {"backend": "plugin", "label": "x"}
HASH = "01" * 32
ID = "01" * 16


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def metadata():
    return dict(profile="dml-cas-packed-v1", version=1, heads={}, tags={}, receipts={}, packs={})


def intent(root=ID, *, operation_id="op", local=None):
    return dict(profile="dml-sync-operation-v1", version=1, action="push", target=copy.deepcopy(TARGET),
        operation_id=operation_id, updates=[dict(kind="head", name="main", op="put", expected=None, target=root)],
        roots=[root], pointers=[], manifest_sha256=None, stream_sha256=None, local=local)


def receipt(root=ID):
    return dict(created_at=(1 << 64)-1, intent=intent(root))


def graph(directory):
    repo = core.repo_open(directory / "repo", True, 32 << 20)
    tx = core.txn_begin(repo, core.TXN_WRITE)
    tree = core.object_encode(core.REC_TREE)
    tree_id = core.txn_put_object(tx, core.REC_TREE, tree)
    commit = core.object_encode(core.REC_COMMIT, tree_id)
    root = core.txn_put_object(tx, core.REC_COMMIT, commit)
    core.txn_commit(tx)
    rows = [(kind, identity, struct.pack("<HHI16s", kind, 0, len(raw), identity)+raw)
            for kind, identity, raw in ((core.REC_TREE, tree_id, tree), (core.REC_COMMIT, root, commit))]
    body = encode(rows, compressed=True, chunk_rows=2)
    _, _, index_offset, _, records, chunks = struct.unpack_from("<4sIQQII", body, len(body)-32)
    pack = dict(sha256=hashlib.sha256(body).hexdigest(), index_sha256=hashlib.sha256(body[index_offset:]).hexdigest(),
                size=len(body), index_offset=index_offset, records=records, chunks=chunks)
    state = metadata()
    state["packs"][pack["sha256"]] = {key: pack[key] for key in ("index_sha256", "size", "index_offset", "records")}
    state["heads"]["main"] = root.hex()
    return repo, root, pack, body, state


class CasBindingTests(unittest.TestCase):
    def open(self, value=None, target=TARGET):
        return core.cas_snapshot_open(None if value is None else encoded(value),
                                      None if value is None else b'"original"', encoded(target))

    def test_empty_snapshot_copies_pack_rows_and_raw_refs(self):
        handle = self.open()
        self.assertEqual(core.cas_snapshot_info(handle), dict(metadata=encoded(metadata()), etag=None,
            target=encoded(TARGET), packs=()))
        core.cas_snapshot_close(handle); core.cas_snapshot_close(handle)
        with self.assertRaises(RuntimeError): core.cas_snapshot_info(handle)
        with TemporaryDirectory() as tmp:
            repo, root, pack, body, state = graph(Path(tmp).resolve())
            try:
                handle = self.open(state)
                info = core.cas_snapshot_info(handle)
                core.cas_snapshot_close(handle)
                self.assertEqual(info["packs"], ({**pack, "chunks": 0},))
                self.assertEqual(info["metadata"], encoded(state))
                state["heads"]["main"] = ID
                self.assertNotEqual(info["metadata"], encoded(state))
            finally: core.repo_close(repo)

    def test_metadata_strict_profile_fields_refs_descriptor_and_receipts(self):
        cases = []
        for profile in ("dml-cas-typed-refs-v1", "dml-cas-packed-v2"):
            value = metadata(); value["profile"] = profile; cases.append(value)
        for field, value in (("version", True), ("version", 2), ("inventory_scope", "typed-sha256"),
                             ("receipt_ttl_seconds", 0), ("receipt_ttl_seconds", True)):
            state = metadata(); state[field] = value; cases.append(state)
        for value in ("AB"*16, "0"*31, {"root": ID}, None, True):
            state = metadata(); state["heads"]["main"] = value; cases.append(state)
        descriptor = dict(index_offset=32, size=200, index_sha256=HASH, records=1)
        for field, value in (("index_offset", 11), ("index_offset", 199), ("size", (1 << 31)+1),
                             ("records", 0), ("records", True), ("index_sha256", "z"*64), ("chunks", 1)):
            state = metadata(); state["packs"][HASH] = {**descriptor, field: value}; cases.append(state)
        for mutate in (lambda r: r["intent"]["target"].update(label="foreign"),
                       lambda r: r["intent"].update(operation_id="other"),
                       lambda r: r.update(created_at=True), lambda r: r.update(created_at=-1),
                       lambda r: r["intent"].update(local={}),
                       lambda r: r["intent"].update(stream_sha256=HASH),
                       lambda r: r["intent"].update(stream_sha256=HASH, manifest_sha256=HASH)):
            state = metadata(); state["receipts"]["op"] = receipt(); mutate(state["receipts"]["op"]); cases.append(state)
        for value in cases:
            with self.subTest(value=value), self.assertRaises(core.Error): self.open(value)
        for raw in (b"{}", b" "+encoded(metadata()), b'{"version":1,"version":1}', b"null"):
            with self.assertRaises(core.Error): core.cas_snapshot_open(raw, b'"x"', encoded(TARGET))
        for ttl in (None, 1, (1 << 64)-1):
            state = metadata(); state["receipt_ttl_seconds"] = ttl; state["receipts"]["op"] = receipt()
            handle = self.open(state); core.cas_snapshot_close(handle)

    def test_receipt_projection_nonretaining_exact_identity_and_null_stream(self):
        state = metadata(); state["receipts"]["op"] = receipt()
        handle = self.open(state)
        try:
            info = json.loads(core.cas_receipt_inspect(handle, b"op"))
            self.assertIsNone(info["stream_sha256"])
            self.assertEqual(info["roots"], [ID])
            self.assertEqual(info["token"], encoded(receipt()).hex())
            self.assertEqual(json.loads(core.cas_receipt_list(handle)), [info])
            core.cas_receipt_lookup(handle, encoded(intent()))
            changed = intent(); changed["updates"][0]["name"] = "other"
            with self.assertRaises(core.Error): core.cas_receipt_lookup(handle, encoded(changed))
            # Receipt-only roots never require indexes, bodies or a repository.
            core.cas_snapshot_validate(handle, True, lambda *a: self.fail("receipt retained payload"), None, 8 << 20)
        finally: core.cas_snapshot_close(handle)

    def test_index_ranges_full_body_deep_and_callback_exceptions(self):
        with TemporaryDirectory() as tmp:
            directory = Path(tmp).resolve()
            repo, root, pack, body, state = graph(directory)
            handle = self.open(state); calls = []
            def fetch(digest, size, ranged, start, end, destination):
                self.assertEqual((digest, size), (pack["sha256"], pack["size"]))
                self.assertIs(type(ranged), bool)
                calls.append((ranged, start, end))
                Path(destination).write_bytes(body[start:end+1] if ranged else body)
            try:
                core.cas_snapshot_validate(handle, False, fetch, directory, 8 << 20)
                self.assertEqual(calls, [(True, pack["index_offset"], pack["size"]-1)])
                calls.clear(); core.cas_snapshot_validate(handle, True, fetch, directory, 8 << 20)
                self.assertEqual(calls, [(True, pack["index_offset"], pack["size"]-1), (False, 0, 0)])
                def damaged(*args): Path(args[-1]).write_bytes(b"broken")
                with self.assertRaises(core.Error): core.cas_snapshot_validate(handle, False, damaged, directory, 8 << 20)
                marker = ValueError("native callback marker")
                def broken(*args): raise marker
                with self.assertRaises(ValueError) as caught: core.cas_snapshot_validate(handle, False, broken, directory, 8 << 20)
                self.assertIs(caught.exception, marker)
                with self.assertRaises(TypeError): core.cas_snapshot_validate(handle, 1, fetch, directory, 8 << 20)
                with self.assertRaises(ValueError): core.cas_snapshot_validate(handle, False, fetch, "bad\0path", 8 << 20)
            finally: core.cas_snapshot_close(handle); core.repo_close(repo)
            self.assertEqual(sorted(path.name for path in directory.iterdir()), ["repo"])

    def test_fetch_exact_false_projects_absence_and_other_falsy_values_reject(self):
        with TemporaryDirectory(prefix="packed-absence-") as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            handle = self.open(state)
            try:
                for deep in (False, True):
                    calls = []
                    def missing(digest, size, ranged, start, end, destination):
                        calls.append(ranged)
                        with self.assertRaises(RuntimeError): core.cas_snapshot_close(handle)
                        if deep and ranged:
                            Path(destination).write_bytes(body[start:end+1])
                            return None
                        return False
                    with self.assertRaises(core.Error) as caught:
                        core.cas_snapshot_validate(handle, deep, missing, directory, 8 << 20)
                    self.assertEqual(caught.exception.args[0], "integrity_error")
                    self.assertEqual(calls, [True, False] if deep else [True])
                class Falsy:
                    def __bool__(self): raise AssertionError("fetch return truthiness was evaluated")
                for value in (0, True, [], b"", 0.0, Falsy()):
                    with self.subTest(value=type(value)), self.assertRaises(TypeError):
                        core.cas_snapshot_validate(handle, False, lambda *args: value, directory, 8 << 20)
            finally: core.cas_snapshot_close(handle); core.repo_close(repo)
            self.assertEqual(sorted(path.name for path in directory.iterdir()), ["repo"])

    def test_transport_absence_projection_preserves_untyped_exceptions_and_capabilities_are_zero_io(self):
        from types import SimpleNamespace
        from daggerml._object_store import ObjectStoreEndpoint
        from daggerml._sync_files import SyncError
        with TemporaryDirectory(prefix="packed-projection-") as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            handle = self.open(state)
            marker = SyncError("not_found", "typed transport absence")
            def get(*args, **kwargs): raise marker
            store = SimpleNamespace(identity="fixture", get=get,
                get_metadata=lambda: self.fail("capabilities read metadata"))
            endpoint = ObjectStoreEndpoint(store, TARGET, 8 << 20)
            endpoint.capabilities()
            try:
                with self.assertRaises(core.Error) as caught:
                    core.cas_snapshot_validate(handle, False, endpoint.fetch, directory, 8 << 20)
                self.assertEqual(caught.exception.args[0], "integrity_error")
                for marker in (FileNotFoundError("not a typed transport result"),
                               SyncError("transport_error", "uncertain transport"), ValueError("arbitrary user callback")):
                    with self.assertRaises(type(marker)) as caught:
                        core.cas_snapshot_validate(handle, False, endpoint.fetch, directory, 8 << 20)
                    self.assertIs(caught.exception, marker)
            finally: core.cas_snapshot_close(handle); core.repo_close(repo)
            self.assertEqual(sorted(path.name for path in directory.iterdir()), ["repo"])

    def test_callback_primary_exception_keeps_native_cleanup_evidence(self):
        with TemporaryDirectory(prefix="packed-cleanup-") as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            handle = self.open(state); stranded = []
            marker = LookupError("primary callback failure")
            def broken(*args):
                unexpected = Path(args[-1]).parent / "unexpected-callback-file"
                unexpected.write_bytes(b"test-owned cleanup obstruction")
                stranded.append(unexpected)
                raise marker
            try:
                with self.assertRaises(LookupError) as caught:
                    core.cas_snapshot_validate(handle, False, broken, directory, 8 << 20)
                self.assertIs(caught.exception, marker)
                self.assertGreater(caught.exception.cleanup_native_code, 0)
                self.assertTrue(caught.exception.cleanup_detail)
            finally:
                core.cas_snapshot_close(handle); core.repo_close(repo)
                for path in stranded:
                    parent = path.parent; path.unlink(); parent.rmdir()

    def test_source_validate_read_snapshot_unique_roots_and_no_mutation(self):
        with TemporaryDirectory() as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            tx = core.txn_begin(repo, core.TXN_READ)
            try:
                before = core.txn_stats(tx)
                core.cas_source_validate(tx, (root,), scratch_parent=directory)
                core.cas_source_validate(tx, ())
                self.assertEqual(core.txn_stats(tx), before)
                with self.assertRaises(core.Error): core.cas_source_validate(tx, (root, root))
                with self.assertRaises(core.Error): core.cas_source_validate(tx, (bytes(16),))
                for roots in ([root], (b"short",), (True,)):
                    with self.assertRaises((TypeError, ValueError)): core.cas_source_validate(tx, roots)
                with self.assertRaises(ValueError): core.cas_source_validate(tx, (root,), "x\0y")
            finally: core.txn_abort(tx)
            tx = core.txn_begin(repo, core.TXN_WRITE)
            try:
                with self.assertRaises(core.Error): core.cas_source_validate(tx, ())
                core.txn_commit(tx)
            finally: core.txn_abort(tx)
            with self.assertRaises(core.Error): core.cas_source_validate(tx, ())
            core.repo_close(repo)

    def test_publication_pack_enumeration_created_paths_and_repository_lifetime(self):
        for created in (True, False):
            with self.subTest(created=created), TemporaryDirectory() as tmp:
                directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
                data = directory / "data"; data.mkdir()
                snapshot = self.open()
                publication = core.cas_publication_open(snapshot, encoded(intent(root.hex())), repo,
                    data, directory / "cache", directory, 8 << 20, 10)
                core.cas_snapshot_close(snapshot)
                try:
                    with self.assertRaises(RuntimeError): core.repo_close(repo)
                    tx = core.txn_begin(repo, core.TXN_READ)
                    try:
                        with self.assertRaises(RuntimeError): core.cas_publication_prepare(publication, lambda *a: None)
                    finally: core.txn_abort(tx)
                    core.cas_publication_prepare(publication, lambda *a: self.fail("empty catalog fetched"))
                    self.assertEqual(core.cas_publication_pack_count(publication), 1)
                    planned, path = core.cas_publication_pack(publication, 0)
                    self.assertIs(type(path), bytes)
                    self.assertEqual(hashlib.sha256(Path(path.decode()).read_bytes()).hexdigest(), planned["sha256"])
                    for index in (True, -1):
                        with self.assertRaises((TypeError, OverflowError)): core.cas_publication_pack(publication, index)
                    with self.assertRaises(core.Error): core.cas_publication_pack(publication, 1)
                    heads, puts, attempts, writes = [], [], [], []
                    def available(packs):
                        heads.append(packs); return tuple(True for _ in packs)
                    def put(value, source):
                        puts.append((value, source)); return created
                    core.cas_publication_stage(publication, planned, path, available, lambda: attempts.append(1), put)
                    self.assertEqual(len(puts), 1)
                    self.assertEqual(len(heads), 0 if created else 1)
                    def publish(etag, payload):
                        writes.append((etag, payload)); return True
                    core.cas_publication_publish(publication, lambda: attempts.append(1), publish, 11)
                    self.assertEqual(len(writes), 1)
                    updated = json.loads(writes[0][1]); self.assertEqual(updated["heads"], {"main": root.hex()})
                    self.assertEqual(updated["receipts"]["op"]["intent"], intent(root.hex()))
                    self.assertEqual(set(updated["packs"]), {planned["sha256"]})
                finally: core.cas_publication_close(publication)
                core.repo_close(repo)

    def test_borrowed_owner_busy_cross_thread_and_release_after_callback_failure(self):
        with TemporaryDirectory() as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            state["heads"].clear(); data = directory / "data"; data.mkdir()
            snapshot = self.open(state)
            plan = core.cas_publication_open(snapshot, encoded(intent(root.hex())), repo, data, None, directory, 8 << 20, 0)
            core.cas_snapshot_close(snapshot)
            marker = LookupError("callback")
            def callback(*args):
                with self.assertRaises(RuntimeError): core.txn_begin(repo, core.TXN_READ)
                with self.assertRaises(RuntimeError): core.repo_schema(repo)
                with self.assertRaises(RuntimeError): core.repo_close(repo)
                with self.assertRaises(RuntimeError): core.cas_publication_close(plan)
                raise marker
            try:
                errors = []
                def foreign():
                    try: core.cas_publication_info(plan)
                    except BaseException as error: errors.append(error)
                thread = Thread(target=foreign); thread.start(); thread.join()
                self.assertEqual(len(errors), 1); self.assertIsInstance(errors[0], RuntimeError)
                with self.assertRaises(LookupError) as caught: core.cas_publication_prepare(plan, callback)
                self.assertIs(caught.exception, marker)
                tx = core.txn_begin(repo, core.TXN_READ); core.txn_abort(tx)
            finally: core.cas_publication_close(plan)
            core.repo_close(repo)

    def test_repack_native_coalescing_preserves_metadata_and_original_etag(self):
        with TemporaryDirectory(prefix="packed-repack-binding-") as tmp:
            directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
            tx = core.txn_begin(repo, core.TXN_WRITE)
            tree = core.object_encode(core.REC_TREE)
            tree_id = core.txn_put_object(tx, core.REC_TREE, tree)
            commit = core.object_encode(core.REC_COMMIT, tree_id, root)
            child = core.txn_put_object(tx, core.REC_COMMIT, commit)
            core.txn_commit(tx); core.repo_close(repo)
            row = (core.REC_COMMIT, child, struct.pack("<HHI16s", core.REC_COMMIT, 0, len(commit), child)+commit)
            extra = encode([row], compressed=True)
            _, _, offset, _, records, chunks = struct.unpack_from("<4sIQQII", extra, len(extra)-32)
            second = dict(sha256=hashlib.sha256(extra).hexdigest(), index_sha256=hashlib.sha256(extra[offset:]).hexdigest(),
                          size=len(extra), index_offset=offset, records=records, chunks=chunks)
            state["packs"][second["sha256"]] = {key: second[key] for key in ("index_sha256", "size", "index_offset", "records")}
            state["tags"]["child"] = child.hex()
            state["receipts"]["op"] = receipt()  # Missing historical root is non-retaining.
            state["receipt_ttl_seconds"] = (1 << 64)-1
            bodies = {pack["sha256"]: body, second["sha256"]: extra}
            calls = []; candidate = []
            def fetch(digest, size, ranged, start, end, path):
                calls.append(("get", ranged)); raw = bodies[digest]
                Path(path).write_bytes(raw[start:end+1] if ranged else raw)
            def put(value, path):
                calls.append(("put", value["sha256"]))
                bodies[value["sha256"]] = Path(path).read_bytes()
                return True
            def publish(etag, raw):
                self.assertEqual(etag, b'"original"'); candidate.append(raw); return True
            snapshot = self.open(state)
            plan = core.cas_repack_open(snapshot, directory / "cache", directory, 8 << 20)
            core.cas_snapshot_close(snapshot)
            try:
                core.cas_repack_apply(plan, fetch, lambda rows: self.fail("fresh HEAD"), lambda: None, put, publish)
                core.cas_repack_finish(plan, True)
                self.assertEqual(core.cas_repack_info(plan), dict(kept_packs=0, replaced_packs=2, new_packs=1,
                    attempted=True, published=True, unknown=False, terminal=True, closed=True))
                self.assertEqual(len(candidate), 1)
                updated = json.loads(candidate[0])
                self.assertEqual({k: v for k, v in updated.items() if k != "packs"},
                                 {k: v for k, v in state.items() if k != "packs"})
                self.assertEqual(len(updated["packs"]), 1)
                verified = self.open(updated)
                try: core.cas_snapshot_validate(verified, True, fetch, directory, 8 << 20)
                finally: core.cas_snapshot_close(verified)
            finally: core.cas_repack_close(plan)
            snapshot = self.open(updated)
            plan = core.cas_repack_open(snapshot, directory / "cache", directory, 8 << 20)
            core.cas_snapshot_close(snapshot)
            try:
                core.cas_repack_apply(plan, fetch, lambda rows: self.fail("noop HEAD"),
                    lambda: self.fail("noop attempt"), lambda *a: self.fail("noop PUT"), lambda *a: self.fail("noop CAS"))
                core.cas_repack_finish(plan, True)
                self.assertFalse(core.cas_repack_info(plan)["attempted"])
            finally: core.cas_repack_close(plan)

    def test_repack_conversion_lifetime_callbacks_and_sticky_unknown(self):
        snapshot = self.open()
        for cache, parent, size in (("bad\0cache", None, 0), (None, "bad\0scratch", 0), (None, None, True)):
            with self.assertRaises((TypeError, ValueError)): core.cas_repack_open(snapshot, cache, parent, size)
        with self.assertRaises(core.Error): core.cas_repack_open(snapshot, None, None, 1)
        plan = core.cas_repack_open(snapshot, None, None, 8 << 20)
        core.cas_snapshot_close(snapshot)
        try:
            with self.assertRaises(TypeError): core.cas_repack_finish(plan, 1)
            with self.assertRaises(TypeError): core.cas_repack_apply(plan, None, None, None, None, None)
            errors = []
            def foreign():
                try: core.cas_repack_info(plan)
                except BaseException as error: errors.append(error)
            thread = Thread(target=foreign); thread.start(); thread.join()
            self.assertEqual(len(errors), 1); self.assertIsInstance(errors[0], RuntimeError)
            core.cas_repack_apply(plan, *([lambda *a: self.fail("empty repack IO")] * 5))
            core.cas_repack_finish(plan, True)
            self.assertEqual(core.cas_repack_info(plan), dict(kept_packs=0, replaced_packs=0, new_packs=0,
                attempted=False, published=False, unknown=False, terminal=True, closed=True))
        finally: core.cas_repack_close(plan)
        core.cas_repack_close(plan)
        with self.assertRaises(RuntimeError): core.cas_repack_info(plan)
        for result in (True, False, ValueError("CAS callback")):
            # A fully-dead catalog still requires one packs-map CAS.
            with TemporaryDirectory() as tmp:
                directory = Path(tmp).resolve(); repo, root, pack, body, state = graph(directory)
                core.repo_close(repo); state["heads"].clear()
                snapshot = self.open(state); plan = core.cas_repack_open(snapshot, None, directory, 8 << 20)
                core.cas_snapshot_close(snapshot)
                def fetch(digest, size, ranged, start, end, path):
                    with self.assertRaises(RuntimeError): core.cas_repack_close(plan)
                    with self.assertRaises(RuntimeError): core.cas_repack_info(plan)
                    Path(path).write_bytes(body[start:end+1] if ranged else body)
                def publish(*args):
                    if isinstance(result, BaseException): raise result
                    return result
                try:
                    if result is True: core.cas_repack_apply(plan, fetch, lambda rows: (), lambda: None, lambda *a: True, publish)
                    elif result is False:
                        with self.assertRaises(core.Error) as caught:
                            core.cas_repack_apply(plan, fetch, lambda rows: (), lambda: None, lambda *a: True, publish)
                        self.assertEqual(caught.exception.args[0], "conflict")
                    else:
                        with self.assertRaises(ValueError) as caught:
                            core.cas_repack_apply(plan, fetch, lambda rows: (), lambda: None, lambda *a: True, publish)
                        self.assertIs(caught.exception, result)
                    with self.assertRaises(core.Error): core.cas_repack_finish(plan, False)
                    self.assertTrue(core.cas_repack_info(plan)["unknown"])
                    with self.assertRaises(core.Error): core.cas_repack_finish(plan, True)
                    self.assertTrue(core.cas_repack_info(plan)["unknown"])
                finally: core.cas_repack_close(plan)

    def test_historical_publication_needs_no_source_payload_or_cache(self):
        state = metadata(); state["receipts"]["op"] = receipt()
        snapshot = self.open(state)
        plan = core.cas_publication_open(snapshot, encoded(intent()), None, None, None, None, 8 << 20, 0)
        core.cas_snapshot_close(snapshot)
        try:
            core.cas_publication_prepare(plan, lambda *a: self.fail("historical payload IO"))
            self.assertTrue(core.cas_publication_info(plan)["historical"])
            self.assertEqual(core.cas_publication_pack_count(plan), 0)
            core.cas_publication_publish(plan, lambda: self.fail("historical attempt"), lambda *a: self.fail("historical CAS"), 1)
        finally: core.cas_publication_close(plan)


def exercise_cycle(fixture):
    raw, selected, target, parent, fetch, noop, cas = fixture
    snapshot = plan = admin = None
    try:
        snapshot = core.cas_snapshot_open(raw, b'"original"', target)
        copied = core.cas_snapshot_info(snapshot)["packs"]
        core.cas_snapshot_validate(snapshot, False, fetch, parent, 8 << 20)
        inspected = core.cas_receipt_inspect(snapshot, b"op")
        core.cas_receipt_list(snapshot)
        core.cas_receipt_lookup(snapshot, selected)
        plan = core.cas_publication_open(snapshot, selected, None, None, None, parent, 8 << 20, 0)
        core.cas_publication_prepare(plan, fetch)
        core.cas_publication_pack_count(plan)
        flags = core.cas_publication_info(plan)
        admin = core.cas_admin_open(snapshot, 2, None, None, 0, None, 1, True)
        core.cas_admin_apply(admin, noop, cas)
        core.cas_admin_finish(admin, True)
        core.cas_admin_info(admin)
        return copied, inspected, flags
    finally:
        if admin is not None: core.cas_admin_close(admin)
        if plan is not None: core.cas_publication_close(plan)
        if snapshot is not None: core.cas_snapshot_close(snapshot)


def sweep_fixture(directory):
    repo, root, pack, body, state = graph(directory)
    core.repo_close(repo)
    selected = intent(root.hex())
    state["receipts"]["op"] = {"created_at": 0, "intent": selected}
    def fetch(digest, size, ranged, start, end, path):
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        try: os.write(fd, body[start:end+1] if ranged else body)
        finally: os.close(fd)
    return encoded(state), encoded(selected), encoded(TARGET), str(directory), fetch, lambda: None, lambda *args: True


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory(prefix="packed-cas-allocation-") as tmp:
        directory = Path(tmp).resolve()
        fixture = sweep_fixture(directory)
        expected = exercise_cycle(fixture)
        failures = 0
        for position in range(384):
            try:
                _testcapi.set_nomemory(position, position+1)
                try: actual = exercise_cycle(fixture)
                finally: _testcapi.remove_mem_hooks()
            except MemoryError:
                failures += 1
            else:
                if actual != expected: raise AssertionError((position, actual))
            if sorted(path.name for path in directory.iterdir()) != ["repo"]:
                raise AssertionError("packed CAS allocation failure leaked owned scratch")
        if not failures: raise AssertionError("allocation sweep injected no failures")
    print(f"packed CAS binding allocation: {failures} injected failures across 384 cycles")


def memory_sweep():
    with TemporaryDirectory(prefix="packed-cas-memory-") as tmp:
        directory = Path(tmp).resolve(); fixture = sweep_fixture(directory)
        for _ in range(16): exercise_cycle(fixture)
        gc.collect(); tracemalloc.start(); before = tracemalloc.get_traced_memory()[0]
        for _ in range(256): exercise_cycle(fixture)
        gc.collect(); after, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        if after-before > 64 << 10: raise AssertionError((before, after, peak))
        if sorted(path.name for path in directory.iterdir()) != ["repo"]:
            raise AssertionError("packed CAS memory cycles leaked owned scratch")
    print(f"packed CAS binding memory: {after-before} retained bytes; peak {peak}")


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-sweep"]: allocation_sweep()
    elif sys.argv[1:] == ["--memory-sweep"]: memory_sweep()
    else: unittest.main()

"""Independent native administration vectors, token parity and binding lifetime."""

import gc
import hashlib
import json
import os
from pathlib import Path
from runpy import run_path
import shutil
import struct
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from daggerml import core, _staging_admin as staging, _state_admin as caller
from daggerml._sync_files import SyncError

HASH = "01" * 32
ID = "01" * 16
INTENT = {"profile": "dml-sync-operation-v1", "version": 1, "action": "push",
          "target": {"backend": "plugin", "label": "admin"}, "operation_id": "admin",
          "updates": [{"kind": "head", "name": "main", "op": "put", "expected": None, "target": ID}],
          "roots": [ID], "pointers": [{"ref_kind": "head", "root": ID,
          "stream_sha256": HASH, "manifest_sha256": HASH}], "stream_sha256": HASH,
          "manifest_sha256": HASH, "local": None}
SIDECAR = ".dml-incremental-sync-v1"
TREE = bytes.fromhex("3d59a6a9e972e506439764c073478164")
PACKED_TREE = bytes.fromhex("444d4c310100050018000000000000000000000000000000")
PIECE = struct.pack("<HHI16s", 5, 0, len(PACKED_TREE), TREE) + PACKED_TREE
PIECE_HASH = hashlib.sha256(PIECE).hexdigest()
MANIFEST = (f"DMLM 1 1 1 88 {'0' * 64}\nroot {'0' * 32}\n"
            f"5 {TREE.hex()} {PIECE_HASH} {len(PIECE)}\n").encode()
MANIFEST_HASH = hashlib.sha256(MANIFEST).hexdigest()


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def fixture(path, populated=True):
    path.mkdir()
    (path / "data.mdb").write_bytes(b"ordinary selection marker, not LMDB")
    if populated:
        for kind, digest, data in (("pieces", PIECE_HASH, PIECE), ("manifests", MANIFEST_HASH, MANIFEST)):
            directory = path / SIDECAR / kind
            directory.mkdir(parents=True, exist_ok=True)
            (directory / digest).write_bytes(data)
    return path


def create_state(path, classification="paused"):
    path.mkdir()
    handle = core.operation_create(path, encoded(INTENT))
    try:
        if classification == "pre_mutation_failed":
            core.operation_pre_mutation_failed(handle)
        if classification in ("outcome_unknown", "acknowledged", "completed"):
            core.operation_bind(handle, HASH.encode())
            core.operation_attempt(handle)
            core.operation_unknown(handle)
        if classification in ("acknowledged", "completed"):
            core.operation_acknowledge(handle)
        if classification == "completed":
            core.operation_complete(handle)
    finally:
        core.operation_close(handle)
    return path


def packed_state(path, *, action="push"):
    encode = run_path(str(Path(__file__).with_name("pack_vectors.py")))["encode"]
    value = json.loads(encoded(INTENT))
    value.update(stream_sha256=None, manifest_sha256=None, pointers=[])
    if action == "fetch":
        receiving = path.parent / ("receiver-"+path.name)
        repo = core.repo_open(receiving, True, 8 << 20); core.repo_close(repo)
        value["action"] = "fetch"
        value["local"] = {"repository": str(receiving),
            "repository_identity": core.operation_path_identity(receiving, True).decode(),
            "remote_name": "origin", "definition": None, "tracking_expected": [
                {key: value["updates"][0][key] for key in ("kind", "name", "expected")}], "owned_directory": None}
    path.mkdir()
    handle = core.operation_create(path, encoded(value))
    raw_intent = core.operation_intent(handle)
    core.operation_pre_mutation_failed(handle)
    core.operation_close(handle)
    body = encode([(5, TREE, PIECE)], compressed=True)
    _, _, offset, _, records, _ = struct.unpack_from("<4sIQQII", body, len(body)-32)
    digest = hashlib.sha256(body).hexdigest()
    row = dict(sha256=digest, size=len(body), index_offset=offset,
               index_sha256=hashlib.sha256(body[offset:]).hexdigest(), records=records)
    plan = dict(profile="dml-packed-plan-v1", version=1, action=action,
                intent_sha256=hashlib.sha256(raw_intent).hexdigest(), metadata_sha256=HASH, packs=[row])
    data = path / "data"; family = "packs" if action == "push" else "downloads"
    (data / family).mkdir(parents=True)
    (data / family / digest).write_bytes(body)
    (data / "plan.json").write_bytes(encoded(plan))
    return path, plan, body, digest


def identity(path):
    info = path.stat(follow_symlinks=False)
    return [info.st_dev, info.st_ino, info.st_mode, info.st_nlink,
            info.st_size, info.st_mtime_ns, info.st_ctime_ns]


def record(path, base, kind):
    return {"path": path.relative_to(base).as_posix(), "identity": identity(path), "kind": kind,
            "sha256": None if kind == "directory" else hashlib.sha256(path.read_bytes()).hexdigest()}


def token(value):
    return hashlib.sha256(encoded(value)).hexdigest()


class AdminBindingTests(unittest.TestCase):
    def setUp(self):
        self.temporary = TemporaryDirectory(prefix="m24-admin-binding-")
        self.work = Path(self.temporary.name).resolve()

    def tearDown(self):
        self.temporary.cleanup()

    def new_packed_publication(self, path):
        # Envelope loading is payload-free for receipt-first recovery. Only a
        # new publication after receipt absence validates saved artifacts.
        loaded = core.operation_load(path); core.operation_close(loaded)
        raw = (path / "intent.json").read_bytes(); value = json.loads(raw)
        snapshot = core.cas_snapshot_open(None, None, encoded(value["target"]))
        plan = None
        try:
            plan = core.cas_publication_open(snapshot, raw, None, path / "data", None, self.work, 8 << 20, 0)
            core.cas_publication_prepare(plan, lambda *a: self.fail("damaged artifacts reached transport"))
        finally:
            if plan is not None: core.cas_publication_close(plan)
            core.cas_snapshot_close(snapshot)

    def test_packed_closed_plan_payload_integrity_missing_progress_and_cleanup(self):
        path, plan, body, digest = packed_state(self.work / "packed")
        report = caller._inspect(path)
        self.assertTrue(report.cleanup_allowed); self.assertIsNotNone(report.token)
        handle = core.operation_load(path); core.operation_close(handle)
        payload = path / "data" / "packs" / digest
        saved = payload.read_bytes(); payload.unlink()
        # Missing planned payloads are resumable, not corruption or authority
        # to invent an unlisted payload. The plan remains part of the token.
        self.assertIsNotNone(caller._inspect(path).token)
        handle = core.operation_load(path); core.operation_close(handle)
        payload.write_bytes(saved)
        for location in (path / "data" / "interrupted.tmp", payload.with_name("foreign"),
                         path / "data" / "downloads" / digest):
            location.parent.mkdir(exist_ok=True)
            location.write_bytes(b"unrelated bytes never adopted")
            self.assertIsNone(caller._inspect(path).token)
            with self.assertRaises(core.Error): self.new_packed_publication(path)
            self.assertEqual(location.read_bytes(), b"unrelated bytes never adopted")
            location.unlink()
        payload.write_bytes(b"x"+saved[1:])
        self.assertIsNone(caller._inspect(path).token)
        with self.assertRaises(core.Error): self.new_packed_publication(path)
        raw = (path / "intent.json").read_bytes(); value = json.loads(raw)
        state = {"profile": "dml-cas-packed-v1", "version": 1, "heads": {}, "tags": {}, "packs": {},
                 "receipts": {value["operation_id"]: {"created_at": 0, "intent": {**value, "local": None}}}}
        snapshot = core.cas_snapshot_open(encoded(state), b'"history"', encoded(value["target"]))
        historical = core.cas_publication_open(snapshot, raw, None, path / "data", None, self.work, 8 << 20, 0)
        try:
            core.cas_publication_prepare(historical, lambda *a: self.fail("historical pack IO"))
            self.assertTrue(core.cas_publication_info(historical)["historical"])
        finally: core.cas_publication_close(historical); core.cas_snapshot_close(snapshot)
        payload.write_bytes(saved)
        report = caller._inspect(path)
        removed = caller._cleanup(path, report.token)
        self.assertEqual(removed.removed_states, 1)
        self.assertFalse(path.exists())

    def test_packed_fetch_downloads_are_plan_bound_and_reject_push_payloads(self):
        path, plan, body, digest = packed_state(self.work / "fetch-plan", action="fetch")
        self.assertIsNotNone(caller._inspect(path).token)
        handle = core.operation_load(path); core.operation_close(handle)
        packs = path / "data" / "packs"; packs.mkdir()
        (packs / digest).write_bytes(body)
        self.assertIsNone(caller._inspect(path).token)
        loaded = core.operation_load(path); core.operation_close(loaded)
        self.assertEqual((path / "data" / "downloads" / digest).read_bytes(), body)

    def test_packed_plan_is_strict_bound_to_intent_and_no_follow(self):
        import copy
        path, plan, body, digest = packed_state(self.work / "strict-packed")
        file = path / "data" / "plan.json"
        mutations = [lambda p: p.update(unknown=None), lambda p: p.update(intent_sha256="0"*64),
            lambda p: p.update(profile="other"), lambda p: p.update(version=True),
            lambda p: p.update(action="fetch"), lambda p: p.update(metadata_sha256="F"*64),
            lambda p: p["packs"].append(copy.deepcopy(p["packs"][0])),
            lambda p: p["packs"][0].update(size=len(body)+1),
            lambda p: p["packs"][0].update(index_sha256="0"*64),
            lambda p: p["packs"][0].update(index_offset=11),
            lambda p: p["packs"][0].update(records=True)]
        for mutate in mutations:
            value = copy.deepcopy(plan); mutate(value); file.write_bytes(encoded(value))
            with self.subTest(value=value):
                self.assertIsNone(caller._inspect(path).token)
                with self.assertRaises(core.Error): self.new_packed_publication(path)
        file.write_bytes(encoded(plan))
        # A metadata-only hash edit is a freshness trigger, not a keyed seal.
        value = copy.deepcopy(plan); value["metadata_sha256"] = "0"*64; file.write_bytes(encoded(value))
        self.assertIsNotNone(caller._inspect(path).token)
        file.write_bytes(encoded(plan))
        payload = path / "data" / "packs" / digest
        outside = self.work / "outside"; outside.write_bytes(body)
        if os.name != "nt":
            payload.unlink(); payload.symlink_to(outside)
            self.assertIsNone(caller._inspect(path).token)
            with self.assertRaises(core.Error): self.new_packed_publication(path)
            payload.unlink(); os.link(outside, payload)
            self.assertIsNone(caller._inspect(path).token)
            with self.assertRaises(core.Error): self.new_packed_publication(path)
            payload.unlink(); payload.write_bytes(body)
        self.assertEqual(outside.read_bytes(), body)

    def test_packed_plan_uses_one_mib_bound_not_marker_bound(self):
        path, plan, body, digest = packed_state(self.work / "plan-cap")
        (path / "data" / "packs" / digest).unlink()
        plan["packs"] = []
        row = dict(sha256="0"*64, size=200, index_offset=32, index_sha256=HASH, records=1)
        limit = 1 << 20
        count = (limit-len(encoded(plan))+1)//(len(encoded(row))+1)
        plan["packs"] = [{**row, "sha256": f"{i:064x}"} for i in range(count)]
        remainder = limit-len(encoded(plan))
        for row in plan["packs"]:
            extra = min(6, remainder); row["records"] = 10**extra; remainder -= extra
            if not remainder: break
        raw = encoded(plan); self.assertEqual(len(raw), limit)
        file = path / "data" / "plan.json"; file.write_bytes(raw)
        self.assertIsNotNone(caller._inspect(path).token)
        handle = core.operation_load(path); core.operation_close(handle)
        file.write_bytes(raw+b" ")
        self.assertIsNone(caller._inspect(path).token)
        with self.assertRaises(core.Error): self.new_packed_publication(path)

    def test_native_staging_report_and_facade_exact_shape(self):
        path = fixture(self.work / "repo")
        raw = core.admin_inspect(path, core.ADMIN_STAGING)
        report = json.loads(raw)
        self.assertEqual(raw, encoded(report))
        self.assertEqual(staging.inspect(path), report)
        self.assertEqual(set(report), {"profile", "path", "present", "pieces", "manifests",
            "temporary", "issues", "cleanup_allowed", "token"})
        self.assertEqual(report["pieces"], {"count": 1, "bytes": len(PIECE)})
        self.assertEqual(report["manifests"], {"count": 1, "bytes": len(MANIFEST)})
        result = staging.cleanup(path, report["token"], True)
        self.assertEqual(result, {"path": str(path / SIDECAR), "removed_files": 2,
            "removed_directories": 0, "removed_bytes": len(PIECE) + len(MANIFEST)})
        self.assertTrue((path / "data.mdb").read_bytes().startswith(b"ordinary"))
        self.assertEqual(list((path / SIDECAR / "pieces").iterdir()), [])

    @unittest.skipIf(os.name == "nt", "POSIX stat representation; native Windows identity reviewed separately")
    def test_independent_staging_token_exact_current_v1_semantics(self):
        path = fixture(self.work / "r\u00e9po")
        root = path / SIDECAR
        records = [record(root, root, "directory")]
        for kind in ("pieces", "manifests"):
            directory = root / kind
            records.append(record(directory, root, "directory"))
            records.extend(record(child, root, kind) for child in directory.iterdir())
        expected = token({"profile": "dml-external-staging-admin-v1", "path": str(root),
            "repository": identity(path)[:3], "present": True,
            "entries": sorted(records, key=lambda row: row["path"])})
        self.assertEqual(staging.inspect(path)["token"], expected)
        absent = fixture(self.work / "absent", False)
        expected = token({"profile": "dml-external-staging-admin-v1", "path": str(absent / SIDECAR),
            "repository": identity(absent)[:3], "present": False, "entries": []})
        self.assertEqual(staging.inspect(absent)["token"], expected)

    @unittest.skipIf(os.name == "nt", "POSIX stat representation; native Windows identity reviewed separately")
    def test_independent_caller_token_exact_current_v1_semantics(self):
        path = create_state(self.work / "state")
        records = [record(path, path, "directory")]
        records.extend(record(child, path, "metadata") for child in path.iterdir())
        expected = token({"profile": "dml-caller-state-admin-v1", "path": str(path),
                          "entries": sorted(records, key=lambda row: row["path"])})
        self.assertEqual(caller._inspect(path).token, expected)

    def test_caller_classifications_guarded_cleanup_and_no_endpoint_or_lmdb(self):
        for value in ("paused", "pre_mutation_failed", "outcome_unknown", "acknowledged", "completed"):
            with self.subTest(classification=value):
                path = create_state(self.work / value, value)
                with patch.object(core, "repo_open", side_effect=AssertionError("LMDB opened")), \
                     patch.object(core, "repo_open_readonly", side_effect=AssertionError("LMDB opened")):
                    report = caller._inspect(path)
                    self.assertEqual(report.entries[0].classification, "paused" if value == "acknowledged" else value)
                    unresolved = value in ("paused", "outcome_unknown", "acknowledged")
                    self.assertEqual(report.cleanup_allowed, not unresolved)
                    if unresolved:
                        with self.assertRaises(SyncError) as error:
                            caller._cleanup(path, report.token)
                        self.assertEqual(error.exception.status, "invalid_state")
                    removed = caller._cleanup(path, report.token, unresolved)
                self.assertEqual(removed.removed_states, 1)
                self.assertGreaterEqual(removed.removed_files, 3)
                self.assertFalse(path.exists())

    def test_stale_tokens_copied_replaced_paths_and_unknown_entries_fail_closed(self):
        path = create_state(self.work / "state")
        original = caller._inspect(path).token
        copied = self.work / "copied"
        shutil.copytree(path, copied)
        self.assertIsNone(caller._inspect(copied).token)
        artifact = path / "seal.json"
        info = artifact.stat()
        os.utime(artifact, ns=(info.st_atime_ns, info.st_mtime_ns + 1000000000))
        with self.assertRaises(SyncError) as error:
            caller._cleanup(path, original, True)
        self.assertEqual(error.exception.status, "invalid_state")
        (path / "unknown").mkdir()
        (path / "unknown" / "opaque").write_bytes(b"preserve")
        self.assertIsNone(caller._inspect(path).token)
        with self.assertRaises(SyncError):
            caller._cleanup(path, original, True)
        self.assertEqual((path / "unknown" / "opaque").read_bytes(), b"preserve")
        repo = fixture(self.work / "repo")
        inspected = staging.inspect(repo)
        piece = repo / SIDECAR / "pieces" / PIECE_HASH
        old = piece.with_name("saved")
        piece.rename(old)
        piece.write_bytes(PIECE)
        old.unlink()
        with self.assertRaises(SyncError):
            staging.cleanup(repo, inspected["token"], True)
        self.assertTrue(piece.exists())

    def test_captured_repository_identity_and_caller_recovery_remain_protected(self):
        repo = fixture(self.work / "repo")
        state = self.work / "caller-state"
        state.mkdir()
        value = json.loads(encoded(INTENT))
        value["local"] = {"repository": str(repo),
            "repository_identity": core.operation_path_identity(repo, True).decode("ascii"),
            "remote_name": None, "definition": None,
            "tracking_expected": [{"kind": "head", "name": "main", "expected": None}],
            "owned_directory": {"path": str(state),
                "identity": core.operation_path_identity(state).decode("ascii")}}
        operation = core.operation_create(state, encoded(value))
        core.operation_close(operation)
        saved = {p.name: p.read_bytes() for p in state.iterdir()}
        token_value = staging.inspect(repo)["token"]
        staging.cleanup(repo, token_value, True)
        self.assertEqual(saved, {p.name: p.read_bytes() for p in state.iterdir()})
        self.assertIsNotNone(caller._inspect(state).token)
        marker = repo / "data.mdb"
        marker.rename(repo / "original.mdb")
        marker.write_bytes(b"replaced, not the captured repository")
        self.assertIsNone(caller._inspect(state).token)
        marker.unlink()
        # A missing local repository is allowed by saved-operation offline load.
        self.assertIsNotNone(caller._inspect(state).token)

    def test_links_hardlinks_unknown_opaque_and_native_scratch_grammar(self):
        repo = fixture(self.work / "repo")
        root = repo / SIDECAR
        capture = root / ".capture-abcdefgh"
        nested = capture / ".dml-export-AbCd12"
        nested.mkdir(parents=True)
        (nested / "index").write_bytes(b"native scratch, not repository")
        report = staging.inspect(repo)
        self.assertTrue(report["cleanup_allowed"])
        self.assertEqual(report["temporary"], {"files": 1, "directories": 2,
            "bytes": 30, "paths": [".capture-abcdefgh"]})
        outside = self.work / "outside"
        outside.write_bytes(b"preserve")
        unknown = root / "opaque"
        unknown.mkdir()
        try:
            (unknown / "nested-link").symlink_to(outside)
        except (OSError, NotImplementedError):
            pass
        self.assertEqual(staging.inspect(repo)["issues"], [{"path": "opaque", "reason": "unexpected"}])
        shutil.rmtree(unknown)
        linked = root / "pieces" / ".incoming-abcdefgh"
        try:
            os.link(outside, linked)
        except OSError:
            self.skipTest("hardlink creation unavailable")
        self.assertIn({"path": "pieces/.incoming-abcdefgh", "reason": "hardlink"}, staging.inspect(repo)["issues"])
        linked.unlink()
        try:
            linked.symlink_to(outside)
        except (OSError, NotImplementedError):
            pass
        else:
            self.assertIn({"path": "pieces/.incoming-abcdefgh", "reason": "symlink"}, staging.inspect(repo)["issues"])
            linked.unlink()
        self.assertEqual(outside.read_bytes(), b"preserve")

    def test_projection_allocation_failure_keeps_native_primary_and_exact_subset(self):
        primary = core.Error("storage_error", 5, "primary unlink failure")
        primary.cleanup_result = struct.pack("<QQQQ?", 0, 1, 0, 7, True)
        primary.cleanup_plan = b'{"directories":[],"files":["first","second"]}'
        def failed():
            raise primary
        with patch.object(staging.json, "loads", side_effect=MemoryError), self.assertRaises(core.Error) as caught:
            staging._native(failed)
        self.assertIs(caught.exception, primary)
        self.assertEqual(staging._counts(primary.cleanup_result)["removed_files"], 1)
        self.assertEqual(primary.cleanup_plan, b'{"directories":[],"files":["first","second"]}')

    @unittest.skipUnless(os.name == "nt", "Windows lexical path spelling regression")
    def test_windows_alternate_case_and_trailing_separator_report_spelling(self):
        repo = fixture(self.work / "MixedCaseRepository")
        alternate = str(repo).swapcase() + os.sep
        if not Path(alternate).exists():
            self.skipTest("test filesystem uses case-sensitive Windows directories")
        report = staging.inspect(alternate)
        expected = str(Path(os.path.abspath(alternate)) / SIDECAR)
        self.assertEqual(report["path"], expected)
        self.assertNotEqual(report["token"], staging.inspect(repo)["token"])
        removed = staging.cleanup(alternate, report["token"], True)
        self.assertEqual(removed["path"], expected)
        self.assertEqual(removed["removed_files"], 2)

    def test_invalid_binding_arguments_do_not_mutate(self):
        repo = fixture(self.work / "repo")
        report = staging.inspect(repo)
        for args in ((None, 0), (7, 0), ("bad\0path", 0), (repo, -1)):
            with self.subTest(args=args), self.assertRaises((TypeError, ValueError)):
                core.admin_inspect(*args)
        for expected, quiescent, unresolved in (("bad", True, False), (report["token"], 1, False),
                (report["token"], True, 0), (None, True, False),
                (report["token"].encode("ascii"), True, False)):
            with self.subTest(expected=expected), self.assertRaises((TypeError, ValueError, core.Error)):
                core.admin_cleanup(repo, core.ADMIN_STAGING, expected, quiescent, unresolved)
        self.assertEqual(staging.inspect(repo), report)


def allocation_sweep():
    import _testcapi
    with TemporaryDirectory(prefix="m24-admin-allocation-") as directory:
        work = Path(directory).resolve()
        repo = fixture(work / "repo")
        repo = str(repo)
        expected = core.admin_inspect(repo, core.ADMIN_STAGING)
        failures = 0
        for position in range(160):
            result = None
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = core.admin_inspect(repo, core.ADMIN_STAGING)
            except MemoryError:
                failures += 1
            finally:
                _testcapi.remove_mem_hooks()
            assert result is None or result == expected
        assert failures
        cleanup_failures = 0
        for position in range(192):
            fresh = fixture(work / f"cleanup-{position}")
            token_value = json.loads(core.admin_inspect(fresh, core.ADMIN_STAGING))["token"]
            fresh_path = str(fresh)
            result = None
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = core.admin_cleanup(fresh_path, core.ADMIN_STAGING, token_value, True, False)
            except MemoryError:
                cleanup_failures += 1
            finally:
                _testcapi.remove_mem_hooks()
            remaining = list((fresh / SIDECAR / "pieces").iterdir())
            if result is None:
                assert remaining, "host OOM lost a mutation result"
            else:
                assert not remaining and staging._counts(result[1])["removed_files"] == 2
        assert cleanup_failures
        rejected = 0
        stale = "0" * 64
        for position in range(192):
            captured = None
            _testcapi.set_nomemory(position, position + 1)
            try:
                core.admin_cleanup(repo, core.ADMIN_STAGING, stale, True, False)
            except MemoryError:
                pass  # All host allocation failures before mutation leave files intact.
            except core.Error as error:
                captured = error
            else:
                raise AssertionError("stale token accepted")
            finally:
                _testcapi.remove_mem_hooks()
            if captured is not None:
                rejected += 1
                assert staging._counts(captured.cleanup_result)["removed_files"] == 0
                assert json.loads(captured.cleanup_plan)["files"]
                # The primary native CONFLICT survives even fallback diagnostic OOM.
                assert struct.unpack_from("=i", captured.admin_native_error)[0] == 4
            assert core.admin_inspect(repo, core.ADMIN_STAGING) == expected
        assert rejected
        print(f"admin binding allocation: {failures} inspect + {cleanup_failures} cleanup pre-mutation failures; "
              f"{rejected} rejected cleanups retained exact native failure/plan/subset; recovery passed")


def memory_sweep():
    import tracemalloc
    with TemporaryDirectory(prefix="m24-admin-memory-") as directory:
        work = Path(directory).resolve()
        repo = fixture(work / "repo")
        state = create_state(work / "state")
        expected = core.admin_inspect(repo, core.ADMIN_STAGING)
        saved = core.admin_inspect(state, core.ADMIN_CALLER_STATE)
        def exercise():
            for _ in range(300):
                assert core.admin_inspect(repo, core.ADMIN_STAGING) == expected
                assert core.admin_inspect(state, core.ADMIN_CALLER_STATE) == saved
                for kind, path in ((core.ADMIN_STAGING, repo), (core.ADMIN_CALLER_STATE, state)):
                    try:
                        core.admin_cleanup(path, kind, "0" * 64, True, True)
                    except core.Error:
                        pass
                    else:
                        raise AssertionError("stale guard accepted")
        exercise(); gc.collect(); tracemalloc.start(); exercise(); gc.collect()
        before = tracemalloc.get_traced_memory()[0]
        for _ in range(3):
            exercise(); gc.collect()
        after, peak = tracemalloc.get_traced_memory(); tracemalloc.stop()
        assert after - before <= 4096, (before, after, peak)
        print(f"admin binding memory: retained delta {after-before} bytes; peak {peak} bytes; 6000 scoped native calls")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

"""Checked native dependency/name boundary and production-consumer parity.

Packed fixtures below deliberately use an independent byte codec. They must not
learn dependency expectations or malformed payloads from production decoders.
"""

import argparse
import gc
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

import daggerml as dml
sys.path.insert(0, str(Path(__file__).resolve().parent))
import builtin_fixtures
from daggerml import builtin, cli, core, remotes
from daggerml import _porcelain, _porcelain_nodes, _record_stream, _sync_files
from daggerml._incremental_sync import _validate_builtin_target


A, B, C = (bytes([number]) * 16 for number in (1, 2, 3))


def record(kind, body):
    return struct.pack("<4sHHIII", b"DML1", 1, kind, 20 + len(body), 0, 0) + body


def datum(kind, payload):
    return record(2, struct.pack("<IQQ", kind, len(payload), 40) + payload)


def named(name, identifier):
    return struct.pack("<I", len(name)) + name + identifier


def fixtures():
    scalar_values = ((1, b"", None), (2, b"\x01", True), (3, struct.pack("<q", -4), -4),
                     (4, struct.pack("<d", 1.25), 1.25), (5, b"\x00bytes", b"\x00bytes"),
                     (6, "caf\u00e9".encode(), "caf\u00e9".encode()),
                     (7, b"dml://fixture/value", b"dml://fixture/value"))
    for kind, payload, value in scalar_values:
        yield datum(kind, payload), (), core.datum_encode(kind, value)
    for kind in (8, 9, 10):
        yield datum(kind, struct.pack("<I", 0)), (), core.datum_encode(kind, ())
    for kind, members, expected in (
        (8, (B, A, B), (B, A, B)),
        (9, (A, B, C), (A, B, C)),
        (10, ((A, C), (B, C)), (A, C, B, C)),
    ):
        payload = b"".join(key + value for key, value in members) if kind == 10 else b"".join(members)
        packed = datum(kind, struct.pack("<I", len(members)) + payload)
        yield packed, tuple((2, identifier) for identifier in expected), core.datum_encode(kind, members)
    yield datum(11, A), ((2, A),), core.datum_encode(11, A)
    for node_kind, target_kind in ((1, 2), (2, 4), (3, 2)):
        packed = record(3, struct.pack("<I", node_kind) + A)
        yield packed, ((target_kind, A),), core.object_encode(3, node_kind, A)
    yield record(4, A + struct.pack("<I", 0)), ((3, A),), core.object_encode(4, A)
    packed = record(4, A + struct.pack("<I", 2) + named(b"a", A) + named(b"z", B))
    yield packed, ((3, A), (3, A), (3, B)), core.object_encode(4, A, b"z", B, b"a", A)
    yield record(5, struct.pack("<I", 0)), (), core.object_encode(5)
    packed = record(5, struct.pack("<I", 2) + named(b"a", A) + named(b"z", A))
    yield packed, ((4, A), (4, A)), core.object_encode(5, b"z", A, b"a", A)
    for parents in ((), (B,), (C, B)):
        packed = record(6, A + struct.pack("<I", len(parents)) + b"".join(parents))
        yield packed, ((5, A), *((6, parent) for parent in parents)), core.object_encode(6, A, *parents)


class NativePrimitivesTest(unittest.TestCase):
    def test_independent_fixtures_and_native_encoder_parity(self):
        for packed, expected, encoded in fixtures():
            with self.subTest(kind=packed[6:8], size=len(packed)):
                self.assertEqual(encoded, packed)
                self.assertEqual(core.record_dependencies(packed), expected)
                self.assertIs(type(core.record_dependencies(packed)), tuple)

    def test_every_truncation_boundary_preserves_decoder_status(self):
        for packed, _, _ in fixtures():
            decoder = core.datum_decode if packed[6] == 2 else core.object_decode
            for length in range(len(packed)):
                for fix_length in (False, True):
                    shortened = packed[:length]
                    if fix_length and length >= 20:
                        shortened = shortened[:8] + struct.pack("<I", length) + shortened[12:]
                    with self.subTest(kind=packed[6], length=length, fix_length=fix_length):
                        with self.assertRaises(core.Error) as existing:
                            decoder(shortened)
                        with self.assertRaises(core.Error) as checked:
                            core.record_dependencies(shortened)
                        self.assertEqual(checked.exception.args[0], existing.exception.args[0])

    def test_malformed_full_payloads_fail_before_returning_any_result(self):
        cases = (
            (record(1, struct.pack("<I", 1)), "invalid_kind"),
            *((record(kind, b""), "invalid_kind") for kind in (0, 7, 8, 9, 10, 11, 65535)),
            (record(3, struct.pack("<I", 99) + A), "invalid_kind"),
            (datum(6, b"\xff"), "invalid_utf8"),
            (datum(6, "e\u0301".encode()), "invalid_payload"),
            (datum(9, struct.pack("<I", 2) + B + A), "invalid_payload"),
            (datum(10, struct.pack("<I", 2) + B + C + A + C), "invalid_payload"),
            (record(4, A + struct.pack("<I", 1) + named(b"bad\0name", B)), "invalid_payload"),
            (record(4, A + struct.pack("<I", 2) + named(b"z", B) + named(b"a", C)), "invalid_payload"),
            (record(6, A + struct.pack("<I", 2) + B + B), "invalid_payload"),
            (record(6, A + struct.pack("<I", 0xffffffff)), "invalid_bounds"),
            (record(2, struct.pack("<IQQ", 8, 0xffffffffffffffff, 40)), "invalid_bounds"),
            (record(2, struct.pack("<IQQ", 8, 4, 40) + struct.pack("<I", 0xffffffff)), "invalid_bounds"),
        )
        for packed, status in cases:
            with self.subTest(status=status, packed=packed.hex()):
                with self.assertRaises(core.Error) as caught:
                    core.record_dependencies(packed)
                self.assertEqual(caught.exception.args[0], status)
        packed = record(3, struct.pack("<I", 1) + A)
        for altered in (b"BAD!" + packed[4:], packed[:8] + b"\xff" * 4 + packed[12:], packed + b"x"):
            with self.assertRaises(core.Error) as caught:
                core.record_dependencies(altered)
            self.assertEqual(caught.exception.args[0], "invalid_header")

    def test_record_constants_and_current_schema(self):
        self.assertEqual({name: getattr(core, name) for name in dir(core) if name.startswith("REC_")},
                         {"REC_DATUM": 2, "REC_NODE": 3, "REC_DAG": 4, "REC_TREE": 5, "REC_COMMIT": 6})
        with tempfile.TemporaryDirectory() as directory:
            repo = core.repo_open(str(Path(directory) / "repo"), True)
            try:
                self.assertEqual(core.repo_schema(repo), 1)
            finally:
                core.repo_close(repo)

    def test_wrong_host_types_and_copied_result_lifetime(self):
        for wrong in (None, "name", bytearray(b"name"), memoryview(b"name"), 3):
            for function in (core.name_validate, core.record_dependencies):
                with self.subTest(function=function.__name__, wrong=type(wrong)):
                    with self.assertRaises(TypeError):
                        function(wrong)
        packed = datum(8, struct.pack("<I", 3) + B + A + B)
        result = core.record_dependencies(packed)
        del packed
        gc.collect()
        self.assertEqual(result, ((2, B), (2, A), (2, B)))
        self.assertTrue(all(type(identifier) is bytes for _, identifier in result))

    def test_large_member_and_parent_counts_are_iterative(self):
        members = (A,) * 65536
        self.assertEqual(core.record_dependencies(datum(8, struct.pack("<I", len(members)) + b"".join(members))),
                         ((2, A),) * len(members))
        parents = tuple(number.to_bytes(16, "little") for number in range(1024))
        packed = record(6, A + struct.pack("<I", len(parents)) + b"".join(parents))
        self.assertEqual(core.record_dependencies(packed), ((5, A), *((6, parent) for parent in parents)))

    def test_name_profile_and_consumer_error_conversion(self):
        valid = ("A", "0", "a._-Z9", "a" * 128)
        invalid = ("", "a" * 129, ".a", "_a", "-a", "a/b", "a\n", "a\0b", "caf\u00e9", "\ud800")
        consumers = ((_porcelain._name, dml.InvalidArgumentError),
                     (_porcelain_nodes._name, dml.InvalidArgumentError),
                     (_sync_files.checked_name, _sync_files.SyncError),
                     (cli._name, argparse.ArgumentTypeError))
        for name in valid:
            self.assertIsNone(core.name_validate(name.encode()))
            self.assertEqual(remotes._name(name.encode()), name.encode())
            for function, _ in consumers:
                self.assertIn(function(name), (name, name.encode()))
        for name in invalid:
            for function, exception in consumers:
                with self.subTest(name=repr(name), function=function.__module__):
                    with self.assertRaises(exception):
                        function(name)
            data = name.encode("utf-8", errors="surrogatepass")
            with self.assertRaises(core.Error) as caught:
                core.name_validate(data)
            self.assertEqual(caught.exception.args[0], "invalid_argument")
            with self.assertRaises(_sync_files.SyncError):
                remotes._name(data)
        for function, exception in consumers[:3]:
            with self.assertRaises(exception):
                function(b"bytes-not-text")
        with self.assertRaises(_sync_files.SyncError):
            remotes._name("text-not-bytes")

    def test_stream_consumer_uses_native_snapshot_export_only(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "stream"
            with patch.object(core, "txn_begin", return_value="snapshot") as begin, \
                 patch.object(core, "txn_abort") as abort, \
                 patch.object(core, "txn_export_file", return_value={"roots": (A,)}) as export, \
                 patch.object(core, "txn_export_record_file", side_effect=AssertionError("Python traversal")), \
                 patch.object(core, "object_decode", side_effect=AssertionError("Python decoding")):
                self.assertEqual(_record_stream.export_stream("repository", None, path, b"main"), A)
            begin.assert_called_once_with("repository", core.TXN_READ)
            export.assert_called_once_with("snapshot", path, path.parent, (),
                                           ((core.REF_HEAD, b"main", None),), False)
            abort.assert_called_once_with("snapshot")

    def test_s3_name_components_do_not_weaken_other_target_rules(self):
        target = {"backend": "s3", "bucket": "valid-bucket", "prefix": "a.b/c_d-0", "region": "us-east-1"}
        self.assertEqual(_validate_builtin_target(target), target)
        for key, value in (("prefix", "a//b"), ("prefix", "a/" + "b" * 129),
                           ("prefix", "a/\u00e9"), ("bucket", "INVALID"), ("region", "bad_region")):
            with self.assertRaises(_sync_files.SyncError):
                _validate_builtin_target({**target, key: value})
        with self.assertRaises(_sync_files.SyncError):
            remotes.canonical_target(b"\xff", {})

    def test_byte_api_rejections_leave_writer_usable(self):
        with tempfile.TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            with repo._transaction(write=True) as tx:
                before = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, 1))
                with self.assertRaises(core.Error):
                    core.record_dependencies(b"malformed")
                with self.assertRaises(core.Error):
                    core.name_validate(b"invalid/name")
                self.assertEqual(core.record_dependencies(core.datum_encode(core.DATUM_NULL, None)), ())
                self.assertIsNone(core.name_validate(b"valid-name"))
                after = core.txn_put_datum(tx, core.datum_encode(core.DATUM_I64, 2))
            with repo._transaction() as tx:
                self.assertEqual(core.txn_get_datum(tx, before), core.datum_encode(core.DATUM_I64, 1))
                self.assertEqual(core.txn_get_datum(tx, after), core.datum_encode(core.DATUM_I64, 2))

    def test_builtin_lookup_remains_scoped_and_profiles_remain_strict(self):
        with tempfile.TemporaryDirectory() as directory, dml.open(Path(directory) / "repo", create=True) as repo:
            with repo._transaction(write=True) as tx:
                first = builtin_fixtures._put_literal(tx, core.DATUM_I64, 1)
                second = builtin_fixtures._put_literal(tx, core.DATUM_I64, 2)
                left = builtin_fixtures._put_object(tx, core.REC_DAG, first, b"same", first)
                right = builtin_fixtures._put_object(tx, core.REC_DAG, second, b"same", second)
                with patch.object(core, "object_view_binding", side_effect=AssertionError("reconstructed lookup")):
                    self.assertEqual(builtin_fixtures._lookup(tx, left, b"same"), first)
                    self.assertEqual(builtin_fixtures._lookup(tx, right, b"same"), second)
                    with self.assertRaises(builtin.BuiltinError):
                        builtin_fixtures._lookup(tx, left, b"missing")
                    binding = builtin.put_binding(tx, b"dml://source/builtin/map/get/v1")
                    self.assertEqual(builtin.inspect_binding(tx, binding).source_uri,
                                     b"dml://source/builtin/map/get/v1")
                    malformed = builtin_fixtures._record(tx, builtin.BINDING_ROLE, fields=((b"extra", first),))
                    with self.assertRaises(builtin.BuiltinError):
                        builtin.inspect_binding(tx, malformed)


class NativeProfilesTest(unittest.TestCase):
    """Independent profile bytes exercise the installed binding's copied surface."""

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.repo = core.repo_open(str(Path(self.directory.name) / "repo"), True)
        self._repo_closed = False
        self.addCleanup(self.close_repo)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        try:
            self.scalar = datum(3, struct.pack("<q", 7))
            scalar_id = core.txn_put_datum(tx, self.scalar)
            self.literal = self.put_node(tx, 1, scalar_id)
            payload = core.txn_put_datum(tx, datum(8, struct.pack("<I", 0)))
            error_id = core.txn_put_datum(tx, datum(11, payload))
            self.failed = self.put_node(tx, 3, error_id)
            self.error_data = self.put_node(tx, 1, error_id)
            packed = datum(8, struct.pack("<I", 2) + scalar_id + error_id)
            self.collection_id = core.txn_put_datum(tx, packed)
            self.collection = self.put_node(tx, 1, self.collection_id)
            role_id = core.txn_put_datum(tx, datum(6, b"dml-porcelain-list-v1"))
            role = self.put_node(tx, 1, role_id)
            bindings = ((b"member.0", self.literal), (b"member.1", self.failed),
                        (b"role", role), (b"value", self.collection))
            self.profile = self.put_dag(tx, self.collection, bindings)
            self.ordinary = self.put_dag(tx, self.collection, (*bindings, (b"extra", self.literal)))
            self.nested = self.put_node(tx, 2, self.profile)
            wip_role_id = core.txn_put_datum(tx, datum(6, b"dml-porcelain-wip-v1"))
            wip_role = self.put_node(tx, 1, wip_role_id)
            null_id = core.txn_put_datum(tx, datum(1, b""))
            null = self.put_node(tx, 1, null_id)
            self.wip = self.put_dag(tx, null, ((b"role", wip_role), (b"value", null)))
            unfinished = self.put_node(tx, 2, self.wip)
            container_id = core.txn_put_datum(tx, datum(8, struct.pack("<I", 1) + null_id))
            container = self.put_node(tx, 1, container_id)
            self.incomplete_profile = self.put_dag(tx, container,
                ((b"role", role), (b"value", container), (b"member.0", unfinished)))
            core.txn_commit(tx)
        finally:
            core.txn_abort(tx)
        self.tx = core.txn_begin(self.repo, core.TXN_READ)
        self.addCleanup(core.txn_abort, self.tx)

    def close_repo(self):
        if not self._repo_closed:
            core.repo_close(self.repo)
            self._repo_closed = True

    @staticmethod
    def put_node(tx, kind, target):
        return core.txn_put_object(tx, core.REC_NODE, record(3, struct.pack("<I", kind) + target))

    @staticmethod
    def put_dag(tx, root, bindings):
        bindings = sorted(bindings)
        packed = record(4, root + struct.pack("<I", len(bindings)) +
                        b"".join(named(name, node) for name, node in bindings))
        return core.txn_put_object(tx, core.REC_DAG, packed)

    def test_classification_exactness_and_failed_data_distinction(self):
        valid = core.profile_recognize(self.tx, self.profile)
        self.assertEqual((valid["classification"], valid["role"]), ("valid", "dml-porcelain-list-v1"))
        self.assertEqual(valid["bindings"]["member.1"], self.failed)
        self.assertEqual(core.profile_recognize(self.tx, self.ordinary)["classification"], "ordinary")
        self.assertEqual(core.profile_resolve(self.tx, core.REC_DAG, self.wip)["classification"], "incomplete")
        failed = core.profile_resolve(self.tx, core.REC_NODE, self.failed)
        literal = core.profile_resolve(self.tx, core.REC_NODE, self.error_data)
        self.assertEqual((failed["classification"], failed["node_kind"]), ("failed", core.NODE_ERROR))
        self.assertEqual(literal["classification"], "ordinary")
        self.assertEqual(literal["datum"], failed["datum"])
        operation = core.profile_operation(self.tx, core.REC_NODE, self.nested)
        self.assertEqual((operation["dag_id"], operation["role"]), (self.profile, valid["role"]))

    def test_wip_classification_survives_provenance_and_exact_member_queries(self):
        key = datum(3, struct.pack("<q", 0))
        direct = core.profile_provenance(self.tx, core.REC_DAG, self.wip, key, False)
        member = core.profile_recognize(self.tx, self.incomplete_profile)
        source = core.profile_provenance(self.tx, core.REC_DAG, self.incomplete_profile, key, False)
        for result in (direct, member, source):
            self.assertEqual(result["classification"], "incomplete")
            self.assertEqual(result["datum"], b"")

    def test_selection_and_failed_provenance_are_read_only(self):
        before = core.txn_stats(self.tx)
        packed = core.txn_get_datum(self.tx, self.collection_id)
        selected, position = core.profile_select(packed, datum(3, struct.pack("<q", -1)), False)
        result = core.profile_provenance(self.tx, core.REC_NODE, self.nested,
                                          datum(3, struct.pack("<q", -1)), False)
        self.assertEqual((result["node_id"], result["node_kind"], result["classification"]),
                         (self.failed, core.NODE_ERROR, "failed"))
        self.assertEqual((selected, position), (result["datum_id"], 1))
        for selector, status in ((datum(2, b"\x01"), "unsupported_profile"),
                                 (datum(3, struct.pack("<q", 2)), "invalid_bounds")):
            with self.assertRaises(core.Error) as caught:
                core.profile_select(packed, selector, False)
            self.assertEqual(caught.exception.args[0], status)
        self.assertEqual(core.txn_stats(self.tx), before)

    def test_copied_results_and_graph_survive_transaction_close(self):
        copied = core.profile_operation(self.tx, core.REC_NODE, self.nested)
        graph = core.profile_datums(self.tx, self.collection_id)
        known = set()
        for identifier, packed in graph:
            self.assertEqual(core.datum_id(packed), identifier)
            self.assertTrue(all(target in known for _, target in core.record_dependencies(packed)))
            known.add(identifier)
        self.assertEqual(graph[-1][0], self.collection_id)
        core.txn_abort(self.tx)
        self.close_repo()
        gc.collect()
        self.assertEqual(copied["bindings"]["member.1"], self.failed)
        self.assertEqual(core.datum_members(graph[-1][1])[0], core.datum_id(self.scalar))
        with self.assertRaises(core.Error) as caught:
            core.profile_resolve(self.tx, core.REC_NODE, self.literal)
        self.assertEqual(caught.exception.args[0], "invalid_argument")

    def test_integer_conversion_cannot_leave_a_dangling_transaction(self):
        class Abort:
            def __index__(inner):
                core.txn_abort(self.tx)
                return core.REC_NODE
        with self.assertRaises(core.Error) as caught:
            core.profile_resolve(self.tx, Abort(), self.literal)
        self.assertEqual(caught.exception.args[0], "invalid_argument")

    def test_binding_types_and_missing_root_diagnostics(self):
        for query in (core.profile_resolve, core.profile_operation):
            with self.assertRaises(ValueError):
                query(self.tx, core.REC_NODE, b"short")
        with self.assertRaises(TypeError):
            core.profile_select(self.scalar, self.scalar, 1)
        with self.assertRaises(core.Error) as damaged:
            core.profile_select(b"malformed", self.scalar, False)
        self.assertEqual(damaged.exception.args[0], "integrity_error")
        self.assertEqual(damaged.exception.cause, "invalid_header")
        self.assertEqual(damaged.exception.stage, "profile.select")
        with self.assertRaises(TypeError):
            core.profile_provenance(self.tx, core.REC_NODE, self.literal, self.scalar, 1)
        with self.assertRaises(core.Error) as caught:
            core.profile_resolve(self.tx, core.REC_NODE, b"m" * 16)
        self.assertEqual(caught.exception.args[0], "not_found")


class GuardedBindingConversionTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.repo = core.repo_open(str(Path(self.directory.name) / "repo"), True)
        self.addCleanup(core.repo_close, self.repo)
        tx = core.txn_begin(self.repo, core.TXN_WRITE)
        tree = core.txn_put_object(tx, core.REC_TREE, record(5, struct.pack("<I", 0)))
        self.root = core.txn_put_object(tx, core.REC_COMMIT, record(6, tree + struct.pack("<I", 0)))
        core.txn_remote_create(tx, b"origin", b"filesystem", b"A")
        core.txn_commit(tx)
        self.tx = core.txn_begin(self.repo, core.TXN_WRITE)
        self.addCleanup(core.txn_abort, self.tx)

    def apply(self, rows):
        core.txn_remote_apply_expected(self.tx, b"origin", (b"filesystem", b"A"),
                                       core.REMOTE_KEEP, None, rows)

    def test_integer_conversion_cannot_invalidate_owned_rows(self):
        rows = []
        class Shrink:
            def __index__(inner):
                rows.clear()
                return core.REF_HEAD
        rows.extend([(Shrink(), b"first", None, core.TRACKING_PUT, self.root),
                     (core.REF_TAG, b"second", None, core.TRACKING_PUT, self.root)])
        self.apply(rows)
        self.assertEqual(rows, [])
        self.assertEqual(core.txn_ref_read_raw(self.tx, core.REF_HEAD, b"origin", b"first"), self.root)
        self.assertEqual(core.txn_ref_read_raw(self.tx, core.REF_TAG, b"origin", b"second"), self.root)

    def test_integer_conversion_can_end_transaction_without_dangling_access(self):
        class Abort:
            def __index__(inner):
                core.txn_abort(self.tx)
                return core.REF_HEAD
        with self.assertRaises(core.Error) as caught:
            self.apply([(Abort(), b"first", None, core.TRACKING_PUT, self.root)])
        self.assertEqual(caught.exception.args[0], "invalid_state")
        tx = core.txn_begin(self.repo, core.TXN_READ)
        try:
            self.assertIsNone(core.txn_ref_read_raw(tx, core.REF_HEAD, b"origin", b"first"))
        finally:
            core.txn_abort(tx)

    def test_prune_conversion_is_bounded_before_opening_writer(self):
        consumed = []
        def pairs():
            for number in range(258):
                consumed.append(number)
                yield ("n%03d" % number).encode(), self.root
        with self.assertRaises(_sync_files.SyncError) as caught:
            remotes._tracking_pairs(pairs())
        self.assertEqual(caught.exception.status, "invalid_bounds")
        self.assertEqual(len(consumed), 257)
        heads = [(('n%03d' % number).encode(), self.root) for number in range(256)]
        with patch.object(remotes, "canonical_target", return_value=b"A"), \
             patch.object(remotes, "_transaction", side_effect=AssertionError("opened writer")):
            with self.assertRaises(_sync_files.SyncError) as caught:
                remotes._replace(None, b"origin", b"filesystem", {}, None, heads, [(b"tag", self.root)])
        self.assertEqual(caught.exception.status, "invalid_bounds")


def allocation_faults():
    """Opt-in CPython test-allocator sweep; no test-only hooks enter the binding."""
    import _testcapi
    packed = datum(8, struct.pack("<I", 64) + A * 64)
    expected = ((2, A),) * 64
    failures = 0
    for position in range(160):
        failed = False
        _testcapi.set_nomemory(position, position + 1)
        try:
            result = core.record_dependencies(packed)
        except MemoryError:
            failed = True
        finally:
            _testcapi.remove_mem_hooks()
        if failed:
            failures += 1
        else:
            assert result == expected
        assert core.record_dependencies(packed) == expected
    assert failures > 0
    print(f"Binding allocation cleanup: {failures} injected failures, recovery passed")
    with tempfile.TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "profile-repo"), True)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        scalar = core.txn_put_datum(tx, datum(3, struct.pack("<q", 7)))
        root = core.txn_put_object(tx, core.REC_NODE, record(3, struct.pack("<I", 1) + scalar))
        sequence = core.txn_put_datum(tx, datum(8, struct.pack("<I", 1) + scalar))
        value = core.txn_put_object(tx, core.REC_NODE, record(3, struct.pack("<I", 1) + sequence))
        role_id = core.txn_put_datum(tx, datum(6, b"dml-porcelain-list-v1"))
        role = core.txn_put_object(tx, core.REC_NODE, record(3, struct.pack("<I", 1) + role_id))
        profile = NativeProfilesTest.put_dag(tx, value,
            ((b"role", role), (b"value", value), (b"member.0", root)))
        core.txn_commit(tx)
        tx = core.txn_begin(repo, core.TXN_READ)
        try:
            queries = ((core.profile_resolve, (tx, core.REC_NODE, root)),
                       (core.profile_recognize, (tx, profile)),
                       (core.profile_operation, (tx, core.REC_DAG, profile)),
                       (core.profile_provenance, (tx, core.REC_DAG, profile,
                                                 datum(3, struct.pack("<q", 0)), False)),
                       (core.profile_datums, (tx, sequence)))
            for query, operands in queries:
                expected = query(*operands)
                failures = 0
                for position in range(160):
                    failed = False
                    _testcapi.set_nomemory(position, position + 1)
                    try:
                        result = query(*operands)
                    except MemoryError:
                        failed = True
                    finally:
                        _testcapi.remove_mem_hooks()
                    if failed:
                        failures += 1
                    else:
                        assert result == expected
                    assert query(*operands) == expected
                assert failures > 0
                print(f"Profile {query.__name__} allocation cleanup: {failures} injected failures, recovery passed")
        finally:
            core.txn_abort(tx)
            core.repo_close(repo)
    with tempfile.TemporaryDirectory() as directory:
        repo = core.repo_open(str(Path(directory) / "repo"), True)
        tx = core.txn_begin(repo, core.TXN_WRITE)
        try:
            rows = [(core.REF_HEAD, ("n%03d" % number).encode(), None, core.TRACKING_KEEP, None)
                    for number in range(64)]
            operands = (tx, b"origin", None, core.REMOTE_KEEP, None, rows)
            baseline = core.txn_stats(tx)
            failures = 0
            for position in range(64):
                failed = False
                _testcapi.set_nomemory(position, position + 1)
                try:
                    result = core.txn_remote_apply_expected(*operands)
                except MemoryError:
                    failed = True
                finally:
                    _testcapi.remove_mem_hooks()
                if failed:
                    failures += 1
                else:
                    assert result is None
                assert core.txn_stats(tx) == baseline
                # Conversion failure must leave all borrowed owners usable and
                # the untouched caller writer available for a clean retry.
                assert core.txn_remote_apply_expected(*operands) is None
                assert core.txn_ref_read_raw(tx, core.REF_HEAD, b"origin", b"n063") is None
            assert failures > 0
            print(f"Guarded batch allocation cleanup: {failures} injected failures, unchanged writer/recovery passed")
        finally:
            core.txn_abort(tx)
            core.repo_close(repo)


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-faults"]:
        allocation_faults()
    else:
        unittest.main()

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
            (record(1, struct.pack("<I", 2)), "invalid_kind"),
            (record(7, b""), "invalid_kind"),
            (record(65535, b""), "invalid_kind"),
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

    def test_stream_consumer_uses_checked_native_api_only(self):
        packed = record(6, A + struct.pack("<I", 2) + C + B)
        with patch.object(core, "object_decode", side_effect=AssertionError("independent decoding")), \
             patch.object(core, "datum_decode", side_effect=AssertionError("independent decoding")):
            self.assertEqual(tuple(_record_stream._dependencies(6, packed)), ((5, A), (6, C), (6, B)))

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
                first = builtin._put_literal(tx, core.DATUM_I64, 1)
                second = builtin._put_literal(tx, core.DATUM_I64, 2)
                left = builtin._put_object(tx, core.REC_DAG, first, b"same", first)
                right = builtin._put_object(tx, core.REC_DAG, second, b"same", second)
                with patch.object(core, "object_view_binding", side_effect=AssertionError("reconstructed lookup")):
                    self.assertEqual(builtin._lookup(tx, left, b"same"), first)
                    self.assertEqual(builtin._lookup(tx, right, b"same"), second)
                    with self.assertRaises(builtin.BuiltinError):
                        builtin._lookup(tx, left, b"missing")
                    binding = builtin.put_binding(tx, b"dml://source/builtin/map/get/v1")
                    self.assertEqual(builtin.inspect_binding(tx, binding).source_uri,
                                     b"dml://source/builtin/map/get/v1")
                    malformed = builtin._record(tx, builtin.BINDING_ROLE, fields=((b"extra", first),))
                    with self.assertRaises(builtin.BuiltinError):
                        builtin.inspect_binding(tx, malformed)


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


if __name__ == "__main__":
    if sys.argv[1:] == ["--allocation-faults"]:
        allocation_faults()
    else:
        unittest.main()

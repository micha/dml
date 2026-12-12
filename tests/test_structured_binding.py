"""Independent CPython/S3 byte parity and the native structured binding boundary."""

import importlib.util
import json
import math
import os
from pathlib import Path
import random
import struct
import sys
import unittest
from unittest.mock import patch

from daggerml import core
from daggerml._sync_files import SyncError, decoded, encoded
from daggerml import remotes

ROOT = Path(__file__).resolve().parents[1]


def oracle(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True,
                      allow_nan=False).encode("ascii")


def load_s3():
    spec = importlib.util.spec_from_file_location("independent_m17_s3", ROOT / "adapters/dml-remote-s3/dml_remote_s3.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class StructuredBindingTests(unittest.TestCase):
    def test_integer_float_unicode_and_independent_s3_parity(self):
        s3 = load_s3()
        values = [None, True, False, 0, 1, -1, 1.0, -0.0,
                  -(1 << 63), (1 << 63) - 1, 1 << 63, (1 << 64) - 1, 1 << 64,
                  (1 << 53) - 1, 1 << 53, (1 << 53) + 1, 10 ** 4000,
                  5e-324, 2.225073858507201e-308, 2.2250738585072014e-308,
                  1.7976931348623157e308, 1e-7, 1e-6, 1e-5, 0.0001,
                  1e15, 1e16, 1e20, 1e21, 1e23, 0.1, 1.0000000000000002,
                  "\b\t\n\f\r\u0001/\\\"", "é", "e\u0301", "\U0010ffff",
                  {"\U00010000": "\U0001f600", "\ue000": 1, "é": 2, "e\u0301": 3},
                  {"profile": "protocol", "backend": "plugin", "target": {"x": 1}},
                  [1, 1.0, -0.0, {"z": [False, None], "a": "value"}]]
        for value in values:
            with self.subTest(value_type=type(value).__name__):
                expected = oracle(value)
                self.assertEqual(core.structured_encode(value), expected)
                self.assertEqual(core.structured_canonicalize(expected, True), expected)
                self.assertEqual(s3.encoded(value), expected)
                self.assertEqual(encoded(decoded(expected)), expected)

    def test_binary64_random_bits_and_decimal_read_rounding(self):
        rng = random.Random(170017)
        for _ in range(20000):
            value = struct.unpack("<d", rng.getrandbits(64).to_bytes(8, "little"))[0]
            if math.isfinite(value):
                expected = oracle(value)
                self.assertEqual(core.structured_canonicalize(expected), expected)
                self.assertEqual(core.structured_encode(value), expected)
        tokens = [b"2.4703282292062327208828439643411068618252990130716238221279284125033775363510437593264991818081799618989828234772285886546332835517796989819938739800539093906315035659515570226392290858392449105184435931802849936536152500319370457678249219365623669863658480757001585769269903706311928279558551332927834338409351978015531246597263579574622766465272827220056374006485499977096599470454020828166226237857393450736339007967761930577506740176324673600968951340535537458516661134223766678604162159680461914467291840300530057530849048765391711386591646239524912623653881879636239373280423891018672348497668235089863388587925628302755995657524455507255189313690836254779186948667994968324049705821028513185451396213837722826145437693412532098591327667236328125e-324",
                  b"1.00000000000000011102230246251565404236316680908203125",
                  b"1.00000000000000011102230246251565404236316680908203126",
                  b"9007199254740993.0", b"-1e-9999", b"4.940656458412465441765687928682213723650598026143247644255856825e-324",
                  b"1.79769313486231580793728971405301e308", b"1.234567890123456789012345678901234567890123456789e100"]
        for token in tokens:
            self.assertEqual(core.structured_canonicalize(token), oracle(json.loads(token)))

    def test_ssh_framing_maps_strict_json_failures_without_hiding_resources(self):
        import io
        from daggerml import _sync_ssh
        self.assertEqual(_sync_ssh.read_message(io.BytesIO(b'{"op":"close"}\n')),
                         {"op": "close"})
        for frame in (b'{ "op":"close"}\n', b'{"op":"close","op":"close"}\n',
                      b'{"op":"close","x":"\xff"}\n', b'{"x":1e999}\n', b'[]\n'):
            with self.subTest(frame=frame), self.assertRaises(SyncError) as caught:
                _sync_ssh.read_message(io.BytesIO(frame))
            self.assertEqual(caught.exception.status, "protocol_error")
        request = b'{"op":"list_heads"}'
        request += b" " * (4097 - len(request))
        with self.assertRaises(SyncError) as caught:
            _sync_ssh.read_message(io.BytesIO(request + b"\n"), 1 << 20,
                                   limit_for=lambda value: 4096)
        self.assertEqual(caught.exception.status, "protocol_error")
        with patch.object(_sync_ssh, "decoded", side_effect=SyncError("resource_error", "JSON")):
            with self.assertRaises(SyncError) as caught:
                _sync_ssh.read_message(io.BytesIO(b'{"op":"close"}\n'))
        self.assertEqual(caught.exception.status, "resource_error")

    def test_huge_integer_ignores_python_process_digit_limit(self):
        digits = b"9" * 6000
        self.assertEqual(core.structured_canonicalize(b"-" + digits), b"-" + digits)
        value = 10 ** 6000 - 1
        limit = sys.get_int_max_str_digits() if hasattr(sys, "get_int_max_str_digits") else None
        self.assertEqual(core.structured_encode(value), digits)
        self.assertEqual(decoded(digits), value)
        if limit is not None:
            self.assertEqual(sys.get_int_max_str_digits(), limit)

    def test_raw_vs_strict_and_remote_scope(self):
        self.assertEqual(core.structured_canonicalize(' {"é": 1, "a": 1.0} '.encode()), b'{"a":1.0,"\\u00e9":1}')
        with self.assertRaises(core.Error):
            core.structured_canonicalize(b'{"a": 1}', True)
        with self.assertRaises(SyncError):
            decoded(b'{"a": 1}')
        self.assertEqual(decoded(b'{"a": 1}', require_canonical=False), {"a": 1})
        self.assertEqual(remotes.canonical_target(b"plugin", {"z": [{"data": 1.0}], "a": 1}),
                         b'{"a":1,"z":[{"data":1.0}]}')
        self.assertEqual(remotes.canonical_target(b"ssh", '{ "host": "example.org" }'), b'{"host":"example.org"}')
        self.assertEqual(remotes.canonical_target(b"filesystem", {"repository": os.path.abspath("test")}),
                         oracle({"repository": os.path.abspath("test")}))
        s3 = {"bucket": "valid-bucket", "prefix": "a/b", "region": "us-east-1"}
        self.assertEqual(remotes.canonical_target(b"s3", s3), oracle(s3))
        self.assertEqual(core.structured_encode({"profile": 1, "backend": "x"}), b'{"backend":"x","profile":1}')
        for key in ("backend", "profile", "CrEdEnTiAlS", "runtime_options", "AWS_SECRET_ACCESS_KEY", "endpoint_url"):
            with self.subTest(key=key), self.assertRaises(SyncError):
                remotes.canonical_target(b"plugin", {"deep": [{key: "no"}]})
        for backend, target in ((b"ssh", {"host": "bad host"}), (b"filesystem", {"repository": "relative"}),
                                (b"s3", {**s3, "bucket": "127.0.0.1"}), (b"s3", {**s3, "prefix": "a//b"})):
            with self.assertRaises(SyncError):
                remotes.canonical_target(backend, target)

    def test_negative_scalar_and_host_conversion(self):
        bad = [b'{"a":1,"a":2}', b'{"a":1,"\\u0061":2}', b'NaN', b'Infinity', b'-Infinity',
               b'1e400', b'"\xff"', b'"\xc0\x80"', b'"\xed\xa0\x80"', b'"\\ud800"',
               b'"\\udc00"', b'{"\\u0000":1}', b'01', b'+1', b'1.', b'[] trailing']
        for data in bad:
            with self.subTest(data=data), self.assertRaises(core.Error):
                core.structured_canonicalize(data)
        for value in (float("nan"), float("inf"), {1: "key"}, "\ud800", {"\0": 1}, object(), b"raw"):
            with self.assertRaises((core.Error, TypeError, ValueError, UnicodeError)):
                core.structured_encode(value)
        cycle = []
        cycle.append(cycle)
        with self.assertRaises(ValueError):
            core.structured_encode(cycle)
        for data in (b'{"x":"\\u0000"}', b'{"x":{"y":"\\u0000"}}'):
            with self.assertRaises(core.Error):
                core.structured_target(b"plugin", data)
        self.assertEqual(core.structured_canonicalize(b'"\\u0000"'), b'"\\u0000"')

    def test_depth_and_size_boundaries_and_binding_arguments(self):
        depth64 = b"[" * 64 + b"0" + b"]" * 64
        self.assertEqual(core.structured_canonicalize(depth64), depth64)
        with self.assertRaises(core.Error):
            core.structured_canonicalize(b"[" + depth64 + b"]")
        self.assertEqual(core.structured_target(b"plugin", b'{"x":"' + b"a" * 4088 + b'"}'),
                         b'{"x":"' + b"a" * 4088 + b'"}')
        with self.assertRaises(core.Error):
            core.structured_target(b"plugin", b'{"x":"' + b"a" * 4089 + b'"}')
        controls = {"a": "\n" * 2000}
        self.assertEqual(remotes.canonical_target(b"plugin", controls), oracle(controls))
        self.assertEqual(core.structured_encode("\b\t\n\f\r", 12), b'"\\b\\t\\n\\f\\r"')
        for data, maximum in ((b'  0', 2), (b'"\xc3\xa9"', 7)):
            with self.assertRaises(core.Error):
                core.structured_canonicalize(data, False, maximum)
        for args in ((b"0", 1), (b"0", False, True), (b"0", False, 0),
                     (b"0", False, core.STRUCTURED_MAX_SIZE + 1), ("0",)):
            with self.assertRaises((TypeError, ValueError)):
                core.structured_canonicalize(*args)
        with self.assertRaises(TypeError):
            core.structured_target(b"plugin", b"{}", 1)
        with self.assertRaises(TypeError):
            core.structured_encode(0, True)
        with self.assertRaises(OverflowError):
            core.structured_encode("large", 2)
        # The native global bound preserves existing 10-MiB list protocol bounds.
        large = b'"' + b"a" * (core.STRUCTURED_MAX_SIZE - 2) + b'"'
        self.assertEqual(len(large), core.STRUCTURED_MAX_SIZE)
        self.assertEqual(core.structured_canonicalize(large), large)
        with self.assertRaises(core.Error):
            core.structured_canonicalize(large + b" ")


def memory_sweep():
    import gc
    import tracemalloc
    value = {"z": [None, True, -0.0, 10 ** 500, "é"], "a": {"key": "value"}}
    raw = b'{ "z": 1.0, "a": 2 }'
    cycle = []
    cycle.append(cycle)
    def exercise():
        for _ in range(2000):
            core.structured_encode(value)
            core.structured_canonicalize(raw)
            core.structured_target(b"plugin", raw)
            for query, args in ((core.structured_encode, ({"key": object()},)),
                                (core.structured_encode, (cycle,)),
                                (core.structured_canonicalize, (b'{"x":1,"x":2}',)),
                                (core.structured_canonicalize, (b'"\xff"',)),
                                (core.structured_target, (b"plugin", b'{"profile":1}'))):
                try:
                    query(*args)
                except (TypeError, ValueError, core.Error):
                    pass
                else:
                    raise AssertionError("invalid structured value accepted")
    exercise()  # Initialize interpreter caches before tracing this boundary.
    gc.collect()
    tracemalloc.start()
    exercise()
    gc.collect()
    before = tracemalloc.get_traced_memory()[0]
    for _ in range(3):
        exercise()
        gc.collect()
    after, peak = tracemalloc.get_traced_memory()
    tracemalloc.stop()
    assert after - before <= 4096, (before, after, peak)
    print(f"structured binding memory: retained delta {after - before} bytes; peak {peak} bytes; 48000 final scoped calls")


def allocation_sweep():
    import _testcapi
    values = {"z": [None, True, -0.0, 10 ** 500, "é"], "a": {"key": "value"}}
    calls = ((core.structured_encode, (values,), False),
             (core.structured_canonicalize, (b'{ "z": 1.0, "a": 2 }',), False),
             (core.structured_target, (b"plugin", b'{ "x": [1.0, true] }'), False),
             (core.structured_canonicalize, (b'{"x":1,"x":2}',), True),
             (core.structured_target, (b"plugin", b'{"profile":1}'), True))
    for query, args, invalid in calls:
        expected = None if invalid else query(*args)
        failures = 0
        for position in range(512):
            failed = rejected = False
            _testcapi.set_nomemory(position, position + 1)
            try:
                result = query(*args)
            except MemoryError:
                failed = True
            except core.Error:
                if not invalid:
                    raise
                rejected = True
            finally:
                _testcapi.remove_mem_hooks()
            if failed:
                failures += 1
            elif invalid:
                assert rejected
            else:
                assert result == expected
        assert failures > 0
        if not invalid:
            assert query(*args) == expected
        print(f"{query.__name__} ({'invalid' if invalid else 'valid'}): {failures} allocation failures; recovery passed")


if __name__ == "__main__":
    if "--allocation-sweep" in sys.argv:
        allocation_sweep()
    elif "--memory-sweep" in sys.argv:
        memory_sweep()
    else:
        unittest.main()

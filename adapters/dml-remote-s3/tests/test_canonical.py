"""Standalone canonical vectors; deliberately imports no daggerml/libdml."""
import io
import json
import math
from pathlib import Path
import random
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import dml_remote_s3 as adapter


class CanonicalTests(unittest.TestCase):
    def test_stdlib_vectors(self):
        vectors = [None, True, False, -(1 << 63), (1 << 64) - 1, 1 << 64, 10 ** 4000,
                   1, 1.0, -0.0, 5e-324, 1e-5, 1e-4, 1e15, 1e16, 1e23,
                   "\b\t\n\f\r\x01/\\\"", "e\u0301", "é", "\U0010ffff",
                   {"\U00010000": "\U0001f600", "\ue000": 1},
                   {"profile": "protocol", "backend": "s3"}]
        rng = random.Random(17)
        for _ in range(2000):
            number = struct.unpack("<d", rng.getrandbits(64).to_bytes(8, "little"))[0]
            if math.isfinite(number):
                vectors.append(number)
        for value in vectors:
            expected = json.dumps(value, sort_keys=True, separators=(",", ":"),
                                  ensure_ascii=True, allow_nan=False).encode("ascii")
            self.assertEqual(adapter.encoded(value), expected)
        # Unicode scalar sort, not UTF-16/JCS ordering; no normalization.
        self.assertEqual(adapter.encoded({"\U00010000": "e\u0301", "\ue000": "é"}),
                         b'{"\\ue000":"\\u00e9","\\ud800\\udc00":"e\\u0301"}')
        self.assertEqual(adapter.encoded([1, 1.0, -0.0, 1e-5, 1e16]), b'[1,1.0,-0.0,1e-05,1e+16]')

    def test_reject_invalid_and_noncanonical_wire(self):
        for data in (b'{"op":"close","op":"close"}', b'{"op": "close"}', b'{"x":NaN}',
                     b'{"x":1e400}', b'{"x":"\\ud800"}', b'{"\\u0000":1}', b'{"x":"\xff"}'):
            with self.subTest(data=data), self.assertRaises(adapter.AdapterError):
                adapter.read_message(io.BytesIO(data + b"\n"))
        for value in (float("inf"), float("nan"), "\ud800", {"\0": 1}):
            with self.assertRaises((adapter.AdapterError, ValueError, UnicodeError)):
                adapter.encoded(value)
        value = 0
        for _ in range(64):
            value = [value]
        self.assertTrue(adapter.encoded(value))
        with self.assertRaises(adapter.AdapterError):
            adapter.encoded([value])
        self.assertEqual(adapter.read_message(io.BytesIO(b'{"backend":"s3","op":"x","profile":"wire"}\n')),
                         {"backend": "s3", "op": "x", "profile": "wire"})


if __name__ == "__main__":
    unittest.main()

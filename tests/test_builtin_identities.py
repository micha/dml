"""Negative controls for removed shipped execution identities, not URI storage."""

from contextlib import redirect_stderr
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

from daggerml import builtin, calls, core

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples"))
import recorded_builtins as example
import recorded_ordinary_calls as ordinary


class CurrentBuiltinIdentities(unittest.TestCase):
    def test_removed_workflow_commands_are_not_aliases(self):
        for command in ("promote", "compatibility"):
            with self.subTest(command=command), redirect_stderr(StringIO()):
                with self.assertRaises(SystemExit) as failure:
                    example._parser().parse_args([command, "unused"])
                self.assertEqual(failure.exception.code, 2)
        self.assertFalse(hasattr(example, "COMPAT"))
        self.assertFalse(hasattr(builtin, "_map_get_v2"))
        with TemporaryDirectory() as directory:
            path = Path(directory) / "repo"
            with example.records._write_transaction(path, create=True) as txn:
                root = example.records._put_literal(txn, core.DATUM_NULL, None)
                example.records._publish(txn, b"obsolete", b"builtin-example-compat-v1",
                                         example._put_dag(txn, root, {}))
            with self.assertRaisesRegex(ValueError, "builtin decision or attempt"):
                example.inspect(path, b"obsolete")

    def test_obsolete_and_unknown_bindings_are_data_not_execution(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "repo"
            with example.records._write_transaction(path, create=True) as txn:
                bindings = [builtin.put_binding(txn, uri) for uri in (
                    b"dml://source/builtin/map/get/v2", b"urn:example:unknown-getter")]
            for binding, uri in zip(bindings, (b"dml://source/builtin/map/get/v2", b"urn:example:unknown-getter")):
                with self.subTest(uri=uri):
                    with example.records._write_transaction(path, create=False) as txn:
                        self.assertEqual(builtin.inspect_binding(txn, binding).source_uri, uri)
                    with self.assertRaisesRegex(builtin.BuiltinError, "unsupported builtin func/source pairing"):
                        with example.records._write_transaction(path, create=False) as txn:
                            with builtin.Recorder(txn) as recorder:
                                recorder.call(builtin.MAP_GET, binding, recorder.arguments(()))

    def test_historical_ordinary_implementation_is_rejected(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "repo"
            for suffix in (b":v1", b":v2"):
                with self.subTest(suffix=suffix):
                    with example.records._write_transaction(path, create=True) as txn:
                        current = ordinary._put_environment(txn, b"origin-a", ordinary.IMPLEMENTATION_DEFAULTS)
                        closure = calls.inspect_closure(txn, current, names=ordinary.OUTER_SLOTS)
                        obsolete = calls.put_closure(txn, intent=closure.intent,
                            implementation=closure.intent + suffix, captures=dict(closure.captures))
                        with self.assertRaisesRegex(ValueError, "current intent or implementation"):
                            ordinary.Reader(txn)._implementation_closure(obsolete, ordinary.ENV, ordinary.OUTER_SLOTS)

    def test_current_closures_reject_a_leaf_from_another_origin(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "repo"
            with example.records._write_transaction(path, create=True) as txn:
                current = ordinary._put_environment(txn, b"origin-a", ordinary.IMPLEMENTATION_DEFAULTS)
                alternate = ordinary._put_environment(txn, b"origin-b", ordinary.IMPLEMENTATION_DEFAULTS)
                outer = calls.inspect_closure(txn, current, names=ordinary.OUTER_SLOTS)
                other = calls.inspect_closure(txn, alternate, names=ordinary.OUTER_SLOTS)
                captures = {**dict(outer.captures), b"add": dict(other.captures)[b"add"]}
                forged = calls.put_closure(txn, intent=outer.intent, implementation=outer.implementation, captures=captures)
                commit = example.records._put_snapshot(txn, ordinary.IMPLEMENTATION_DEFAULTS, forged)
                with self.assertRaisesRegex(ValueError, "declared leaf origin"):
                    ordinary.Reader(txn).load(commit, ordinary.IMPLEMENTATION_DEFAULTS)


if __name__ == "__main__":
    unittest.main()

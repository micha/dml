"""Negative controls for installed-C discovery isolation and result reporting."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from check_installed_c import Commands, ROOT, audit_private_symbols, consumer_environment, run


class InstalledCControls(unittest.TestCase):
    def test_workspace_alias_is_resolved_before_builds(self):
        with TemporaryDirectory() as temporary:
            work = Path(temporary)
            actual, alias = work / "actual", work / "alias"
            actual.mkdir()
            try:
                alias.symlink_to(actual, target_is_directory=True)
            except OSError as error:
                self.skipTest(f"directory symlinks unavailable: {error}")
            with patch("check_installed_c.Commands", side_effect=RuntimeError("before-build")) as commands:
                with self.assertRaisesRegex(RuntimeError, "before-build"):
                    run(SimpleNamespace(log_dir=work / "logs"), alias)
            self.assertEqual(commands.call_args.args[1], actual.resolve())

    def test_checkout_workspace_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "outside checkout"):
            run(None, ROOT)

    def test_private_symbols_rejected_with_elf_and_macho_spelling(self):
        for name in (b"yyjson_read", b"d2s_buffered_n", b"s2d_n", b"ryu_d2s",
                     b"dml_endpoint_test_malloc", b"dml_admin_test_malloc", b"dml_sync_test_malloc",
                     b"mz_inflate", b"miniz_def_alloc_func", b"tinfl_decompress", b"tdefl_compress",
                     b"dml_pack_test_malloc"):
            for prefix in (b"", b"_"):
                with self.subTest(name=name, prefix=prefix), self.assertRaisesRegex(ValueError, "private"):
                    audit_private_symbols(b"libdml.a(structured.o):\n00000000 T " + prefix + name + b"\n")
        audit_private_symbols(b"libdml.a(dml.o):\n00000000 T _dml_version\n         U _malloc\n")

    def test_consumer_paths_do_not_inherit_checkout_or_system_package_overrides(self):
        inherited = {key: "bad-checkout" for key in (
            "PYTHONPATH", "PYTHONHOME", "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH",
            "LIBRARY_PATH", "CFLAGS", "CPPFLAGS", "LDFLAGS", "DESTDIR",
            "PKG_CONFIG", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR", "PKG_CONFIG_SYSROOT_DIR",
            "PKG_CONFIG_TOP_BUILD_DIR", "PKG_CONFIG_PATH_FOR_BUILD", "PKG_CONFIG_LIBDIR_FOR_BUILD",
            "PKG_CONFIG_SYSROOT_DIR_FOR_BUILD")}
        inherited.update(PATH="tools", CC="chosen-cc")
        env = consumer_environment(inherited, Path("only-installed"))
        self.assertNotIn("bad-checkout", env.values())
        self.assertEqual(env["PKG_CONFIG_PATH"], "")
        self.assertEqual(env["PKG_CONFIG_LIBDIR"], "only-installed")
        self.assertEqual(env["PATH"], "tools")
        self.assertEqual(env["CC"], "chosen-cc")
        self.assertEqual(inherited["CPATH"], "bad-checkout")

    def test_failed_command_is_not_recorded_as_passed_and_clears_old_success(self):
        with TemporaryDirectory() as temporary:
            work = Path(temporary)
            logs = work / "logs"
            logs.mkdir()
            (logs / "result.json").write_text('{"ok":true}\n', encoding="utf-8")
            commands = Commands(logs, work)
            self.assertFalse((logs / "result.json").exists())
            with self.assertRaisesRegex(ValueError, "exit 3, expected 0"):
                commands.run("failure", [sys.executable, "-I", "-c", "raise SystemExit(3)"])
            self.assertEqual(commands.rows, [])
            self.assertTrue((logs / "01-failure.command.json").is_file())
            self.assertTrue((logs / "01-failure.stdout").is_file())
            self.assertTrue((logs / "01-failure.stderr").is_file())
            self.assertFalse((logs / "result.json").exists())

    def test_expected_negative_control_is_recorded(self):
        with TemporaryDirectory() as temporary:
            work = Path(temporary)
            commands = Commands(work / "logs", work)
            commands.run("negative-control", [sys.executable, "-I", "-c", "raise SystemExit(1)"], expected=1)
            self.assertEqual(commands.rows, [{"label": "negative-control", "status": "passed", "exit": 1}])

    def test_timeout_preserves_output_without_recording_success(self):
        with TemporaryDirectory() as temporary:
            work = Path(temporary)
            commands = Commands(work / "logs", work)
            error = subprocess.TimeoutExpired(["slow"], 1, output=b"partial", stderr=b"diagnostic")
            with patch("check_installed_c.subprocess.run", side_effect=error):
                with self.assertRaises(subprocess.TimeoutExpired):
                    commands.run("timeout", ["slow"])
            self.assertEqual(commands.rows, [])
            self.assertEqual((work / "logs/01-timeout.stdout").read_bytes(), b"partial")
            self.assertEqual((work / "logs/01-timeout.stderr").read_bytes(), b"diagnostic")


if __name__ == "__main__":
    unittest.main()

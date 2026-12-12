"""Negative controls for installed-C discovery isolation and result reporting."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

from check_installed_c import Commands, consumer_environment


class InstalledCControls(unittest.TestCase):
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
        from unittest.mock import patch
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

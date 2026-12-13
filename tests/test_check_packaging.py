"""Negative controls for the test-only wheel audit (no build/SDK required)."""

from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
import warnings
from zipfile import ZipFile, ZipInfo

from packaging_audit import CORE_STRUCTURED_LICENSES, audit_wheel


def members(kind="core", extension="daggerml/core.cpython-312-x86_64-linux-gnu.so"):
    name = "daggerml" if kind == "core" else "dml_remote_s3"
    info = f"{name}-0.1.0.dist-info"
    metadata = ("Metadata-Version: 2.1\n"
                f"Name: {name.replace('_', '-')}\n"
                "Version: 0.1.0\nRequires-Python: >=3.10\n")
    if kind == "adapter":
        metadata += "Requires-Dist: boto3<2,>=1.35.69\n"
    else:
        metadata += "".join(f"License-File: {name}\n" for name in CORE_STRUCTURED_LICENSES)
    result = {
        f"{info}/METADATA": metadata + "\n",
        f"{info}/WHEEL": ("Wheel-Version: 1.0\n"
                          f"Root-Is-Purelib: {'false' if kind == 'core' else 'true'}\n"
                          f"Tag: {'cp312-cp312-linux_x86_64' if kind == 'core' else 'py3-none-any'}\n\n"),
        f"{info}/RECORD": "",
        f"{info}/entry_points.txt": ("[console_scripts]\n" +
                                    ("dml = daggerml.cli:main\n" if kind == "core" else
                                     "dml-remote-s3 = dml_remote_s3:main\n")),
    }
    if kind == "core":
        result.update({f"daggerml/{name}.py": "# test wheel\n" for name in
                       ("__init__", "__main__", "cli", "builtin", "calls", "_merge", "_state_admin", "_staging_admin", "_porcelain_maintenance",
                        "_record_stream", "_sync_files", "_sync_outcome", "_sync_driver", "_incremental_files", "_atomic_sync", "_operation",
                        "remotes", "_porcelain_builder",
                        "_porcelain_sync", "_porcelain_batch", "_porcelain_tracking", "_push_receipts",
                        "_porcelain_profiles", "_porcelain_nodes", "_porcelain_datums")})
        result[extension] = b"native extension placeholder"
        result.update({f"{info}/licenses/{name}": "vendor license notice\n" for name in CORE_STRUCTURED_LICENSES})
    else:
        result["dml_remote_s3.py"] = "# test wheel\n"
    return result


class WheelAuditTests(unittest.TestCase):
    def setUp(self):
        self.directory = TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.path = Path(self.directory.name) / "test.whl"

    def audit(self, contents, kind="core"):
        with ZipFile(self.path, "w") as wheel:
            for name, content in contents.items():
                # String names are normalized by ZipInfo.__init__ on Windows.
                # Preserve the deliberately malformed spelling in negative cases.
                member = ZipInfo()
                member.filename = member.orig_filename = name
                wheel.writestr(member, content)
        with ZipFile(self.path) as wheel:
            self.assertEqual([member.orig_filename for member in wheel.infolist()], list(contents))
        return audit_wheel(self.path, kind)

    def test_core_native_so_and_pyd(self):
        for extension in ("daggerml/core.cpython-312-x86_64-linux-gnu.so",
                          "daggerml/core.cpython-312-darwin.so",
                          "daggerml/core.cp312-win_amd64.pyd"):
            with self.subTest(extension=extension):
                summary = self.audit(members(extension=extension))
                self.assertEqual(summary["name"], "daggerml")
                self.assertEqual(summary["requires_dist"], [])
                self.assertIn(extension, summary["files"])

    def test_new_runtime_python_module_and_extra_dist_info_allowed(self):
        contents = members()
        contents["daggerml/new_runtime_module.py"] = "# new legitimate runtime module\n"
        contents["daggerml-0.1.0.dist-info/NOTICE"] = "Additional distribution metadata\n"
        self.audit(contents)

    def test_production_sqlite_import_rejected(self):
        for source in ("import sqlite3\n", "import sqlite3 as inventory\n", "from sqlite3 import connect\n"):
            with self.subTest(source=source):
                contents = members()
                contents["daggerml/_object_store.py"] = source
                with self.assertRaisesRegex(ValueError, "production SQLite inventory"):
                    self.audit(contents)

    def test_missing_required_core_source_rejected(self):
        for missing in ("daggerml/__init__.py", "daggerml/cli.py", "daggerml/builtin.py", "daggerml/calls.py", "daggerml/_merge.py",
                        "daggerml/_state_admin.py", "daggerml/_staging_admin.py", "daggerml/_porcelain_maintenance.py",
                        "daggerml/_record_stream.py", "daggerml/_sync_files.py", "daggerml/_sync_driver.py", "daggerml/_operation.py", "daggerml/remotes.py",
                        "daggerml/_porcelain_builder.py", "daggerml/_porcelain_sync.py",
                        "daggerml/_porcelain_batch.py", "daggerml/_porcelain_tracking.py",
                        "daggerml/_porcelain_profiles.py", "daggerml/_porcelain_nodes.py",
                        "daggerml/_porcelain_datums.py"):
            with self.subTest(missing=missing):
                contents = members()
                del contents[missing]
                with self.assertRaisesRegex(ValueError, "missing core runtime sources"):
                    self.audit(contents)

    def test_missing_structured_vendor_notices_rejected(self):
        for notice in CORE_STRUCTURED_LICENSES:
            contents = members()
            del contents[f"daggerml-0.1.0.dist-info/licenses/{notice}"]
            with self.subTest(notice=notice), self.assertRaisesRegex(ValueError, "missing structured vendor notice"):
                self.audit(contents)
        contents = members()
        key = "daggerml-0.1.0.dist-info/METADATA"
        contents[key] = contents[key].replace("License-File: vendor/yyjson/LICENSE\n", "")
        with self.assertRaisesRegex(ValueError, "missing structured vendor license declarations"):
            self.audit(contents)

    def test_adapter_dependency_bound_order(self):
        for dependency in ("boto3<2,>=1.35.69", "boto3 (>=1.35.69, <2)"):
            with self.subTest(dependency=dependency):
                contents = members("adapter")
                key = "dml_remote_s3-0.1.0.dist-info/METADATA"
                contents[key] = contents[key].replace("boto3<2,>=1.35.69", dependency)
                summary = self.audit(contents, "adapter")
                self.assertEqual(summary["name"], "dml-remote-s3")

    def test_core_requires_dist_rejected_even_if_conditional_optional_or_empty(self):
        for dependency in ("boto3", "boto3; sys_platform == 'never'",
                           "boto3; extra == 's3'", "", "daggerml-helper>=1"):
            with self.subTest(dependency=dependency):
                contents = members()
                key = "daggerml-0.1.0.dist-info/METADATA"
                contents[key] = contents[key].rstrip("\n") + f"\nRequires-Dist: {dependency}\n\n"
                with self.assertRaisesRegex(ValueError, "no Requires-Dist"):
                    self.audit(contents)

    def test_missing_or_wrong_dml_entrypoint(self):
        for entry in (None, "[console_scripts]\n", "[console_scripts]\ndml = wrong:main\n",
                      "[console_scripts]\nDML = daggerml.cli:main\n"):
            with self.subTest(entry=entry):
                contents = members()
                key = "daggerml-0.1.0.dist-info/entry_points.txt"
                if entry is None:
                    del contents[key]
                else:
                    contents[key] = entry
                with self.assertRaisesRegex(ValueError, "entry_points|console script"):
                    self.audit(contents)

    def test_missing_or_duplicate_native_extension(self):
        for action in ("missing", "duplicate", "fake-source", "dll"):
            with self.subTest(action=action):
                contents = members()
                extension = next(name for name in contents if name.endswith(".so"))
                if action != "duplicate":
                    del contents[extension]
                if action == "duplicate":
                    contents["daggerml/core.cp312-win_amd64.pyd"] = b"duplicate"
                elif action == "fake-source":
                    contents["daggerml/core.py"] = "# not compiled"
                elif action == "dll":
                    contents["daggerml/core.dll"] = b"not a CPython extension"
                with self.assertRaisesRegex(ValueError, "native extension"):
                    self.audit(contents)

    def test_development_and_test_file_leaks_rejected(self):
        for leak in ("include/dml/dml.h", "lib/libdml.a", "lib/dml.lib", "lib/pkgconfig/dml.pc",
                     "daggerml-0.1.0.dist-info/licenses/leaked.PC",
                     "daggerml/INTERNAL.H", "tests/test_adapter.py", "daggerml/test_fault.py",
                     "daggerml/fault_launcher.py", "daggerml/helper_test.py", "daggerml/wire_fixture.py",
                     "daggerml/packaging_audit.py", "daggerml-0.1.0.dist-info/licenses/leaked.h"):
            with self.subTest(leak=leak):
                contents = members()
                contents[leak] = "leak"
                with self.assertRaisesRegex(ValueError, "development/test file"):
                    self.audit(contents)

    def test_removed_legacy_sync_rejected(self):
        for name in ("ssh_transfer", "s3_transfer", "_push_receipt", "full_sync", "_sync_s3", "incremental_sync"):
            with self.subTest(name=name):
                contents = members()
                contents[f"daggerml/{name}.py"] = "# removed legacy module\n"
                with self.assertRaisesRegex(ValueError, "removed legacy sync module"):
                    self.audit(contents)

    def test_removed_incremental_s3_bridge_rejected(self):
        for name in ("_incremental_s3", "incremental_s3_bridge"):
            with self.subTest(name=name):
                contents = members()
                contents[f"daggerml/{name}.py"] = "# test-only bridge must not ship\n"
                with self.assertRaisesRegex(ValueError, "test-only incremental S3 bridge"):
                    self.audit(contents)

    def test_unexpected_runtime_payload_rejected(self):
        for leak in ("boto3/__init__.py", "daggerml/nested/runtime.py",
                     "daggerml-0.1.0.data/scripts/dml-remote-testcas"):
            with self.subTest(leak=leak):
                contents = members()
                contents[leak] = "leak"
                with self.assertRaisesRegex(ValueError, "unexpected wheel payload"):
                    self.audit(contents)

    def test_adapter_missing_module_or_entrypoint(self):
        for missing in ("dml_remote_s3.py", "dml_remote_s3-0.1.0.dist-info/entry_points.txt"):
            with self.subTest(missing=missing):
                contents = members("adapter")
                del contents[missing]
                with self.assertRaisesRegex(ValueError, "payload|entry_points"):
                    self.audit(contents, "adapter")

    def test_adapter_wrong_dependency_and_core_dependency_rejected(self):
        for dependency in ("", "boto3", "boto3>=1.35.68,<2", "boto3>=1.35.69,<3",
                           "boto3>=1.35.69,<2; sys_platform == 'linux'",
                           "boto3[s3]>=1.35.69,<2", "daggerml",
                           "boto3>=1.35.69,<2\nRequires-Dist: daggerml"):
            with self.subTest(dependency=dependency):
                contents = members("adapter")
                key = "dml_remote_s3-0.1.0.dist-info/METADATA"
                contents[key] = contents[key].replace("boto3<2,>=1.35.69", dependency)
                with self.assertRaisesRegex(ValueError, "depend only on boto3"):
                    self.audit(contents, "adapter")

    def test_wrong_identity_or_python_requirement_rejected(self):
        for old, new in (("Name: daggerml", "Name: wrong"),
                         ("Version: 0.1.0", "Version: 0.2.0"),
                         ("Requires-Python: >=3.10", "Requires-Python: >=3.9"),
                         ("Name: daggerml", "Name: daggerml\nName: daggerml")):
            with self.subTest(new=new):
                contents = members()
                key = "daggerml-0.1.0.dist-info/METADATA"
                contents[key] = contents[key].replace(old, new)
                with self.assertRaises(ValueError):
                    self.audit(contents)

    def test_missing_required_metadata(self):
        for missing in ("METADATA", "WHEEL", "RECORD"):
            with self.subTest(missing=missing):
                contents = members()
                del contents[f"daggerml-0.1.0.dist-info/{missing}"]
                with self.assertRaisesRegex(ValueError, "METADATA|WHEEL|RECORD"):
                    self.audit(contents)

    def test_incorrect_purelib_flag(self):
        for kind in ("core", "adapter"):
            with self.subTest(kind=kind):
                contents = members(kind)
                key = next(name for name in contents if name.endswith("/WHEEL"))
                contents[key] = contents[key].replace("false", "true") if kind == "core" else contents[key].replace("true", "false")
                with self.assertRaisesRegex(ValueError, "Root-Is-Purelib"):
                    self.audit(contents, kind)

    def test_unsafe_paths_rejected(self):
        for name in ("../outside.py", "/absolute.py", "daggerml/../outside.py",
                     "daggerml\\test.py", "C:/outside.py", "daggerml//cli.py",
                     "daggerml/new_runtime.py\0hidden"):
            with self.subTest(name=name):
                contents = members()
                contents[name] = "bad"
                with self.assertRaisesRegex(ValueError, "unsafe wheel"):
                    self.audit(contents)

    def test_raw_backslash_name_rejected_under_windows_normalization(self):
        contents = members()
        contents["daggerml\\otherwise_valid_module.py"] = "# malformed path\n"
        # Exercise the Windows zipfile normalization branch on Unix too. The
        # normalized name is an allowed module: only its raw spelling is unsafe.
        with patch("zipfile.os.sep", "\\"):
            with self.assertRaisesRegex(ValueError, "unsafe wheel archive member"):
                self.audit(contents)

    def test_duplicate_archive_member_rejected(self):
        self.audit(members())
        with warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            with ZipFile(self.path, "a") as wheel:
                wheel.writestr("daggerml/cli.py", "duplicate")
        with self.assertRaisesRegex(ValueError, "duplicate wheel archive member"):
            audit_wheel(self.path, "core")

    def test_non_zip_rejected(self):
        self.path.write_bytes(b"not a wheel")
        with self.assertRaisesRegex(ValueError, "cannot audit wheel"):
            audit_wheel(self.path, "core")

    def test_unknown_kind_rejected(self):
        with self.assertRaisesRegex(ValueError, "unknown wheel kind"):
            audit_wheel(self.path, "other")


if __name__ == "__main__":
    unittest.main(verbosity=2)

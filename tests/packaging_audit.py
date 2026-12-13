"""Test-only wheel contract audit; no installed package or build dependencies."""

import ast
import configparser
from email import policy
from email.parser import BytesParser
from pathlib import PurePosixPath
import re
from zipfile import BadZipFile, ZipFile


# Exact installed Python record-kind surface: META is repository metadata; refs
# are mutable rows, and unimplemented record kinds are not public placeholders.
CORE_RECORD_CONSTANTS = {"REC_DATUM": 2, "REC_NODE": 3, "REC_DAG": 4,
                         "REC_TREE": 5, "REC_COMMIT": 6}
# The history boundary is shared by installed Python and CLI consumers.
CORE_HISTORY_METHODS = ("history_open", "history_next", "history_close")
CORE_MANIFEST_METHODS = ("manifest_open", "manifest_info", "manifest_next", "manifest_close",
                         "manifest_split", "manifest_assemble", "manifest_inventory",
                         "manifest_capture", "manifest_union", "manifest_validate_reader", "manifest_check_piece",
                         "manifest_validate_piece_reader")
CORE_MERGE_METHODS = ("merge_plan", "merge_plan_info", "merge_apply", "merge_plan_close")
CORE_PROFILE_METHODS = ("datum_id", "profile_recognize", "profile_resolve", "profile_operation",
                        "profile_select", "profile_provenance", "profile_datums")
CORE_BUILTIN_METHODS = ("builtin_supports", "builtin_inspect", "builtin_evaluate", "builtin_recompute")
CORE_STRUCTURED_METHODS = ("structured_canonicalize", "structured_encode", "structured_target")
CORE_OPERATION_METHODS = ("operation_canonicalize", "operation_digest", "operation_path_identity",
                          "operation_create", "operation_load", "operation_close", "operation_intent",
                          "operation_inspect", "operation_classify", "operation_bind", "operation_check_binding",
                          "operation_attempt", "operation_acknowledge", "operation_complete",
                          "operation_pause", "operation_pre_mutation_failed", "operation_unknown")
CORE_ADMIN_METHODS = ("admin_inspect", "admin_cleanup")
CORE_SYNC_METHODS = ("sync_outcome_open", "sync_outcome_event", "sync_outcome_request",
                     "sync_outcome_reply", "sync_outcome_info", "sync_outcome_close",
                     "sync_driver_open", "sync_driver_next", "sync_driver_event", "sync_driver_close")
CORE_ENDPOINT_METHODS = ("endpoint_validate_capabilities", "endpoint_validate_request",
                         "endpoint_validate_reply", "endpoint_validate_result", "endpoint_open",
                         "endpoint_request", "endpoint_advance", "endpoint_close")
CORE_CAS_METHODS = ("cas_snapshot_open", "cas_snapshot_info", "cas_snapshot_validate", "cas_snapshot_close",
                    "cas_publication_open", "cas_publication_info", "cas_publication_prepare",
                    "cas_publication_stage", "cas_publication_publish", "cas_publication_close",
                    "cas_receipt_inspect_value", "cas_receipt_inspect", "cas_receipt_lookup",
                    "cas_receipt_lookup_validate", "cas_receipt_list",
                    "cas_admin_validate", "cas_admin_open", "cas_admin_info", "cas_admin_apply",
                    "cas_admin_finish", "cas_admin_recheck", "cas_admin_close",
                    "cas_gc_validate", "cas_gc_open", "cas_gc_inspect", "cas_gc_collect",
                    "cas_gc_info", "cas_gc_report", "cas_gc_removed_key", "cas_gc_finish", "cas_gc_close")
CORE_STRUCTURED_LICENSES = ("vendor/yyjson/LICENSE", "vendor/ryu/LICENSE-Apache2", "vendor/ryu/LICENSE-Boost", "vendor/README.md")
CORE_CALLS_METHODS = ("calls_new", "calls_poison", "calls_finish", "calls_close",
                      "calls_load", "calls_literal", "calls_source", "calls_arguments",
                      "calls_call", "calls_supports", "calls_trace", "calls_returned", "calls_dag",
                      "calls_binding_put", "calls_closure_put", "calls_closure_inspect")
CORE_AUTHOR_METHODS = ("author_plan", "author_plan_info", "author_plan_write", "author_profile",
                       "author_error", "author_roles", "author_source_names",
                       "author_nodes_plan", "author_nodes_write", "author_capture",
                       "author_capture_info", "author_wip_start", "author_wip_append",
                       "author_capture_terminal", "author_finalize", "author_promote",
                       "author_abort", "author_retain_error")


CORE_REQUIRED = {"daggerml/__init__.py", "daggerml/cli.py", "daggerml/builtin.py", "daggerml/calls.py", "daggerml/_merge.py",
                 "daggerml/_state_admin.py", "daggerml/_staging_admin.py", "daggerml/_porcelain_maintenance.py",
                 "daggerml/_record_stream.py", "daggerml/_sync_files.py", "daggerml/_sync_outcome.py", "daggerml/_sync_driver.py", "daggerml/remotes.py",
                 "daggerml/_incremental_files.py", "daggerml/_atomic_sync.py", "daggerml/_operation.py",
                 "daggerml/_porcelain_builder.py", "daggerml/_porcelain_sync.py",
                 "daggerml/_porcelain_batch.py", "daggerml/_porcelain_tracking.py",
                 "daggerml/_push_receipts.py", "daggerml/_porcelain_profiles.py",
                 "daggerml/_porcelain_nodes.py", "daggerml/_porcelain_datums.py"}
CORE_REMOVED = {f"daggerml/{name}.py" for name in
                ("ssh_transfer", "s3_transfer", "_push_receipt", "full_sync", "_sync_s3", "incremental_sync")}
CORE_TEST_BRIDGES = {"daggerml/_incremental_s3.py", "daggerml/incremental_s3_bridge.py"}
CORE_SOURCE = re.compile(r"daggerml/[a-zA-Z_][a-zA-Z_0-9]*\.py\Z")
NATIVE_CORE = re.compile(r"daggerml/core\.[^/]+\.(?:so|pyd)\Z")


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _header(message, name):
    values = message.get_all(name, [])
    _require(len(values) == 1 and str(values[0]).strip(),
             f"expected exactly one nonempty {name} header")
    return str(values[0]).strip()


def _normalized_name(name):
    return re.sub(r"[-_.]+", "-", name).lower()


def _adapter_requirement(requirement):
    # Compare the two declared bounds without importing packaging or boto3.
    match = re.fullmatch(r"boto3\s*(?:\(([^()]*)\)|([^()]*))", requirement.strip(), re.I)
    if match is None:
        return False
    bounds = re.sub(r"\s+", "", match.group(1) if match.group(1) is not None else match.group(2))
    return len(bounds.split(",")) == 2 and set(bounds.split(",")) == {">=1.35.69", "<2"}


def audit_wheel(path, kind):
    """Audit a core/adapter wheel, raising ValueError on a contract violation.

    Payload boundaries reject test launchers, headers, static archives and SDKs
    without freezing the set of legitimate daggerml Python modules. Returned
    data is JSON-serializable for the packaging runner's evidence log.
    """
    _require(kind in {"core", "adapter"}, f"unknown wheel kind: {kind}")
    expected_name = "daggerml" if kind == "core" else "dml-remote-s3"
    script = "dml" if kind == "core" else "dml-remote-s3"
    entry = "daggerml.cli:main" if kind == "core" else "dml_remote_s3:main"
    try:
        with ZipFile(path) as wheel:
            # ZipInfo.filename normalizes backslashes on Windows. Inspect the
            # original central-directory spelling so malformed paths cannot hide.
            names = [member.orig_filename for member in wheel.infolist()]
            _require(len(names) == len(set(names)), "duplicate wheel archive member")
            for name in names:
                parts = PurePosixPath(name).parts
                _require(name and not name.startswith("/") and "\\" not in name and "\0" not in name
                         and all(part not in {"", ".", ".."} and ":" not in part
                                 for part in name.rstrip("/").split("/")),
                         f"unsafe wheel archive member: {name}")
                _require(not name.lower().endswith((".h", ".a", ".lib", ".pc", "_test.py"))
                         and not any(part.lower() in {"test", "tests", "check_packaging.py", "packaging_audit.py"}
                                     or part.lower().lstrip("_").startswith(("test_", "fault_"))
                                     or part.lower().endswith("_fixture.py") for part in parts),
                         f"development/test file in wheel: {name}")
            files = {name for name in names if not name.endswith("/")}
            metadata_paths = [name for name in files if re.fullmatch(r"[^/]+\.dist-info/METADATA", name)]
            _require(len(metadata_paths) == 1, "expected exactly one wheel METADATA")
            dist_info = metadata_paths[0].rsplit("/", 1)[0]
            for required in ("METADATA", "WHEEL", "RECORD", "entry_points.txt"):
                _require(f"{dist_info}/{required}" in files, f"missing wheel {required}")
            metadata = BytesParser(policy=policy.compat32).parsebytes(wheel.read(metadata_paths[0]))
            _require(not metadata.defects, "malformed wheel METADATA")
            name = _header(metadata, "Name")
            version = _header(metadata, "Version")
            _require(_normalized_name(name) == expected_name, f"unexpected project name: {name}")
            _require(dist_info == f"{expected_name.replace('-', '_')}-{version}.dist-info",
                     "dist-info directory disagrees with project name/version")
            _require(_header(metadata, "Requires-Python") == ">=3.10", "unexpected Requires-Python")
            requirements = [str(value).strip() for value in metadata.get_all("Requires-Dist", [])]
            if kind == "core":
                # Even conditional, optional or empty headers violate zero runtime deps.
                _require(not requirements, "core wheel must have no Requires-Dist headers")
                license_files = [str(value) for value in metadata.get_all("License-File", [])]
                _require(set(CORE_STRUCTURED_LICENSES) <= set(license_files),
                         "core wheel missing structured vendor license declarations")
                for license_file in CORE_STRUCTURED_LICENSES:
                    member = f"{dist_info}/licenses/{license_file}"
                    _require(member in files and wheel.read(member).strip(),
                             f"core wheel missing structured vendor notice: {license_file}")
            else:
                _require(len(requirements) == 1 and _adapter_requirement(requirements[0]),
                         "adapter must depend only on boto3>=1.35.69,<2")
            wheel_metadata = BytesParser(policy=policy.compat32).parsebytes(wheel.read(f"{dist_info}/WHEEL"))
            _require(not wheel_metadata.defects, "malformed WHEEL metadata")
            _require(_header(wheel_metadata, "Wheel-Version") == "1.0", "unexpected Wheel-Version")
            _require(_header(wheel_metadata, "Root-Is-Purelib").lower() == ("false" if kind == "core" else "true"),
                     "incorrect Root-Is-Purelib")
            entries = configparser.ConfigParser(interpolation=None, strict=True)
            entries.optionxform = str
            try:
                entries.read_string(wheel.read(f"{dist_info}/entry_points.txt").decode("utf-8"))
            except (UnicodeError, configparser.Error) as error:
                raise ValueError(f"malformed entry_points.txt: {error}") from error
            _require(entries.has_section("console_scripts")
                     and dict(entries.items("console_scripts")) == {script: entry},
                     f"expected console script {script} = {entry}")
            payload = {member for member in files if not member.startswith(dist_info + "/")}
            if kind == "core":
                _require(not payload & CORE_REMOVED, "removed legacy sync module must not be installed")
                _require(not payload & CORE_TEST_BRIDGES,
                         "test-only incremental S3 bridge must not be installed")
                extensions = {member for member in payload if NATIVE_CORE.fullmatch(member)}
                _require(len(extensions) == 1, "expected exactly one compiled daggerml/core.* native extension")
                sources = {member for member in payload if CORE_SOURCE.fullmatch(member)}
                _require(CORE_REQUIRED <= sources, f"missing core runtime sources: {sorted(CORE_REQUIRED - sources)}")
                for member in sources:
                    tree = ast.parse(wheel.read(member), filename=member)
                    for node in ast.walk(tree):
                        modules = ([alias.name for alias in node.names] if isinstance(node, ast.Import)
                                   else [node.module or ""] if isinstance(node, ast.ImportFrom) else [])
                        _require(not any(name.split(".")[0] == "sqlite3" for name in modules),
                                 f"production SQLite inventory must not be installed: {member}")
                expected_payload = sources | extensions
            else:
                expected_payload = {"dml_remote_s3.py"}
            _require(payload == expected_payload,
                     f"unexpected wheel payload: missing={sorted(expected_payload - payload)}, "
                     f"extra={sorted(payload - expected_payload)}")
            return {"kind": kind, "name": name, "version": version,
                    "requires_dist": requirements, "files": sorted(files)}
    except (BadZipFile, OSError, KeyError) as error:
        raise ValueError(f"cannot audit wheel {path}: {error}") from error

"""Test-only wheel contract audit; no installed package or build dependencies."""

import ast
import configparser
from email import policy
from email.parser import BytesParser
from hashlib import sha256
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
                        "profile_select", "profile_provenance", "profile_members", "profile_datums")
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
CORE_CAS_METHODS = ("cas_source_validate", "cas_snapshot_open", "cas_snapshot_info", "cas_snapshot_validate", "cas_snapshot_close",
                    "cas_publication_open", "cas_publication_info", "cas_publication_prepare",
                    "cas_publication_pack_count", "cas_publication_pack",
                    "cas_publication_stage", "cas_publication_publish", "cas_publication_close",
                    "cas_receipt_inspect_value", "cas_receipt_inspect", "cas_receipt_lookup",
                    "cas_receipt_lookup_validate", "cas_receipt_list",
                    "cas_admin_validate", "cas_admin_open", "cas_admin_info", "cas_admin_apply",
                    "cas_admin_finish", "cas_admin_recheck", "cas_admin_close",
                    "cas_gc_validate", "cas_gc_open", "cas_gc_inspect", "cas_gc_collect",
                    "cas_gc_info", "cas_gc_report", "cas_gc_removed_key", "cas_gc_finish", "cas_gc_close",
                    "cas_repack_open", "cas_repack_apply", "cas_repack_finish", "cas_repack_info", "cas_repack_close")
CORE_STRUCTURED_LICENSES = ("vendor/yyjson/LICENSE", "vendor/ryu/LICENSE-Apache2", "vendor/ryu/LICENSE-Boost", "vendor/miniz/LICENSE", "vendor/README.md")
MINIZ_LICENSE_SHA256 = "0115478d567121238cf6cc1c0c361926cf07a49d9e4c9e66da97fac6a01646b3"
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


# Current installed surface, not an inventory of historical names. Adding a
# runtime module or native method requires reviewing this boundary explicitly.
CORE_SOURCES = {f"daggerml/{name}.py" for name in (
    "__init__", "__main__", "builtin", "calls", "cli", "remote_adapter", "remotes",
    "_atomic_sync", "_completion", "_incremental_files", "_incremental_ssh", "_incremental_sync", "_merge",
    "_object_store", "_operation", "_porcelain", "_porcelain_batch", "_porcelain_builder",
    "_porcelain_datums", "_porcelain_errors", "_porcelain_maintenance", "_porcelain_nodes",
    "_porcelain_profiles", "_porcelain_remotes", "_porcelain_sync", "_porcelain_tracking",
    "_push_receipts", "_record_stream", "_remote_admin", "_staging_admin", "_state_admin",
    "_sync_driver", "_sync_files", "_sync_outcome", "_sync_ssh")}
CORE_BASE_METHODS = (
    "datum_decode", "datum_encode", "datum_members", "name_validate", "object_decode", "object_encode",
    "object_view_binding", "object_view_entry", "object_view_info", "object_view_parent",
    "push_receipt_inspect", "record_dependencies", "ref_updates_digest", "ref_updates_inspect",
    "repo_apply_batch_file_receipt", "repo_apply_tracking", "repo_close", "repo_compact",
    "repo_import_file", "repo_import_file_expected", "repo_import_file_expected_force",
    "repo_import_file_staged", "repo_import_file_tracking", "repo_import_file_tracking_batch_remote_expected",
    "repo_import_file_tracking_remote_expected", "repo_import_file_tracking_tag",
    "repo_import_file_tracking_tag_remote_expected", "repo_import_incremental_file_expected_receipt",
    "repo_import_incremental_file_tag_receipt", "repo_lookup_batch_push_receipt",
    "repo_lookup_incremental_file_push_receipt", "repo_lookup_incremental_file_tag_push_receipt",
    "repo_open", "repo_open_readonly", "repo_schema", "txn_abort", "txn_begin", "txn_check_integrity",
    "txn_collect_garbage", "txn_commit", "txn_export_file", "txn_export_record_file", "txn_import_frames_file", "txn_get_datum",
    "txn_get_object", "txn_index_create", "txn_index_delete_expected", "txn_index_get", "txn_index_list",
    "txn_index_update", "txn_lookup_node", "txn_push_receipt_delete_expected", "txn_push_receipt_get",
    "txn_push_receipt_list", "txn_push_receipt_prune_older_than", "txn_put_datum", "txn_put_object",
    "txn_ref_check_expected", "txn_ref_create", "txn_ref_delete_expected", "txn_ref_get", "txn_ref_list",
    "txn_ref_read_raw", "txn_ref_update", "txn_ref_update_expected", "txn_remote_apply_expected",
    "txn_remote_create", "txn_remote_delete_expected", "txn_remote_get", "txn_remote_list", "txn_stats",
    "txn_tag_create", "txn_tag_delete_expected", "txn_tag_get", "txn_tag_list",
    "txn_tracking_ref_advance_expected", "txn_tracking_ref_delete_expected", "txn_tracking_ref_get",
    "txn_tracking_ref_list", "txn_tracking_tag_advance_expected", "txn_tracking_tag_delete_expected",
    "txn_tracking_tag_get", "txn_tracking_tag_list", "uri_canonicalize")
CORE_METHODS = frozenset(CORE_BASE_METHODS + CORE_HISTORY_METHODS + CORE_MANIFEST_METHODS +
    CORE_MERGE_METHODS + CORE_PROFILE_METHODS + CORE_STRUCTURED_METHODS + CORE_OPERATION_METHODS +
    CORE_ADMIN_METHODS + CORE_SYNC_METHODS + CORE_ENDPOINT_METHODS + CORE_CAS_METHODS +
    CORE_CALLS_METHODS + CORE_AUTHOR_METHODS + CORE_BUILTIN_METHODS)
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


def audit_source(member, source):
    """Reject empty modules, duplicate client grammar and same-wheel fallbacks."""
    tree = ast.parse(source, filename=member)
    _require(any(not (isinstance(node, ast.Expr) and isinstance(node.value, ast.Constant)
                          and isinstance(node.value.value, str)) for node in tree.body),
             f"empty runtime module: {member}")
    core_names = {"core", "_core"}
    for node in ast.walk(tree):
        if isinstance(node, ast.ImportFrom):
            core_names.update(alias.asname or alias.name for alias in node.names if alias.name == "core")
    for node in ast.walk(tree):
        modules = ([alias.name for alias in node.names] if isinstance(node, ast.Import)
                   else [node.module or ""] if isinstance(node, ast.ImportFrom) else [])
        _require(not any(name.split(".")[0] == "sqlite3" for name in modules),
                 f"production SQLite inventory must not be installed: {member}")
        name = (node.id if isinstance(node, ast.Name) else node.attr if isinstance(node, ast.Attribute)
                else node.name if isinstance(node, (ast.FunctionDef, ast.ClassDef)) else None)
        _require(name != "native_capability", f"same-wheel native capability shim: {member}")
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.args:
            first = node.args[0]
            same_wheel = (isinstance(first, ast.Name) and first.id in core_names or
                          isinstance(first, ast.Attribute) and first.attr == "core")
            _require(not (same_wheel and (node.func.id == "hasattr" or
                         node.func.id == "getattr" and len(node.args) > 2)),
                     f"same-wheel native feature fallback: {member}")
        if member != "daggerml/cli.py" and isinstance(node, ast.Call):
            _require(not (isinstance(node.func, ast.Attribute) and isinstance(node.func.value, ast.Name)
                         and node.func.value.id == "json" and node.func.attr == "dumps"),
                     f"host adapter must use native structured encoding: {member}")
        if member == "daggerml/_incremental_sync.py":
            _require(not any(name.split(".")[0] == "argparse" for name in modules)
                     and not (isinstance(node, ast.FunctionDef) and node.name in {"main", "parser"}),
                     "redundant incremental client grammar must not be installed")
    return tree


def audit_wheel(path, kind):
    """Audit a core/adapter wheel, raising ValueError on a contract violation.

    Payload boundaries assert the reviewed current module set and reject test
    launchers, headers, static archives and SDKs. Returned data is JSON-serializable
    for the packaging runner's evidence log.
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
                _require(sha256(wheel.read(f"{dist_info}/licenses/vendor/miniz/LICENSE")).hexdigest() ==
                         MINIZ_LICENSE_SHA256, "core wheel miniz MIT notice differs from pinned exact bytes")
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
            _require(entries.sections() == ["console_scripts"]
                     and dict(entries.items("console_scripts")) == {script: entry},
                     f"expected console script {script} = {entry}")
            payload = {member for member in files if not member.startswith(dist_info + "/")}
            if kind == "core":
                extensions = {member for member in payload if NATIVE_CORE.fullmatch(member)}
                _require(len(extensions) == 1, "expected exactly one compiled daggerml/core.* native extension")
                sources = {member for member in payload if CORE_SOURCE.fullmatch(member)}
                _require(sources == CORE_SOURCES,
                         f"current core runtime sources differ: missing={sorted(CORE_SOURCES - sources)}, "
                         f"extra={sorted(sources - CORE_SOURCES)}")
                for member in sources:
                    audit_source(member, wheel.read(member))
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

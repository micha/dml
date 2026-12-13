"""Presentation adapters for native offline administration; no filesystem policy."""

import json
import struct

from . import core
from ._sync_files import SyncError

PROFILE = "dml-external-staging-admin-v1"
SIDECAR = ".dml-incremental-sync-v1"


def _counts(raw):
    states, files, directories, size, reinspect = struct.unpack("<QQQQ?", raw)
    return {"removed_states": states, "removed_files": files,
            "removed_directories": directories, "removed_bytes": size,
            "reinspection_required": reinspect}


def _native(method, *args):
    """Convert native diagnostics without deciding classification or authority."""
    try:
        return method(*args)
    except core.Error as error:
        try:
            status = error.args[0]
            if status in ("conflict", "integrity_error"):
                # Selection/guard failures retain the administration v1 status;
                # corrupt child contents are represented by native report issues.
                status = "invalid_state"
            elif status == "core_error" or (status == "resource_error" and
                                             getattr(error, "cause", None) == "storage_error"):
                status = getattr(error, "cause", status)
            result = SyncError(status, "native administration")
            for name in ("cause", "stage", "cleanup_native_code", "cleanup_detail", "admin_native_error"):
                if hasattr(error, name):
                    setattr(result, name, getattr(error, name))
            if hasattr(error, "cleanup_result"):
                result.cleanup_result = _counts(error.cleanup_result)
            if hasattr(error, "cleanup_plan"):
                result.cleanup_plan = json.loads(error.cleanup_plan)
                result.cleanup_paths = {kind: tuple(result.cleanup_plan[kind][:result.cleanup_result[count]])
                    for kind, count in (("files", "removed_files"), ("directories", "removed_directories"))}
        except MemoryError:
            # The preallocated native exception already owns the authoritative
            # plan, exact count bytes and primary diagnostic. Never replace it.
            raise error from None
        raise result from error
    except (TypeError, ValueError, UnicodeError):
        raise SyncError("invalid_argument", "administration arguments") from None


def inspect(repository):
    return json.loads(_native(core.admin_inspect, repository, core.ADMIN_STAGING))


def cleanup(repository, expected, quiescent):
    raw, removed = _native(core.admin_cleanup, repository, core.ADMIN_STAGING, expected, quiescent, False)
    report, counts = json.loads(raw), _counts(removed)
    return {"path": report["path"], **{name: counts[name] for name in
            ("removed_files", "removed_directories", "removed_bytes")}}

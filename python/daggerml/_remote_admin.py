"""Shared strict result validation for native remote maintenance RPCs."""

from ._sync_files import checked_digest, require

DAMAGE = ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges",
          "broken_unreachable_edges", "broken_unreachable_objects")
REPORT = {*DAMAGE, "refs", "reachable_objects", "intact_unreachable_objects"}
STATS = {"map_size", "page_size", "depth", "branch_pages", "leaf_pages", "overflow_pages", "entries",
         "snapshot_txn_id", "last_page_number", "last_txn_id", "max_readers", "num_readers", "schema",
         "datums", "nodes", "dags", "trees", "commits", "heads", "tags", "index", "tracking",
         "named_remotes", "push_receipts", "unknown_malformed"}


def _counts(value, keys=None):
    require(isinstance(value, dict) and (keys is None or value.keys() == set(keys))
            and all(type(count) is int and count >= 0 for count in value.values()),
            "remote maintenance counts", "protocol_error")


def validate_result(operation, result):
    require(isinstance(result, dict), "remote maintenance result", "protocol_error")
    if operation == "gc_inspect":
        require(result.keys() == {"report", "stats", "clean"} and type(result["clean"]) is bool,
                "remote integrity result", "protocol_error")
        _counts(result["report"], REPORT)
        _counts(result["stats"], STATS)
        require(result["clean"] == (not any(result["report"][key] for key in DAMAGE)),
                "remote integrity status", "protocol_error")
    elif operation == "gc_collect":
        _counts(result, {"removed"})
    elif operation == "staging_inspect":
        from ._staging_admin import PROFILE
        require(result.keys() == {"profile", "path", "present", "pieces", "manifests",
                                  "temporary", "issues", "cleanup_allowed", "token"}
                and result["profile"] == PROFILE and isinstance(result["path"], str)
                and type(result["present"]) is bool and type(result["cleanup_allowed"]) is bool
                and isinstance(result["issues"], list), "remote staging report", "protocol_error")
        for key in ("pieces", "manifests"):
            _counts(result[key], {"count", "bytes"})
        temporary = result["temporary"]
        require(isinstance(temporary, dict) and temporary.keys() == {"files", "directories", "bytes", "paths"}
                and isinstance(temporary["paths"], list)
                and all(isinstance(path, str) for path in temporary["paths"]),
                "remote staging temporary report", "protocol_error")
        _counts({key: temporary[key] for key in ("files", "directories", "bytes")})
        require(temporary["paths"] == sorted(set(temporary["paths"])),
                "remote staging temporary ordering", "protocol_error")
        for issue in result["issues"]:
            require(isinstance(issue, dict) and issue.keys() == {"path", "reason"}
                    and all(isinstance(value, str) for value in issue.values()),
                    "remote staging issue", "protocol_error")
        issues = [(issue["path"], issue["reason"]) for issue in result["issues"]]
        require(issues == sorted(set(issues)), "remote staging issue ordering", "protocol_error")
        require(result["cleanup_allowed"] == (not result["issues"]),
                "remote staging permission", "protocol_error")
        if result["cleanup_allowed"]:
            checked_digest(result["token"])
        else:
            require(result["token"] is None, "remote staging blocked token", "protocol_error")
    elif operation == "staging_cleanup":
        require(result.keys() == {"path", "removed_files", "removed_directories", "removed_bytes"}
                and isinstance(result["path"], str), "remote staging cleanup", "protocol_error")
        _counts({key: result[key] for key in ("removed_files", "removed_directories", "removed_bytes")})
    else:
        require(False, "remote maintenance operation", "invalid_argument")
    return result

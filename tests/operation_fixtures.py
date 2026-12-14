"""Current-v1 fixture producers; no historical saved-state reader."""

import os
from pathlib import Path
from uuid import uuid4


def selection(manifest):
    return {"root": manifest.root, "manifest_sha256": manifest.digest,
            "stream_sha256": manifest.stream_hash}


def local(path, label, updates):
    path = Path(path).resolve()
    # Pure recovery-validation fixtures need no receiving repository; real
    # transfer fixtures capture the existing destination's exact identity.
    identity = ("windows:" if os.name == "nt" else "posix:") + "0" * 64
    if (path / "data.mdb").exists():
        from daggerml import core
        identity = core.operation_path_identity(path, True).decode("ascii")
    return {"repository": str(path), "repository_identity": identity,
            "remote_name": label, "definition": None,
            "tracking_expected": [{key: row[key] for key in ("kind", "name", "expected")} for row in updates],
            "owned_directory": None}


def scalar(action, target, kind, name, expected, selected, *, operation_id=None,
           repository=None, label="upstream", force=False):
    updates = [{"kind": kind, "name": name, "op": "force_put" if force else "put",
                "expected": expected, "target": selected["root"]}]
    context = local(repository, label, updates) if repository is not None else None
    return {"profile": "dml-sync-operation-v1", "version": 1, "action": action,
            "target": target, "operation_id": uuid4().hex if operation_id is None else operation_id,
            "updates": updates, "roots": [selected["root"]],
            "pointers": [] if selected["stream_sha256"] is None else [{"ref_kind": kind, **selected}],
            "stream_sha256": selected["stream_sha256"], "manifest_sha256": selected["manifest_sha256"],
            "local": context}


def batch(action, target, updates, selected, *, operation_id=None, repository=None, label="upstream"):
    rows = sorted(updates, key=lambda row: (row["kind"], row["name"]))
    return {"profile": "dml-sync-operation-v1", "version": 1, "action": action,
            "target": target, "operation_id": uuid4().hex if operation_id is None else operation_id,
            "updates": rows, "roots": sorted({row["target"] for row in rows if row["target"] is not None}),
            "pointers": sorted(selected["pointers"], key=lambda p: (p["ref_kind"], p["root"])),
            "stream_sha256": selected["stream_sha256"], "manifest_sha256": selected["manifest_sha256"],
            "local": local(repository, label, rows) if repository is not None else None}


def receipt(intent, created_at):
    return {"intent": {**intent, "local": None}, "created_at": created_at}


def alter_scalar(value, **changes):
    """Alter current descriptor/selection fields together for negative fixtures."""
    import copy
    result = copy.deepcopy(value)
    row, = result["updates"]
    for key in ("ref", "expected", "root", "force"):
        if key in changes:
            field = {"ref": "name", "root": "target", "force": "op"}.get(key, key)
            row[field] = ("force_put" if changes[key] else "put") if key == "force" else changes[key]
    if "root" in changes:
        result["roots"] = [changes["root"]]
        if result["pointers"]:
            result["pointers"][0]["root"] = changes["root"]
    for key in ("manifest_sha256", "stream_sha256"):
        if key in changes:
            result[key] = changes[key]
            if result["pointers"]:
                result["pointers"][0][key] = changes[key]
    for key, item in changes.items():
        if key not in ("ref", "expected", "root", "force", "manifest_sha256", "stream_sha256"):
            result[key] = item
    return result

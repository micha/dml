"""Thin value and owning-handle adapters for native saved operations."""

import uuid

from . import core
from ._sync_files import SyncError, decoded, encoded

PROFILE = "dml-sync-operation-v1"
JSON_MAX = 256 << 10
STATE_MAX = 4096


def canonical(kind, value):
    try:
        return decoded(core.operation_canonicalize(kind, encoded(value, JSON_MAX)))
    except core.Error as error:
        raise SyncError(error.args[0], "operation " + kind) from error


def intent(value):
    return canonical("intent", value)


def digest(value):
    try:
        return core.operation_digest(encoded(value, JSON_MAX)).hex()
    except core.Error as error:
        raise SyncError(error.args[0], "operation intent") from error


def seal(value):
    return canonical("seal", {"profile": "dml-operation-seal-v1", "version": 1,
                              "intent_sha256": digest(value)})


def binding(value, receiver, destination=None):
    return canonical("binding", {"profile": "dml-operation-binding-v1", "version": 1,
        "intent_sha256": digest(value), "receiver_identity": receiver,
        "destination_identity": destination})


def marker(value, stage):
    return canonical("state", {"profile": "dml-operation-state-v1", "version": 1,
                              "intent_sha256": digest(value), "stage": stage})


def path_identity(path, repository=False):
    return core.operation_path_identity(path, repository).decode("ascii")


def directory_identity(path):
    return path_identity(path)


class State:
    """An owning native state handle; destroying it never discards saved files."""

    def __init__(self, path, value=None):
        self.handle = (core.operation_load(path) if value is None else
                       core.operation_create(path, encoded(value, JSON_MAX)))

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def close(self):
        core.operation_close(self.handle)

    @property
    def intent(self):
        return decoded(core.operation_intent(self.handle), maximum=JSON_MAX)

    @property
    def info(self):
        return core.operation_inspect(self.handle)

    def check_intent(self, value):
        if core.operation_intent(self.handle) != encoded(value, JSON_MAX):
            raise SyncError("integrity_error", "changed operation intent")

    def bind(self, receiver, destination=None, *, check=False):
        method = core.operation_check_binding if check else core.operation_bind
        method(self.handle, receiver.encode("ascii"), None if destination is None else destination.encode("ascii"))

    def mark(self, stage):
        methods = {"attempt": core.operation_attempt, "acknowledged": core.operation_acknowledge,
                   "completed": core.operation_complete, "paused": core.operation_pause,
                   "pre_mutation_failed": core.operation_pre_mutation_failed,
                   "outcome_unknown": core.operation_unknown}
        try:
            method = methods[stage]
        except KeyError:
            raise SyncError("invalid_argument", "operation stage") from None
        method(self.handle)


def classify(value, documents):
    names = ("binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json")
    return core.operation_classify(encoded(value, JSON_MAX), *[
        encoded(documents[name], STATE_MAX) if name in documents else None for name in names])


def local(repository, repository_identity, remote_name, updates, *, definition=None,
          owned_directory=None, guards=None):
    return {"repository": str(repository), "repository_identity": repository_identity,
            "remote_name": remote_name, "definition": definition,
            "tracking_expected": (guards if guards is not None else [
                {key: row[key] for key in ("kind", "name", "expected")} for row in updates]),
            "owned_directory": owned_directory}


def make(action, target, updates, selection, *, operation_id=None, local=None):
    rows = sorted(updates, key=lambda row: (row["kind"], row["name"]))
    return intent({"profile": PROFILE, "version": 1, "action": action, "target": target,
        "operation_id": uuid.uuid4().hex if operation_id is None else operation_id,
        "updates": rows, "roots": sorted({row["target"] for row in rows if row["target"] is not None}),
        "pointers": sorted(selection["pointers"], key=lambda row: (row["ref_kind"], row["root"])),
        "stream_sha256": selection["stream_sha256"], "manifest_sha256": selection["manifest_sha256"],
        "local": local})


def scalar(action, target, kind, name, expected, selection, *, operation_id=None,
           force=False, local=None):
    root = selection["root"]
    row = {"kind": kind, "name": name, "op": "force_put" if force else "put",
           "expected": expected, "target": root}
    pointer = {"ref_kind": kind, **{key: selection[key] for key in
                                  ("root", "manifest_sha256", "stream_sha256")}}
    return make(action, target, [row], {**selection, "pointers": [pointer]},
                operation_id=operation_id, local=local)


def receipt(value, created_at):
    return canonical("receipt", {"intent": {**value, "local": None}, "created_at": created_at})


def scalar_result(value, result):
    """Presentation only: a one-ref caller receives its selected commit ID."""
    row, = value["updates"]
    return result["tags" if row["kind"] == "tag" else "heads"][row["name"]]

"""Offline, exact-token administration of caller-owned sync state.

No endpoint is opened, no unknown file is read, and no symlink is followed.
Callers must stop every state user and keep path entries stable during cleanup.
This is not a lock or a hostile-filesystem security boundary.
"""

from dataclasses import dataclass, replace
import hashlib
import os
from pathlib import Path
import stat

from . import _staging_admin as staging, _operation as operation
from ._sync_files import SyncError, decoded, encoded, require

PROFILE = "dml-caller-state-admin-v1"
CLASSES = frozenset({"completed", "pre_mutation_failed", "paused", "outcome_unknown"})
SAFE = frozenset({"completed", "pre_mutation_failed"})
_METADATA = frozenset({"intent.json", "seal.json", "binding.json", "attempt.json",
                       "acknowledged.json", "completed.json", "lifecycle.json"})


@dataclass(frozen=True)
class StateIssue:
    path: str
    reason: str


@dataclass(frozen=True)
class StateEntry:
    path: str
    classification: str
    action: str | None = None
    profile: str | None = None
    operation_id: str | None = None
    issues: tuple[StateIssue, ...] = ()


@dataclass(frozen=True)
class StateReport:
    profile: str
    path: str
    entries: tuple[StateEntry, ...]
    token: str | None
    cleanup_allowed: bool
    removed_states: int = 0
    removed_files: int = 0
    removed_bytes: int = 0


def lifecycle(state, intent, classification):
    """Persist conservative evidence, atomically; only runtime callers write it."""
    import tempfile
    from ._sync_files import sync_directory
    require(classification in CLASSES, "state lifecycle", "invalid_argument")
    value = operation.marker(intent, classification)
    path = Path(state)
    if (path / "completed.json").exists() and classification != "completed":
        lifecycle_class(state, intent)
        return
    if classification == "completed":
        from ._sync_files import read_json, save_json
        completed = path / "completed.json"
        if completed.exists():
            require(read_json(completed, operation.STATE_MAX) == value, "changed completed marker", "invalid_state")
        else:
            save_json(completed, value, operation.STATE_MAX)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(prefix=".lifecycle-", dir=path, delete=False) as out:
            temporary = out.name
            out.write(encoded(value))
            out.flush()
            os.fsync(out.fileno())
        os.replace(temporary, path / "lifecycle.json")
        sync_directory(path)
    finally:
        if temporary is not None and os.path.exists(temporary):
            os.unlink(temporary)


def lifecycle_class(state, intent):
    from ._sync_files import read_json
    documents = {name: read_json(Path(state) / name, operation.STATE_MAX)
                 for name in ("binding.json", "attempt.json", "acknowledged.json", "completed.json", "lifecycle.json")
                 if (Path(state) / name).exists()}
    return _markers(documents, intent)


def _lifecycle(value, intent):
    value = operation.canonical("state", value)
    require(value["stage"] in CLASSES and value == operation.marker(intent, value["stage"]), "state lifecycle")
    return value["stage"]


def _markers(documents, intent):
    for stage in ("attempt", "acknowledged", "completed"):
        name = stage + ".json"
        if name in documents:
            require(documents[name] == operation.marker(intent, stage), "state marker identity")
    attempt = "attempt.json" in documents
    acknowledged = "acknowledged.json" in documents
    completed = "completed.json" in documents
    binding = documents.get("binding.json")
    if binding is not None:
        value = operation.canonical("binding", binding)
        expected = operation.binding(intent, value["receiver_identity"],
            intent["local"]["repository_identity"] if intent["action"] == "fetch" else None)
        require(value == expected, "state binding")
    require(not acknowledged or attempt and binding is not None and intent["action"] == "push", "orphan acknowledgment")
    require(not completed or attempt and binding is not None and (intent["action"] == "fetch" or acknowledged),
            "completion without integration evidence")
    classification = (_lifecycle(documents["lifecycle.json"], intent) if "lifecycle.json" in documents else
                      "completed" if completed else "outcome_unknown" if attempt else "paused")
    require(classification != "completed" or completed, "summary cannot invent completion")
    require(classification != "pre_mutation_failed" or not acknowledged,
            "pre-mutation failure contradicts acknowledgment")
    require(not completed or classification == "completed", "contradictory completion")
    return classification


class _Scan(staging._Scan):
    def __init__(self, path):
        super().__init__(path)
        self.path = self.repository
        self.entries, self.state_directories = [], []
        self.json = {}

    def __enter__(self):
        try:
            path = Path(self.path.anchor)
            directory = self.open_directory(path)
            for name in self.path.parts[1:]:
                path = path / name
                directory = self.open_directory(path, directory, name)
            self.root = directory
            self.record(".", directory.info, "directory")
            names = directory.names()
            self.single = bool(set(names) & _METADATA)
            if self.single:
                self.visit_state(directory, ".")
            else:
                for name in names:
                    info = directory.stat(name)
                    if staging._link(info) or not stat.S_ISDIR(info.st_mode):
                        self.entries.append(StateEntry(name, "corrupt_or_foreign", issues=(
                            StateIssue(name, staging._link(info) or "unexpected"),)))
                        continue
                    child = self.open_directory(directory.path / name, directory, name)
                    self.record(name, info, "directory")
                    self.state_directories.append(child)
                    self.visit_state(child, name)
            directory.attached()
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def metadata(self, directory, name, relative, info):
        maximum = operation.JSON_MAX if name == "intent.json" else operation.STATE_MAX
        if info.st_nlink != 1 or info.st_size > maximum:
            self.issue(relative, "hardlink" if info.st_nlink != 1 else "malformed")
            return
        with directory.file(name) as stream:
            require(staging._identity(staging._file_info(stream.fileno())) == staging._identity(info),
                    "state changed", "invalid_state")
            data = stream.read(maximum + 1)
            require(len(data) == info.st_size and
                    staging._identity(staging._file_info(stream.fileno())) == staging._identity(info),
                    "state changed", "invalid_state")
        require(staging._identity(directory.stat(name)) == staging._identity(info), "state changed", "invalid_state")
        self.record(relative, info, "metadata", hashlib.sha256(data).hexdigest())
        self.files.append((directory, name, info))
        self.json[name] = decoded(data)

    def visit_state(self, directory, relative):
        start = len(self.issues)
        self.json = {}
        before = directory.stat(".")
        for name in directory.names():
            child = name if relative == "." else relative + "/" + name
            info = directory.stat(name)
            if reason := staging._link(info):
                self.issue(child, reason)
            elif name in _METADATA and stat.S_ISREG(info.st_mode):
                try:
                    self.metadata(directory, name, child, info)
                except (SyncError, ValueError, UnicodeError, OSError):
                    self.issue(child, "malformed")
            elif name == "data" and stat.S_ISDIR(info.st_mode):
                data = self.open_directory(directory.path / name, directory, name)
                self.state_directories.append(data)
                # Reuse the staging no-follow scanner and canonical DMLM v1 validator.
                initial = len(self.directories)
                self.visit(data, child, "root")
                self.state_directories.extend(self.directories[initial:])
            else:
                self.issue(child, "unexpected")
        action = profile = operation_id = None
        classification = "corrupt_or_foreign"
        if len(self.issues) == start:
            try:
                from ._incremental_sync import validate_intent
                intent = validate_intent(self.json["intent.json"])
                require(self.json["intent.json"] == intent, "non-normalized saved intent")
                require(self.json["seal.json"] == operation.seal(intent), "state seal")
                action, profile = intent["action"], intent["profile"]
                operation_id = intent["operation_id"]
                classification = _markers(self.json, intent)
            except (SyncError, KeyError, TypeError, ValueError, RuntimeError, OSError):
                self.issue(relative, "invalid_state_envelope")
        require(staging._identity(before) == staging._identity(directory.stat(".")), "state changed", "invalid_state")
        issues = tuple(StateIssue(row["path"], row["reason"]) for row in self.issues[start:])
        if issues:
            classification = "corrupt_or_foreign"
        self.entries.append(StateEntry(relative, classification, action, profile, operation_id, issues))

    def report(self):
        foreign = any(row.classification == "corrupt_or_foreign" for row in self.entries)
        token = None if foreign else hashlib.sha256(encoded({"profile": PROFILE, "path": str(self.path),
            "entries": sorted(self.records, key=lambda row: row["path"])})).hexdigest()
        return StateReport(PROFILE, str(self.path), tuple(self.entries), token,
                           not foreign and all(row.classification in SAFE for row in self.entries))


def _path(path):
    try:
        value = os.fsdecode(os.fspath(path))
        require("\0" not in value, "state path", "invalid_argument")
        return value
    except (TypeError, ValueError):
        raise SyncError("invalid_argument", "state path") from None


def _inspect(path):
    with _Scan(_path(path)) as scan:
        return scan.report()


def _cleanup(path, expected, include_unresolved=False):
    require(type(include_unresolved) is bool, "include_unresolved must be bool", "invalid_argument")
    require(type(expected) is str and staging.HEX.fullmatch(expected), "state token", "invalid_argument")
    with _Scan(_path(path)) as scan:
        report = scan.report()
        require(report.token is not None and report.token == expected, "state guard", "invalid_state")
        require(include_unresolved or report.cleanup_allowed, "unresolved state requires acknowledgment", "invalid_state")
        removed_bytes = 0
        for directory, name, info in scan.files:
            directory.attached()
            require(staging._identity(directory.stat(name)) == staging._identity(info), "state changed", "invalid_state")
            directory.unlink(name)
            removed_bytes += info.st_size
        for directory in reversed(scan.state_directories):
            directory.attached()
            require(not directory.names(), "state changed", "invalid_state")
            directory.close()
            directory.parent.rmdir(directory.name)
        if scan.single:
            scan.root.attached()
            require(not scan.root.names(), "state changed", "invalid_state")
            scan.root.close()
            scan.root.parent.rmdir(scan.root.name)
        else:
            require(not scan.root.names(), "state changed", "invalid_state")
        return replace(report, removed_states=len(report.entries), removed_files=len(scan.files),
                       removed_bytes=removed_bytes)


def inspect_state(path):
    """Inspect one saved state or a parent of states, without executing it."""
    from ._porcelain_sync import _errors
    with _errors():
        return _inspect(path)


def cleanup_state(path, *, expected, include_unresolved=False):
    """Discard exactly inspected state; unresolved operations require acknowledgment."""
    from ._porcelain_sync import _errors
    with _errors():
        return _cleanup(path, expected, include_unresolved)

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

from . import _staging_admin as staging
from ._sync_files import SyncError, decoded, encoded, require

PROFILE = "dml-caller-state-admin-v1"
CLASSES = frozenset({"completed", "pre_mutation_failed", "paused", "outcome_unknown"})
SAFE = frozenset({"completed", "pre_mutation_failed"})
_METADATA = frozenset({"intent.json", "seal.json", "binding.json", "porcelain.json",
                       "porcelain-seal.json", "attempt.json", "acknowledged.json", "lifecycle.json"})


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
    value = {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest(),
             "classification": classification}
    value["lifecycle_sha256"] = hashlib.sha256(encoded(value)).hexdigest()
    path = Path(state)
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
    path = Path(state) / "lifecycle.json"
    if not path.exists():
        return "paused"
    return _lifecycle(read_json(path), intent)


def _lifecycle(value, intent):
    require(type(value) is dict and value.keys() == {"intent_sha256", "classification", "lifecycle_sha256"}
            and value["intent_sha256"] == hashlib.sha256(encoded(intent)).hexdigest()
            and type(value["classification"]) is str and value["classification"] in CLASSES
            and value["lifecycle_sha256"] == hashlib.sha256(encoded({
                "intent_sha256": value["intent_sha256"], "classification": value["classification"]})).hexdigest(),
            "state lifecycle")
    return value["classification"]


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
        if info.st_nlink != 1 or info.st_size > 256 << 10:
            self.issue(relative, "hardlink" if info.st_nlink != 1 else "malformed")
            return
        with directory.file(name) as stream:
            require(staging._identity(staging._file_info(stream.fileno())) == staging._identity(info),
                    "state changed", "invalid_state")
            data = stream.read((256 << 10) + 1)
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
                digest = hashlib.sha256(encoded(intent)).hexdigest()
                require(self.json["seal.json"] == {"intent_sha256": digest}, "state seal")
                action, profile = intent["action"], intent["profile"]
                operation_id = intent.get("operation_id")
                binding = self.json.get("binding.json")
                if binding is not None:
                    from ._sync_files import checked_digest
                    require(type(binding) is dict and binding.keys() == {
                        "intent_sha256", "receiver_identity", "destination_identity"}
                        and binding["intent_sha256"] == digest, "state binding")
                    checked_digest(binding["receiver_identity"])
                    if binding["destination_identity"] is not None:
                        checked_digest(binding["destination_identity"])
                porcelain = "porcelain.json" in self.json or "porcelain-seal.json" in self.json
                if porcelain:
                    # The same strict single/batch envelope and lifecycle validator
                    # used by explicit operation loading, after no-follow scanning.
                    from ._porcelain_sync import SyncOperation
                    operation = SyncOperation.load(directory.path)
                    operation_id = operation.operation_id
                else:
                    require(not ({"attempt.json", "acknowledged.json"} & self.json.keys()), "orphan state marker")
                classification = (_lifecycle(self.json["lifecycle.json"], intent)
                                  if "lifecycle.json" in self.json else
                                  "outcome_unknown" if "attempt.json" in self.json else "paused")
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

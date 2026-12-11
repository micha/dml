"""Explicit typed synchronization and caller-visible sealed recovery state.

The wire orchestrator owns transport/closure validation. This layer pins local
identity, definitions and guards, borrows live handles, and never retries an
uncertain publication or refreshes a saved guard.
"""

from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import shutil
from tempfile import mkdtemp
from types import SimpleNamespace
import uuid

from . import core, _incremental_sync as sync, remotes
from ._incremental_files import capture
from ._porcelain import Commit, Head, _name, _same_commit
from ._porcelain_errors import (
    ConflictError, DmlError, IntegrityError, InvalidArgumentError, InvalidStateError,
    OutcomeUnknownError, PausedError, StorageError, UnsupportedProfileError, translate,
)
from ._porcelain_remotes import Remote, _from_definition, _options
from ._sync_files import Files, MAP_SIZE, SyncError, checked_id, encoded, read_json, save_json


@contextmanager
def _errors(operation=None):
    try:
        yield
    except (core.Error, SyncError, OSError) as error:
        if isinstance(error, core.Error):
            result = translate(error)
            if error.args[0] == "invalid_state":
                result = ConflictError(result.detail, native_code=result.native_code)
        elif isinstance(error, SyncError):
            cls = {"paused": PausedError, "outcome_unknown": OutcomeUnknownError,
                   "invalid_state": ConflictError, "conflict": ConflictError,
                   "not_found": None, "invalid_argument": InvalidArgumentError,
                   "integrity_error": IntegrityError, "unsupported_profile": UnsupportedProfileError}.get(error.status, DmlError)
            if cls is None:
                from ._porcelain_errors import NotFoundError
                cls = NotFoundError
            result = cls("synchronization failed", status=error.status)
        else:
            result = StorageError("synchronization storage failure")
        result.operation = operation
        raise result from None
    except DmlError as error:
        if operation is not None:
            error.operation = operation
        raise


def _arguments(options_data):
    import json
    options = json.loads(options_data)
    return SimpleNamespace(map_size=MAP_SIZE, timeout=options.get("timeout", 120.0),
                           ssh_config=options.get("ssh_config"), manifest_cache=options.get("manifest_cache"),
                           piece_budget=options.get("piece_budget"), runtime_options=options.get("runtime_options", {}))


def _target(remote):
    return {"backend": remote.target.backend, **remote.target.target}


def _definition(intent):
    target = intent["target"]
    backend = target["backend"].encode("ascii")
    return backend, remotes.canonical_target(backend, {key: value for key, value in target.items() if key != "backend"})


def _configuration(remote, options):
    remote._repo._ensure_identity()
    data = _options(remote._options_data, options)
    args = _arguments(data)
    args.map_size = remote._repo._map_size
    if args.manifest_cache is not None and remote.target.backend in ("filesystem", "ssh"):
        raise InvalidArgumentError("manifest cache requires a CAS-store backend")
    return data, args


def _self_target(repo, target):
    if target["backend"] == "filesystem":
        try:
            same = os.path.samefile(Path(repo._path) / "data.mdb", Path(target["repository"]) / "data.mdb")
        except FileNotFoundError:
            same = False
        if same:
            raise InvalidArgumentError("filesystem self-synchronization is unsupported")
        from ._porcelain import _check_not_open
        _check_not_open(target["repository"])


def _tracking(tx, remote, kind, name):
    # Lists compare raw guarded values while validating the entire selected typed
    # namespace. A dangling old ID must not silently become an absent guard.
    getter = core.txn_tracking_tag_list if kind == "tag" else core.txn_tracking_ref_list
    for _, label, identifier in getter(tx, _name(remote)):
        if label == _name(name):
            return identifier.hex()
    return None


def _initial(remote, kind, name):
    _name(remote.name)
    _name(name)
    if kind not in ("head", "tag"):
        raise InvalidArgumentError("remote ref kind must be head or tag")
    with remote._repo._transaction() as tx:
        remote._check_current(tx)
        return _tracking(tx, remote.name, kind, name)


def _fresh_state(state):
    if state is None:
        return None
    try:
        path = Path(os.fspath(state))
        if os.path.lexists(path):
            raise InvalidStateError("state directory already exists")
        return path.resolve()
    except (TypeError, ValueError, OSError):
        raise InvalidArgumentError("state must be a fresh directory path") from None


def _allocate(state):
    if state is None:
        return Path(mkdtemp(prefix="dml-sync-")).resolve(), True
    state.mkdir()
    return state, False


def _identifier(value):
    if value is None:
        return uuid.uuid4().hex
    _name(value)
    return value


def _envelope(repo, remote, intent, expected, operation_id, owned, state_path):
    repo._ensure_identity()
    ownership = None
    if owned:
        directory = state_path.stat()
        ownership = {"path": str(state_path.resolve()), "device": directory.st_dev, "inode": directory.st_ino}
    return {"version": 1, "local_repository": str(repo._path), "local_identity": sync.receiver_identity(repo._path),
            "remote_name": remote.name, "tracking_expected": expected, "operation_id": operation_id,
            "owned": owned, "owned_directory": ownership, "intent_sha256": hashlib.sha256(encoded(intent)).hexdigest()}


def _save_envelope(path, envelope):
    save_json(path / "porcelain.json", envelope)
    save_json(path / "porcelain-seal.json", {"porcelain_sha256": hashlib.sha256(encoded(envelope)).hexdigest()})


def _load_envelope(path, intent):
    value = read_json(path / "porcelain.json")
    seal = read_json(path / "porcelain-seal.json")
    fields = {"version", "local_repository", "local_identity", "remote_name", "tracking_expected",
              "operation_id", "owned", "owned_directory", "intent_sha256"}
    if (type(value) is not dict or value.keys() != fields or type(value["version"]) is not int or value["version"] != 1
            or type(value["owned"]) is not bool or type(value["local_repository"]) is not str
            or not os.path.isabs(value["local_repository"])
            or seal != {"porcelain_sha256": hashlib.sha256(encoded(value)).hexdigest()}
            or value["intent_sha256"] != hashlib.sha256(encoded(intent)).hexdigest()):
        raise IntegrityError("changed porcelain operation envelope")
    ownership = value["owned_directory"]
    if value["owned"]:
        if (type(ownership) is not dict or ownership.keys() != {"path", "device", "inode"}
                or type(ownership["path"]) is not str or not os.path.isabs(ownership["path"])
                or any(type(ownership[field]) is not int or ownership[field] < 0 for field in ("device", "inode"))):
            raise IntegrityError("invalid operation directory ownership")
    elif ownership is not None:
        raise IntegrityError("caller-owned operation has automatic directory ownership")
    _name(value["remote_name"])
    _name(value["operation_id"])
    sync.checked_digest(value["local_identity"])
    checked_id(value["tracking_expected"], absent=True)
    if intent["action"] == "push":
        if intent["operation_id"] != value["operation_id"]:
            raise IntegrityError("operation identity differs from sealed push")
        if intent.get("ref_kind") != "tag" and intent["expected"] != value["tracking_expected"]:
            raise IntegrityError("operation tracking guard differs from sealed push")
    elif (intent["local_repository"] != value["local_repository"] or intent["remote_label"] != value["remote_name"]
          or intent["expected"] != value["tracking_expected"]):
        raise IntegrityError("operation destination differs from sealed fetch")
    return value


def _marker(intent, envelope, stage):
    return {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest(),
            "porcelain_sha256": hashlib.sha256(encoded(envelope)).hexdigest(),
            "root": intent["root"], "stage": stage}


def _validate_binding(path, intent, envelope):
    binding = path / "binding.json"
    if binding.exists():
        value = read_json(binding)
        if (type(value) is not dict or value.keys() != {"intent_sha256", "receiver_identity", "destination_identity"}
                or value["intent_sha256"] != envelope["intent_sha256"]
                or value["destination_identity"] != (envelope["local_identity"] if intent["action"] == "fetch" else None)):
            raise IntegrityError("changed operation receiver binding")
        sync.checked_digest(value["receiver_identity"])


class SyncOperation:
    """One sealed selection, never a refreshed target, guard or credential store."""

    def __init__(self, state, envelope, repository=None, options_data=b"{}"):
        self._state_path = Path(state)
        self._envelope = envelope
        self._repo = repository
        self._options_data = options_data
        self._attempted = False
        self._remote_acknowledged = False

    @property
    def state_path(self):
        return self._state_path

    @property
    def operation_id(self):
        return self._envelope["operation_id"]

    @property
    def remote_acknowledged(self):
        return self._remote_acknowledged

    def __repr__(self):
        return f"SyncOperation(operation_id={self.operation_id!r})"

    @classmethod
    def load(cls, state, *, repository=None, **options):
        with _errors():
            try:
                path = Path(os.fspath(state)).resolve()
            except (TypeError, ValueError):
                raise InvalidArgumentError("state must be a directory path") from None
            intent = sync.load_state(path)
            if intent["profile"] == "dml-atomic-sync-v1":
                from ._porcelain_batch import BatchSyncOperation
                return BatchSyncOperation.load(path, repository=repository, **options)
            envelope = _load_envelope(path, intent)
            # Loading is offline: attachment is checked only when resuming.
            operation = cls(path, envelope, repository, _options(b"{}", options))
            operation._restore(intent)
            return operation

    def _loaded(self):
        intent = sync.load_state(self.state_path)
        if _load_envelope(self.state_path, intent) != self._envelope:
            raise IntegrityError("operation envelope changed after load")
        self._restore(intent)
        return intent

    def _restore(self, intent):
        _validate_binding(self.state_path, intent, self._envelope)
        for name, stage in (("attempt.json", "attempt"), ("acknowledged.json", "acknowledged")):
            path = self.state_path / name
            if path.exists():
                if read_json(path) != _marker(intent, self._envelope, stage):
                    raise IntegrityError("changed operation lifecycle marker")
                if stage == "attempt":
                    self._attempted = True
                else:
                    if not self._attempted or intent["action"] != "push":
                        raise IntegrityError("acknowledgment without a push attempt")
                    self._remote_acknowledged = True

    def _mark(self, intent, stage):
        path = self.state_path / ("attempt.json" if stage == "attempt" else "acknowledged.json")
        value = _marker(intent, self._envelope, stage)
        if path.exists():
            if read_json(path) != value:
                raise IntegrityError("changed operation lifecycle marker")
        else:
            save_json(path, value)

    def _bound(self, repository, intent):
        from ._porcelain import Repository
        repo = self._repo if repository is None else repository
        if not isinstance(repo, Repository):
            raise InvalidStateError("resume requires an explicit open Repository")
        repo._ensure_writable()
        if sync.receiver_identity(repo._path) != self._envelope["local_identity"]:
            raise ConflictError("operation repository identity changed")
        backend, data = _definition(intent)
        remote = Remote(repo, self._envelope["remote_name"], _from_definition(backend, data))
        _self_target(repo, intent["target"])
        with repo._transaction() as tx:
            remote._check_current(tx)
        return repo, remote

    def discard(self, *, allow_unresolved=False):
        from ._state_admin import cleanup_state, inspect_state
        self._loaded()
        report = inspect_state(self.state_path)
        return cleanup_state(self.state_path, expected=report.token, include_unresolved=allow_unresolved)

    def _cleanup(self, classification="completed"):
        from ._state_admin import cleanup_state, inspect_state, lifecycle
        intent = sync.load_state(self.state_path)
        lifecycle(self.state_path, intent, classification)
        ownership = self._envelope["owned_directory"]
        if self._envelope["owned"] and self.state_path.exists():
            directory = self.state_path.stat()
            # An auto-state copied/moved into caller-owned storage is still a
            # usable operation, but its inherited flag cannot authorize deletion.
            if (str(self.state_path.resolve()) == ownership["path"]
                    and (directory.st_dev, directory.st_ino) == (ownership["device"], ownership["inode"])):
                report = inspect_state(self.state_path)
                cleanup_state(self.state_path, expected=report.token)

    def lookup(self, **options):
        with _errors(self):
            intent = self._loaded()
            if intent["action"] != "push":
                raise InvalidArgumentError("lookup requires a push operation")
            args = _arguments(_options(self._options_data, options))
            if intent["target"]["backend"] == "filesystem":
                from ._porcelain import _check_not_open
                _check_not_open(intent["target"]["repository"])
            with sync.endpoint(intent["target"], args) as endpoint:
                caps = sync.check_capabilities(endpoint.capabilities(), intent.get("ref_kind", "head"))
                binding = self.state_path / "binding.json"
                if binding.exists():
                    expected = {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest(),
                                "receiver_identity": caps["identity"], "destination_identity": None}
                    if read_json(binding) != expected:
                        raise ConflictError("operation receiver identity changed")
                result = endpoint.lookup(intent)
                checked_id(result)
                if result != intent["root"]:
                    raise IntegrityError("receipt returned a different selection")
            self._remote_acknowledged = True
            return bytes.fromhex(result)

    def resume(self, *, repository=None, **options):
        started = False
        try:
            with _errors(self):
                intent = self._loaded()
                repo, remote = self._bound(repository, intent)
                args = _arguments(_options(self._options_data, options))
                args.map_size = repo._map_size
                self._attempted = True
                self._mark(intent, "attempt")
                started = True
                result = sync.resume(self.state_path, args, local_handle=repo._handle,
                                     expected_remote=_definition(intent) if intent["action"] == "fetch" else None)
                checked_id(result)
                if result != intent["root"]:
                    raise IntegrityError("synchronization returned a different selection")
                if intent["action"] == "push":
                    # This point is after the endpoint context's successful close.
                    self._remote_acknowledged = True
                    self._mark(intent, "acknowledged")
                    try:
                        with repo._transaction(write=True) as tx:
                            remote._check_current(tx)
                            advance = (core.txn_tracking_tag_advance_expected if intent.get("ref_kind") == "tag"
                                       else core.txn_tracking_ref_advance_expected)
                            advance(tx, _name(remote.name), _name(intent["ref"]), bytes.fromhex(result),
                                    checked_id(self._envelope["tracking_expected"], absent=True))
                    except InvalidStateError as error:
                        raise ConflictError(error.detail, status=error.status, native_code=error.native_code) from error
                commit = Commit(repo, bytes.fromhex(result))
                self._cleanup()
                return commit
        except BaseException as error:
            # Before external execution we can prove there was no mutation. Once
            # execution starts, retain conservatively on every failure, not only
            # errors whose status happens to describe uncertainty.
            if not started and not self._attempted and not self.remote_acknowledged:
                self._cleanup("pre_mutation_failed")
            elif started and self.remote_acknowledged:
                from ._state_admin import lifecycle
                lifecycle(self.state_path, intent, "paused")
            if isinstance(error, DmlError):
                error.operation = self
            raise


def prepare(remote, source, *, state=None, operation_id=None, force=False, **options):
    if type(source) in (list, tuple):
        if type(force) is not bool:
            raise InvalidArgumentError("force must be boolean")
        from ._porcelain_batch import prepare as prepare_batch
        return prepare_batch(remote, **({"force": source} if force else {"push": source}),
                             state=state, operation_id=operation_id, **options)
    with _errors():
        repo = remote._repo
        repo._ensure_writable()
        commit = _same_commit(repo, source)
        if isinstance(source, Head):
            kind, name = "head", source.name
        elif isinstance(source, Commit) and source.tag_name is not None:
            kind, name = "tag", source.tag_name
        else:
            raise InvalidArgumentError("push requires a named Head or local-tag snapshot")
        _name(name)
        if type(force) is not bool or force and kind != "head":
            raise InvalidArgumentError("force is a boolean, heads-only option")
        operation_id = _identifier(operation_id)
        state = _fresh_state(state)
        data, args = _configuration(remote, options)
        target = _target(remote)
        _self_target(repo, target)
        expected = _initial(remote, kind, name)
        if force and expected is None:
            raise InvalidArgumentError("force requires an existing local tracking head lease")
        sync.prepare_capabilities(target, args, kind, force)
        path, owned = _allocate(state)
        try:
            manifest = capture(repo._path, commit.id, Files(path / "data"), args.map_size,
                               ref_kind=kind, repo_handle=repo._handle)
            intent = {**sync.ref_fields(kind), "action": "push", "target": target, "ref": name,
                      "expected": None if kind == "tag" else expected, "root": manifest.root,
                      "stream_sha256": manifest.stream_hash, "manifest_sha256": manifest.digest,
                      "operation_id": operation_id, **({"force": True} if force else {})}
            sync.save_state(path, intent)
            envelope = _envelope(repo, remote, intent, expected, operation_id, owned, path)
            _save_envelope(path, envelope)
            return SyncOperation(path, envelope, repo, data)
        except BaseException:
            if owned:
                shutil.rmtree(path)
            raise


def push(remote, source, *, state=None, operation_id=None, force=False, **options):
    return prepare(remote, source, state=state, operation_id=operation_id, force=force, **options).resume()


def fetch(selector, commit=None, *, state=None, operation_id=None, **options):
    with _errors():
        remote, kind, name = selector.remote, selector.kind, selector.name
        repo = remote._repo
        repo._ensure_writable()
        if commit is not None:
            if isinstance(commit, (Head, Commit)):
                commit = _same_commit(repo, commit).id
            if type(commit) is not bytes or len(commit) != 16:
                raise InvalidArgumentError("fetch commit must be an exact commit ID or same-Repository snapshot")
        operation_id = _identifier(operation_id)
        state = _fresh_state(state)
        data, args = _configuration(remote, options)
        target = _target(remote)
        _self_target(repo, target)
        expected = _initial(remote, kind, name)
        # Source selection has no local publication. Complete and clean-close it
        # before installing the resumable checkpoint; failures here need fresh
        # selection, not an incompletely sealed operation.
        with sync.endpoint(target, args) as endpoint:
            caps = sync.check_capabilities(endpoint.capabilities(), kind)
            selected = ((endpoint.tip_tag if kind == "tag" else endpoint.tip)(name)
                        if commit is None else commit.hex())
            checked_id(selected)
            selection = (endpoint.select_tag if kind == "tag" else endpoint.select)(name, selected)
            if (type(selection) is not dict or selection.keys() != {"root", "stream_sha256", "manifest_sha256"}
                    or selection["root"] != selected):
                raise IntegrityError("remote selection differs from requested commit")
        path, owned = _allocate(state)
        try:
            intent = {**sync.ref_fields(kind), "action": "fetch", "target": target, "ref": name,
                      "expected": expected, **selection, "local_repository": str(repo._path), "remote_label": remote.name}
            sync.save_state(path, intent)
            envelope = _envelope(repo, remote, intent, expected, operation_id, owned, path)
            _save_envelope(path, envelope)
            sync.bind_state(path, intent, caps, envelope["local_identity"])
            operation = SyncOperation(path, envelope, repo, data)
        except BaseException:
            if owned:
                shutil.rmtree(path)
            raise
    return operation.resume()


def fetch_all(remote, **options):
    from ._porcelain_batch import fetch_all as fetch_batch
    return fetch_batch(remote, **options)


def delete_ref(selector, **options):
    selector.remote._repo._ensure_writable()
    with _errors():
        if selector.kind not in ("head", "tag"):
            raise InvalidArgumentError("remote deletion requires a head or tag selector")
        remote = selector.remote
        _, args = _configuration(remote, options)
        target = _target(remote)
        _self_target(remote._repo, target)
        expected = _initial(remote, selector.kind, selector.name)
        if expected is None:
            raise InvalidStateError("remote deletion requires an existing local tracking ref")
        with sync.endpoint(target, args) as endpoint:
            sync.check_capabilities(endpoint.capabilities(), selector.kind)
            delete = endpoint.delete_tag if selector.kind == "tag" else endpoint.delete_head
            delete(selector.name, expected)
        # Original-target deletion may finish while metadata is retargeted. Do
        # not publish or prune any local row; report the stale pin explicitly.
        with remote._repo._transaction() as tx:
            remote._check_current(tx)

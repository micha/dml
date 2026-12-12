"""Atomic multi-ref porcelain with one sealed, explicitly resumable operation."""

import hashlib
import os
from pathlib import Path
import shutil

from . import core, _atomic_sync as batch, _incremental_sync as sync
from ._porcelain import Commit, Head, _name, _same_commit
from ._porcelain_remotes import RemoteRef, _options
from ._porcelain_errors import ConflictError, IntegrityError, InvalidArgumentError, InvalidStateError
from ._porcelain_sync import (SyncOperation, _errors, _configuration, _target, _self_target,
                             _fresh_state, _allocate, _identifier, _envelope, _tracking,
                             _arguments, _definition)
from ._sync_files import Files, checked_id, encoded, read_json, save_json


def _save(path, envelope):
    save_json(path / "porcelain.json", envelope, batch.JSON_MAX)
    save_json(path / "porcelain-seal.json", {"porcelain_sha256": hashlib.sha256(encoded(envelope)).hexdigest()})


def _load(path, intent):
    value = read_json(path / "porcelain.json", batch.JSON_MAX)
    seal = read_json(path / "porcelain-seal.json")
    fields = {"version", "local_repository", "local_identity", "remote_name", "tracking_expected",
              "operation_id", "owned", "owned_directory", "intent_sha256"}
    if (type(value) is not dict or value.keys() != fields or type(value["version"]) is not int or value["version"] != 2
            or type(value["owned"]) is not bool or type(value["local_repository"]) is not str
            or not os.path.isabs(value["local_repository"])
            or seal != {"porcelain_sha256": hashlib.sha256(encoded(value)).hexdigest()}
            or value["intent_sha256"] != hashlib.sha256(encoded(intent)).hexdigest()):
        raise IntegrityError("changed atomic operation envelope")
    _name(value["remote_name"])
    _name(value["operation_id"])
    sync.checked_digest(value["local_identity"])
    guards = value["tracking_expected"]
    if type(guards) is not list or len(guards) != len(intent["updates"]):
        raise IntegrityError("atomic operation tracking guards")
    for guard, row in zip(guards, intent["updates"]):
        if type(guard) is not dict or guard.keys() != {"kind", "name", "expected"} or (guard["kind"], guard["name"]) != (row["kind"], row["name"]):
            raise IntegrityError("atomic operation tracking identity")
        checked_id(guard["expected"], absent=True)
        if (intent["action"] == "fetch" or row["kind"] == "head" or row["op"] == "delete") and row["expected"] != guard["expected"]:
            raise IntegrityError("atomic operation guard differs from intent")
    ownership = value["owned_directory"]
    if value["owned"]:
        if (type(ownership) is not dict or ownership.keys() != {"path", "device", "inode"}
                or type(ownership["path"]) is not str or not os.path.isabs(ownership["path"])
                or any(type(ownership[key]) is not int or ownership[key] < 0 for key in ("device", "inode"))):
            raise IntegrityError("atomic operation ownership")
    elif ownership is not None:
        raise IntegrityError("caller-owned operation has automatic ownership")
    if intent["action"] == "push":
        if intent["operation_id"] != value["operation_id"]:
            raise IntegrityError("atomic operation ID changed")
    elif intent["local_repository"] != value["local_repository"] or intent["remote_label"] != value["remote_name"]:
        raise IntegrityError("atomic operation destination changed")
    return value


class BatchSyncOperation(SyncOperation):
    @classmethod
    def load(cls, state, *, repository=None, **options):
        with _errors():
            path = Path(os.fspath(state)).resolve()
            intent = sync.load_state(path)
            batch.validate_intent(intent)
            operation = cls(path, _load(path, intent), repository, _options(b"{}", options))
            operation._restore(intent)
            return operation

    def _marker(self, intent, stage):
        return {"intent_sha256": hashlib.sha256(encoded(intent)).hexdigest(),
                "porcelain_sha256": hashlib.sha256(encoded(self._envelope)).hexdigest(),
                "roots": intent["roots"], "stage": stage}

    def _restore(self, intent):
        binding = self.state_path / "binding.json"
        if binding.exists():
            expected = read_json(binding)
            if (type(expected) is not dict or expected.keys() != {"intent_sha256", "receiver_identity", "destination_identity"}
                    or expected["intent_sha256"] != self._envelope["intent_sha256"]
                    or expected["destination_identity"] != (self._envelope["local_identity"] if intent["action"] == "fetch" else None)):
                raise IntegrityError("atomic operation binding changed")
            sync.checked_digest(expected["receiver_identity"])
        for name, stage in (("attempt.json", "attempt"), ("acknowledged.json", "acknowledged")):
            path = self.state_path / name
            if path.exists():
                if read_json(path, batch.JSON_MAX) != self._marker(intent, stage):
                    raise IntegrityError("atomic operation lifecycle changed")
                if stage == "attempt":
                    self._attempted = True
                else:
                    if not self._attempted or intent["action"] != "push":
                        raise IntegrityError("atomic acknowledgement without push attempt")
                    self._remote_acknowledged = True

    def _mark(self, intent, stage):
        path = self.state_path / ("attempt.json" if stage == "attempt" else "acknowledged.json")
        marker = self._marker(intent, stage)
        if path.exists():
            if read_json(path, batch.JSON_MAX) != marker:
                raise IntegrityError("atomic operation marker changed")
        else:
            save_json(path, marker, batch.JSON_MAX)

    def _loaded(self):
        intent = sync.load_state(self.state_path)
        if _load(self.state_path, intent) != self._envelope:
            raise IntegrityError("atomic operation envelope changed after load")
        self._restore(intent)
        return intent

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
                caps = batch.check_endpoint(endpoint)
                binding = self.state_path / "binding.json"
                if binding.exists() and read_json(binding) != {
                        "intent_sha256": self._envelope["intent_sha256"], "receiver_identity": caps["identity"], "destination_identity": None}:
                    raise InvalidStateError("atomic receiver identity changed")
                result = endpoint.lookup_batch(intent)
                if result != batch.result_for(intent["updates"]):
                    raise IntegrityError("atomic receipt selection changed")
            self._remote_acknowledged = True
            return {kind: {name: bytes.fromhex(identifier) for name, identifier in values.items()} for kind, values in result.items()}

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
                if result != batch.result_for(intent["updates"]):
                    raise IntegrityError("atomic synchronization selection changed")
                if intent["action"] == "push":
                    self._remote_acknowledged = True
                    self._mark(intent, "acknowledged")
                    # One definition/ALL-tracking-CAS writer, only after clean ACK.
                    try:
                        with repo._transaction(write=True) as tx:
                            rows = [(core.REF_TAG if row["kind"] == "tag" else core.REF_HEAD,
                                     _name(row["name"]), checked_id(guard["expected"], absent=True),
                                     core.TRACKING_PUT, checked_id(row["target"]))
                                    for row, guard in zip(intent["updates"], self._envelope["tracking_expected"])
                                    if row["op"] != "delete"]
                            core.txn_remote_apply_expected(tx, _name(remote.name), _definition(intent),
                                                           core.REMOTE_KEEP, None, rows)
                    except InvalidStateError as error:
                        raise ConflictError(error.detail, status=error.status, native_code=error.native_code) from error
                commits = {kind: {name: Commit(repo, bytes.fromhex(identifier)) for name, identifier in values.items()}
                           for kind, values in result.items()}
                self._cleanup()
                return commits
        except BaseException:
            if not started and not self._attempted and not self.remote_acknowledged:
                self._cleanup("pre_mutation_failed")
            elif started and self.remote_acknowledged:
                from ._state_admin import lifecycle
                lifecycle(self.state_path, intent, "paused")
            raise


def _rows(remote, push, force, delete):
    rows = []
    for values, operation in ((push, "put"), (force, "force_put"), (delete, "delete")):
        if type(values) not in (list, tuple):
            raise InvalidArgumentError("batch operands must be lists or tuples")
        for value in values:
            if operation == "delete":
                if (not isinstance(value, RemoteRef) or value.remote._repo is not remote._repo
                        or value.remote.name != remote.name or value.remote.target != remote.target):
                    raise InvalidArgumentError("batch deletion requires a selector from this Remote")
                kind, name, target = value.kind, value.name, None
            else:
                source = _same_commit(remote._repo, value)
                if isinstance(value, Head):
                    kind, name = "head", value.name
                elif isinstance(value, Commit) and value.tag_name is not None:
                    kind, name = "tag", value.tag_name
                else:
                    raise InvalidArgumentError("batch push requires a named local head or tag")
                target = source.id.hex()
                if operation == "force_put" and kind != "head":
                    raise InvalidArgumentError("batch force is heads only")
            _name(name)
            rows.append({"kind": kind, "name": name, "op": operation, "expected": None, "target": target})
    # Validate duplicate identities before external IO or state creation.
    identities = [(row["kind"], row["name"]) for row in rows]
    if not 1 <= len(rows) <= 256 or len(set(identities)) != len(rows):
        raise InvalidArgumentError("batch needs 1..256 unique typed destinations")
    guards = []
    with remote._repo._transaction() as tx:
        remote._check_current(tx)
        for row in rows:
            expected = _tracking(tx, remote.name, row["kind"], row["name"])
            guards.append({"kind": row["kind"], "name": row["name"], "expected": expected})
            row["expected"] = None if row["kind"] == "tag" and row["op"] == "put" else expected
    batch.validate_updates(rows)
    return rows, guards


def prepare(remote, *, push=(), force=(), delete=(), state=None, operation_id=None, **options):
    remote._repo._ensure_writable()
    with _errors():
        rows, guards = _rows(remote, push, force, delete)
        operation_id = _identifier(operation_id)
        state = _fresh_state(state)
        data, args = _configuration(remote, options)
        target = _target(remote)
        _self_target(remote._repo, target)
        with sync.endpoint(target, args) as endpoint:
            batch.check_endpoint(endpoint)
            if force and "force_push" not in endpoint.features:
                raise sync.SyncError("unsupported_profile", "remote lacks guarded force support")
        path, owned = _allocate(state)
        try:
            selection = batch.capture_batch(remote._repo._path, rows, Files(path / "data"), args.map_size,
                                            repo_handle=remote._repo._handle)
            intent = {"profile": batch.PROFILE, "action": "push", "target": target, "updates": rows,
                      "operation_id": operation_id, **selection}
            sync.save_state(path, intent)
            envelope = {**_envelope(remote._repo, remote, intent, guards, operation_id, owned, path), "version": 2}
            _save(path, envelope)
            return BatchSyncOperation(path, envelope, remote._repo, data)
        except BaseException:
            if owned:
                shutil.rmtree(path)
            raise


def update(remote, *, push=(), force=(), delete=(), state=None, operation_id=None, **options):
    return prepare(remote, push=push, force=force, delete=delete, state=state, operation_id=operation_id, **options).resume()


def fetch_all(remote, *, state=None, operation_id=None, **options):
    remote._repo._ensure_writable()
    with _errors():
        operation_id = _identifier(operation_id)
        state = _fresh_state(state)
        data, args = _configuration(remote, options)
        target = _target(remote)
        _self_target(remote._repo, target)
        previous = {}
        with remote._repo._transaction() as tx:
            remote._check_current(tx)
            for kind, getter in (("head", core.txn_tracking_ref_list), ("tag", core.txn_tracking_tag_list)):
                for _, name, identifier in getter(tx, _name(remote.name)):
                    previous[kind, name.decode("ascii")] = identifier.hex()
        with sync.endpoint(target, args) as endpoint:
            caps = batch.check_endpoint(endpoint)
            refs = endpoint.list_refs()
            if type(refs) is not dict or refs.keys() != {"heads", "tags"}:
                raise IntegrityError("atomic typed source inventory")
            rows = []
            for namespace, kind in (("heads", "head"), ("tags", "tag")):
                if type(refs[namespace]) is not dict:
                    raise IntegrityError("atomic typed source inventory")
                for name, identifier in sorted(refs[namespace].items()):
                    _name(name)
                    checked_id(identifier)
                    rows.append({"kind": kind, "name": name, "op": "put", "expected": previous.get((kind, name)), "target": identifier})
            batch.validate_updates(rows, tracking=True)
            selection = endpoint.select_batch(rows)
            intent = {"profile": batch.PROFILE, "action": "fetch", "target": target, "updates": rows,
                      "local_repository": str(remote._repo._path), "remote_label": remote.name, **selection}
            batch.validate_intent(intent)
        path, owned = _allocate(state)
        try:
            sync.save_state(path, intent)
            guards = [{key: row[key] for key in ("kind", "name", "expected")} for row in rows]
            envelope = {**_envelope(remote._repo, remote, intent, guards, operation_id, owned, path), "version": 2}
            _save(path, envelope)
            sync.bind_state(path, intent, caps, envelope["local_identity"])
            operation = BatchSyncOperation(path, envelope, remote._repo, data)
        except BaseException:
            if owned:
                shutil.rmtree(path)
            raise
    return operation.resume()

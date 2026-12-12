"""Atomic multi-ref porcelain sharing the sole sealed operation contract."""

import os
from pathlib import Path
import shutil

from . import core, _atomic_sync as batch, _incremental_sync as sync, _operation as codec
from ._porcelain import Commit, Head, _name, _same_commit
from ._porcelain_remotes import RemoteRef, _options
from ._porcelain_errors import ConflictError, IntegrityError, InvalidArgumentError, InvalidStateError
from ._porcelain_sync import (SyncOperation, _errors, _configuration, _target, _self_target,
    _fresh_state, _allocate, _identifier, _envelope, _load_envelope, _tracking, _arguments, _definition)
from ._sync_files import Files, checked_id, read_json


class BatchSyncOperation(SyncOperation):
    @classmethod
    def load(cls, state, *, repository=None, **options):
        with _errors():
            path = Path(os.fspath(state)).resolve()
            intent = sync.load_state(path)
            operation = cls(path, _load_envelope(path, intent), repository, _options(b"{}", options))
            operation._restore(intent)
            return operation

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
                if binding.exists() and read_json(binding, codec.STATE_MAX) != codec.binding(intent, caps["identity"]):
                    raise InvalidStateError("atomic receiver identity changed")
                result = endpoint.lookup_batch(intent)
                if result != batch.result_for(intent["updates"]):
                    raise IntegrityError("atomic receipt selection changed")
            self._remote_acknowledged = True
            return {kind: {name: bytes.fromhex(identifier) for name, identifier in values.items()} for kind, values in result.items()}

    def resume(self, *, repository=None, **options):
        started = False
        intent = None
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
                    expected_remote=_definition(intent) if intent["action"] == "fetch" else None, batch_result=True)
                if result != batch.result_for(intent["updates"]):
                    raise IntegrityError("atomic synchronization selection changed")
                if intent["action"] == "push":
                    self._remote_acknowledged = True
                    self._mark(intent, "acknowledged")
                    try:
                        with repo._transaction(write=True) as tx:
                            rows = [(core.REF_TAG if row["kind"] == "tag" else core.REF_HEAD,
                                     _name(row["name"]), checked_id(guard["expected"], absent=True),
                                     core.TRACKING_PUT, checked_id(row["target"]))
                                    for row, guard in zip(intent["updates"], self._envelope["tracking_expected"])
                                    if row["op"] != "delete"]
                            core.txn_remote_apply_expected(tx, _name(remote.name), _definition(intent), core.REMOTE_KEEP, None, rows)
                    except InvalidStateError as error:
                        raise ConflictError(error.detail, status=error.status, native_code=error.native_code) from error
                commits = {kind: {name: Commit(repo, bytes.fromhex(identifier)) for name, identifier in values.items()}
                           for kind, values in result.items()}
                self._cleanup()
                return commits
        except BaseException:
            if intent is not None and not started and not self._attempted and not self.remote_acknowledged:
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
    identities = [(row["kind"], row["name"]) for row in rows]
    if not 1 <= len(rows) <= 256 or len(set(identities)) != len(rows):
        raise InvalidArgumentError("batch needs 1..256 unique typed destinations")
    rows.sort(key=lambda row: (row["kind"], row["name"]))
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
            selection = batch.capture_batch(remote._repo._path, rows, Files(path / "data"), args.map_size, repo_handle=remote._repo._handle)
            envelope = _envelope(remote._repo, remote, {"updates": rows, "target": target}, guards, operation_id, owned, path)
            intent = codec.make("push", target, rows, selection, operation_id=operation_id, local=envelope)
            sync.save_state(path, intent)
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
            selection = endpoint.select_batch(rows) if rows else None
        if not rows:
            # No operation exists without a selected update. Still guard the
            # captured named definition; do not create a partial saved intent.
            with remote._repo._transaction(write=True) as tx:
                remote._check_current(tx)
            return {"heads": {}, "tags": {}}
        path, owned = _allocate(state)
        try:
            guards = [{key: row[key] for key in ("kind", "name", "expected")} for row in rows]
            envelope = _envelope(remote._repo, remote, {"updates": rows, "target": target}, guards, operation_id, owned, path)
            intent = codec.make("fetch", target, rows, selection, operation_id=operation_id, local=envelope)
            sync.save_state(path, intent)
            sync.bind_state(path, intent, caps, envelope["repository_identity"])
            operation = BatchSyncOperation(path, envelope, remote._repo, data)
        except BaseException:
            if owned:
                shutil.rmtree(path)
            raise
    return operation.resume()

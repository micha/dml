"""Typed target metadata, offline selectors and explicit guarded synchronization."""

from collections.abc import MutableMapping
from contextlib import contextmanager
from dataclasses import dataclass
import json
import math
import os

from . import core, remotes
from ._porcelain import _name, _same_commit
from ._porcelain_errors import ConflictError, IntegrityError, InvalidArgumentError, InvalidStateError
from ._sync_files import SyncError, encoded


@contextmanager
def _target_errors():
    try:
        yield
    except SyncError as error:
        cls = IntegrityError if error.status == "integrity_error" else InvalidArgumentError
        # Never interpolate user target/runtime data into diagnostics.
        raise cls("remote target", status=error.status) from None


def _seal(descriptor, backend, target):
    if type(backend) is not str:
        raise InvalidArgumentError("remote backend must be a name string")
    try:
        name = _name(backend)
        with _target_errors():
            data = remotes.canonical_target(name, target)
    except (UnicodeError, RecursionError, TypeError, ValueError) as error:
        if isinstance(error, InvalidArgumentError):
            raise
        raise InvalidArgumentError("remote target") from None
    object.__setattr__(descriptor, "_backend", backend)
    object.__setattr__(descriptor, "_data", data)


@dataclass(frozen=True, init=False, repr=False)
class _Descriptor:
    _backend: str
    _data: bytes

    @property
    def backend(self):
        return self._backend

    @property
    def target(self):
        return json.loads(self._data)

    def __repr__(self):
        return f"{type(self).__name__}(backend={self.backend!r})"


@dataclass(frozen=True, init=False, repr=False)
class FilesystemRemote(_Descriptor):
    def __init__(self, repository):
        _seal(self, "filesystem", {"repository": repository})


@dataclass(frozen=True, init=False, repr=False)
class SshRemote(_Descriptor):
    def __init__(self, *, host):
        _seal(self, "ssh", {"host": host})


@dataclass(frozen=True, init=False, repr=False)
class S3Remote(_Descriptor):
    def __init__(self, *, bucket, prefix, region):
        _seal(self, "s3", {"bucket": bucket, "prefix": prefix, "region": region})


@dataclass(frozen=True, init=False, repr=False)
class PluginRemote(_Descriptor):
    def __init__(self, backend, target):
        if backend in ("filesystem", "ssh", "s3"):
            raise InvalidArgumentError("plugin backend cannot alias a built-in")
        _seal(self, backend, target)


_TYPES = (FilesystemRemote, SshRemote, S3Remote, PluginRemote)


def _descriptor(value):
    if type(value) not in _TYPES:
        raise InvalidArgumentError("expected a typed remote descriptor")
    return value


def _from_definition(backend, data):
    # Caller has validated stored bytes in its read/write transaction. Preserve
    # their exact canonical identity, without path resolution or endpoint IO.
    kind = {b"filesystem": FilesystemRemote, b"ssh": SshRemote, b"s3": S3Remote}.get(backend, PluginRemote)
    descriptor = object.__new__(kind)
    object.__setattr__(descriptor, "_backend", backend.decode("ascii"))
    object.__setattr__(descriptor, "_data", data)
    return descriptor


def _tracking(repo, values):
    try:
        rows = iter(values)
    except TypeError:
        raise InvalidArgumentError("expected tracking snapshot pairs") from None
    result, seen = [], set()
    for pair in rows:
        if len(result) >= core.TRACKING_UPDATE_MAX:
            raise InvalidArgumentError("tracking prune plan exceeds 256 rows", status="invalid_bounds")
        if type(pair) not in (tuple, list) or len(pair) != 2:
            raise InvalidArgumentError("expected tracking snapshot pair")
        name, snapshot = pair
        encoded_name = _name(name)
        if name in seen:
            raise InvalidArgumentError("duplicate tracking name")
        seen.add(name)
        result.append((encoded_name, _same_commit(repo, snapshot).id))
    return result


def _json_option(value):
    """Strict JSON with no custom coercions or diagnostics containing values."""
    if type(value) is dict:
        for key, item in value.items():
            if type(key) is not str:
                raise ValueError()
            _json_option(key)
            _json_option(item)
    elif type(value) is list:
        for item in value:
            _json_option(item)
    elif type(value) is str:
        if "\0" in value:
            raise ValueError()
        value.encode("utf-8", errors="strict")
    elif value is None or type(value) in (bool, int):
        pass
    elif type(value) is float and math.isfinite(value):
        pass
    else:
        raise ValueError()


def _options(previous, changes):
    result = json.loads(previous)
    try:
        for key, value in changes.items():
            if key not in ("timeout", "ssh_config", "pack_cache", "piece_budget", "runtime_options"):
                raise ValueError()
            if value is None:
                result.pop(key, None)
                continue
            if key == "timeout":
                if type(value) not in (int, float) or not math.isfinite(value) or not 0 < value <= 86400:
                    raise ValueError()
            elif key == "piece_budget":
                if type(value) is not int or value < 0:
                    raise ValueError()
            elif key in ("ssh_config", "pack_cache"):
                value = os.fspath(value)
                if type(value) is not str or not value:
                    raise ValueError()
                _json_option(value)
            else:
                if type(value) is not dict:
                    raise ValueError()
                _json_option(value)
                if len(encoded(value)) > 4096:
                    raise ValueError()
            result[key] = value
        # Immutable JSON bytes detach all nested caller-owned objects. No data
        # from here is ever fed into metadata, intent or state serialization.
        return encoded(result)
    except (ValueError, TypeError, UnicodeError, RecursionError, OverflowError):
        raise InvalidArgumentError("remote runtime options") from None


class Remotes(MutableMapping):
    """Create-only definitions; explicit fetch is sequential across named remotes."""

    def __init__(self, repo):
        self._repo = repo

    def __getitem__(self, name):
        key = _name(name)
        with self._repo._transaction() as tx, _target_errors():
            backend, data = remotes._read_definition(tx, key)
        return Remote(self._repo, name, _from_definition(backend, data))

    def __setitem__(self, name, descriptor):
        key, descriptor = _name(name), _descriptor(descriptor)
        with self._repo._transaction(write=True) as tx:
            core.txn_remote_create(tx, key, descriptor.backend.encode("ascii"), descriptor._data)

    def __delitem__(self, name):
        self.pop(name)

    def __iter__(self):
        with self._repo._transaction() as tx, _target_errors():
            names = [name.decode("ascii") for name, _, _ in remotes._list_definitions(tx)]
        return iter(names)

    def __len__(self):
        with self._repo._transaction() as tx, _target_errors():
            return len(remotes._list_definitions(tx))

    def pop(self, name, *default):
        if len(default) > 1:
            raise TypeError("pop accepts at most one default")
        key = _name(name)
        with self._repo._transaction(write=True) as tx, _target_errors():
            try:
                backend, data = remotes._read_definition(tx, key)
            except core.Error as error:
                if error.args[0] == "not_found" and default:
                    return default[0]
                raise
            core.txn_remote_delete_expected(tx, key, backend, data)
        return Remote(self._repo, name, _from_definition(backend, data))


    def fetch(self, **options):
        from ._porcelain_errors import DmlError
        _options(b"{}", options)
        result = {}
        for name in self:
            try:
                result[name] = self[name].fetch(**options)
            except DmlError as error:
                error.remote_name = name
                raise
        return result


@dataclass(frozen=True, repr=False)
class Remote:
    """One observed definition; external actions never refresh its pin."""

    _repo: object
    name: str
    target: _Descriptor
    _options_data: bytes = b"{}"

    @property
    def refs(self):
        self._repo._ensure_open()
        return _RemoteRefs(self)

    @property
    def options(self):
        return json.loads(self._options_data)

    def with_options(self, **options):
        self._repo._ensure_open()
        return Remote(self._repo, self.name, self.target, _options(self._options_data, options))

    def _check_current(self, tx):
        """Caller-owned transaction seam; never refreshes the original pin."""
        self._repo._ensure_open()
        with _target_errors():
            try:
                actual = remotes._read_definition(tx, _name(self.name))
            except core.Error as error:
                if error.args[0] == "not_found":
                    raise ConflictError("pinned remote definition was deleted") from None
                raise
        if actual != (self.target.backend.encode("ascii"), self.target._data):
            raise ConflictError("pinned remote definition changed")

    def _replace(self, replacement, heads, tags):
        self._repo._ensure_open()
        heads, tags = _tracking(self._repo, heads), _tracking(self._repo, tags)
        if len(heads) + len(tags) > core.TRACKING_UPDATE_MAX:
            raise InvalidArgumentError("tracking prune plan exceeds 256 rows", status="invalid_bounds")
        try:
            with self._repo._transaction(write=True) as tx:
                remotes._replace_in_transaction(tx, _name(self.name), self.target.backend.encode("ascii"),
                                                self.target._data, replacement, heads, tags)
        except InvalidStateError as error:
            raise ConflictError(error.detail, status=error.status, native_code=error.native_code) from error

    def delete(self, *, expected_tracking=(), expected_tracking_tags=()):
        self._replace(None, expected_tracking, expected_tracking_tags)

    def retarget(self, descriptor, *, expected_tracking=(), expected_tracking_tags=()):
        self._repo._ensure_open()
        descriptor = _descriptor(descriptor)
        self._replace((descriptor.backend.encode("ascii"), descriptor._data), expected_tracking, expected_tracking_tags)
        # Runtime credentials/options are scoped to the old endpoint, never
        # carried implicitly to a retargeted destination.
        return Remote(self._repo, self.name, descriptor)

    @property
    def receipts(self):
        from ._push_receipts import Receipts
        self._repo._ensure_open()
        return Receipts(self._repo, self)

    @property
    def staging(self):
        from ._porcelain_maintenance import Staging
        self._repo._ensure_open()
        return Staging(self._repo, self)

    def repack(self, *, pack_cache=None, timeout=120.0, runtime_options=None):
        from pathlib import Path
        from ._incremental_sync import endpoint, check_capabilities
        from ._object_store import ObjectStoreEndpoint
        from ._porcelain_errors import UnsupportedProfileError
        from ._porcelain_sync import _configuration, _errors, _target
        with _errors():
            self._repo._ensure_identity()
            if self.target.backend in ("filesystem", "ssh"):
                raise UnsupportedProfileError("repack requires a packed CAS endpoint")
            changes = {"timeout": timeout}
            if pack_cache is not None:
                changes["pack_cache"] = pack_cache
            if runtime_options is not None:
                changes["runtime_options"] = runtime_options
            _, options = _configuration(self, changes)
            if options.piece_budget is not None:
                raise InvalidArgumentError("repack rejects piece_budget")
            with self._repo._transaction() as tx:
                self._check_current(tx)
            cache = options.pack_cache or str(Path(self._repo._path) / ".dml-pack-cache")
            # Negotiate mode before applying a CAS-only cache option, so generic
            # repository adapters reject repack itself, not an incidental cache.
            options.pack_cache = None
            with endpoint(_target(self), options) as receiver:
                check_capabilities(receiver.capabilities())
                if not isinstance(receiver, ObjectStoreEndpoint):
                    raise UnsupportedProfileError("repack requires a packed CAS endpoint")
                if "get_range" not in receiver._driver_capabilities().get("features", ()):
                    raise UnsupportedProfileError("packed CAS repack requires ranged GET")
                options.pack_cache = receiver.pack_cache = cache
                return receiver.repack()

    def gc_inspect(self, *, deep=False):
        from ._porcelain_maintenance import remote_gc_inspect
        return remote_gc_inspect(self, deep=deep)

    def gc(self, *, expected=None, quiescent=False, deep=False):
        from ._porcelain_maintenance import remote_gc
        return remote_gc(self, expected=expected, quiescent=quiescent, deep=deep)

    def prepare(self, source, *, state=None, operation_id=None, force=False, **options):
        from ._porcelain_sync import prepare
        return prepare(self, source, state=state, operation_id=operation_id, force=force, **options)

    def push(self, source, *, state=None, operation_id=None, force=False, **options):
        from ._porcelain_sync import push
        return push(self, source, state=state, operation_id=operation_id, force=force, **options)

    def update(self, *, push=(), force=(), delete=(), state=None, operation_id=None, **options):
        from ._porcelain_batch import update
        return update(self, push=push, force=force, delete=delete, state=state, operation_id=operation_id, **options)

    def fetch(self, **options):
        from ._porcelain_sync import fetch_all
        return fetch_all(self, **options)

    def pull(self, head, *, ff_only=True, strict=False, state=None, operation_id=None, **options):
        from ._porcelain import Head
        if not isinstance(head, Head):
            raise InvalidArgumentError("pull requires a local Head")
        _same_commit(self._repo, head)
        if type(ff_only) is not bool:
            raise InvalidArgumentError("ff_only must be bool")
        if type(strict) is not bool:
            raise InvalidArgumentError("strict must be bool")
        pinned_id = head.id
        fetched = self.refs.heads[head.name].fetch(state=state, operation_id=operation_id, **options)
        if head.id != pinned_id:
            raise ConflictError("pull destination handle moved during fetch")
        return head.merge(fetched, ff_only=ff_only, strict=strict)

    def __repr__(self):
        return f"Remote(name={self.name!r}, backend={self.target.backend!r})"


@dataclass(frozen=True)
class _RemoteRefs:
    _remote: Remote

    @property
    def heads(self):
        return _RemoteNames(self._remote, "head")

    @property
    def tags(self):
        return _RemoteNames(self._remote, "tag")


@dataclass(frozen=True)
class _RemoteNames:
    _remote: Remote
    _kind: str

    def __iter__(self):
        raise TypeError("remote refs support explicit name selection only")

    def __getitem__(self, name):
        _name(name)
        self._remote._repo._ensure_open()
        return RemoteRef(self._remote, self._kind, name)


    def __delitem__(self, name):
        from ._porcelain_sync import delete_ref
        delete_ref(self[name])


@dataclass(frozen=True)
class RemoteRef:
    """A lazy typed selector, not a Commit or an observation of a remote tip."""

    remote: Remote
    kind: str
    name: str

    def fetch(self, commit=None, *, state=None, operation_id=None, **options):
        from ._porcelain_sync import fetch
        return fetch(self, commit, state=state, operation_id=operation_id, **options)

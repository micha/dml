"""Repository-local named endpoints; credentials and runtime options stay external.

Names/backends are native name-profile bytes. Targets are JSON objects (dict,
JSON str or JSON bytes), persisted as compact sorted-key ASCII JSON *without*
a redundant backend member. Mutating helpers own one write transaction; explicit
tracking-tip pairs opt in to pruning, never to blind namespace deletion.
"""

from contextlib import contextmanager
import json
import math

from . import core
from ._sync_files import SyncError, encoded
from ._incremental_sync import _validate_builtin_target

# Reserved at every object nesting level, including plugin targets. Plugin-specific
# secrets/options with other names remain forbidden by contract, not discoverable
# from arbitrary JSON; adapters validate their target schema during negotiation.
_EXTERNAL = frozenset({
    "backend", "runtime_options", "credentials", "credential", "ssh_config", "timeout",
    "manifest_cache", "piece_budget", "cache_directory", "cache_dir", "profile", "aws_profile",
    "access_key", "access_key_id", "secret_key", "secret_access_key", "session_token",
    "aws_access_key_id", "aws_secret_access_key", "aws_session_token", "password",
    "private_key", "tls", "tls_verify", "tls_ca", "endpoint_url",
})


def _reject(detail, status="invalid_argument"):
    raise SyncError(status, detail)


def _name(value):
    if not isinstance(value, bytes):
        _reject("remote name/backend")
    try:
        core.name_validate(value)
    except core.Error as error:
        raise SyncError("invalid_argument", "remote name/backend") from error
    return value


def _pairs(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate JSON member")
    return result


def _constant(value):
    raise ValueError("non-finite JSON number")


def _json_string(value):
    if "\0" in value:
        _reject("NUL in target string")
    value.encode("utf-8", errors="strict")  # Reject unpaired JSON surrogate escapes.


def _json_value(value):
    if isinstance(value, dict):
        for key, item in value.items():
            if not isinstance(key, str) or key.lower() in _EXTERNAL:
                _reject("runtime/credential/reserved target field")
            _json_string(key)
            _json_value(item)
    elif isinstance(value, list):
        for item in value:
            _json_value(item)
    elif isinstance(value, str):
        _json_string(value)
    elif not (value is None or isinstance(value, (bool, int)) or
              isinstance(value, float) and math.isfinite(value)):
        _reject("JSON target value")


def canonical_target(backend, target):
    """Return sealed canonical target bytes, validating built-in target schemas.

    Plugin backends accept any JSON object subject to the reserved external-field
    exclusions. This does not perform an adapter handshake or network access.
    """
    _name(backend)
    try:
        if isinstance(target, (str, bytes)):
            target = json.loads(target, object_pairs_hook=_pairs, parse_constant=_constant)
        if not isinstance(target, dict):
            _reject("target JSON object")
        _json_value(target)
        if backend in (b"filesystem", b"ssh", b"s3"):
            _validate_builtin_target({"backend": backend.decode("ascii"), **target})
        data = encoded(target)
        if len(data) > core.REMOTE_TARGET_MAX_SIZE:
            _reject("target size", "invalid_bounds")
        return data
    except (ValueError, TypeError, UnicodeError, RecursionError, OverflowError) as error:
        raise SyncError("invalid_argument", "target JSON") from error


def _decoded(backend, data):
    try:
        if canonical_target(backend, data) != data:
            _reject("noncanonical stored target", "integrity_error")
        return json.loads(data)
    except SyncError as error:
        raise SyncError("integrity_error", "stored target") from error


@contextmanager
def _transaction(repo, mode):
    txn = core.txn_begin(repo, mode)
    try:
        yield txn
        if mode == core.TXN_WRITE:
            core.txn_commit(txn)
    finally:
        core.txn_abort(txn)


def add_remote(repo, name, backend, target):
    """Create a definition; orphan tracking rows also prevent creation."""
    _name(name)
    data = canonical_target(backend, target)
    with _transaction(repo, core.TXN_WRITE) as txn:
        core.txn_remote_create(txn, name, backend, data)


def _read_definition(txn, name):
    """Read validated canonical bytes inside the caller's existing transaction."""
    backend, data = core.txn_remote_get(txn, name)
    _decoded(backend, data)
    return backend, data


def _list_definitions(txn):
    """Copy and validate definitions without opening or ending a transaction."""
    rows = core.txn_remote_list(txn)
    for _, backend, data in rows:
        _decoded(backend, data)
    return rows


def get_remote(repo, name):
    """Return (backend bytes, target dict); no endpoint is contacted."""
    _name(name)
    with _transaction(repo, core.TXN_READ) as txn:
        backend, data = _read_definition(txn, name)
    return backend, json.loads(data)


def list_remotes(repo):
    """Return copied (name bytes, backend bytes, target dict) rows in key order."""
    with _transaction(repo, core.TXN_READ) as txn:
        rows = _list_definitions(txn)
    return [(name, backend, json.loads(data)) for name, backend, data in rows]


def _tracking_pairs(expected_tracking):
    try:
        iterator = iter(expected_tracking)
    except TypeError as error:
        raise SyncError("invalid_argument", "expected tracking pairs") from error
    rows = []
    seen = set()
    for row in iterator:
        if len(rows) >= core.TRACKING_UPDATE_MAX:
            _reject("tracking prune plan exceeds 256 rows", "invalid_bounds")
        if not isinstance(row, (list, tuple)) or len(row) != 2:
            _reject("expected tracking pair")
        name, tip = row
        _name(name)
        if name in seen or not isinstance(tip, bytes) or len(tip) != 16:
            _reject("expected tracking tip")
        seen.add(name)
        rows.append((name, tip))
    return rows


def _replace_in_transaction(txn, name, expected_backend, expected_data,
                            replacement, heads=(), tags=()):
    """Apply already-validated canonical bytes/pairs in the caller's writer.

    Native failures poison that writer. The caller owns commit/abort; this seam
    never opens a nested transaction, refreshes expected bytes, or prunes a row
    not explicitly listed by kind and ID.
    """
    if len(heads) + len(tags) > core.TRACKING_UPDATE_MAX:
        _reject("tracking prune plan exceeds 256 rows", "invalid_bounds")
    rows = [(kind, tracking_name, tip, core.TRACKING_DELETE, None)
            for kind, pairs in ((core.REF_HEAD, heads), (core.REF_TAG, tags))
            for tracking_name, tip in pairs]
    core.txn_remote_apply_expected(txn, name, (expected_backend, expected_data),
        core.REMOTE_DELETE if replacement is None else core.REMOTE_REPLACE, replacement, rows)


def _replace(repo, name, expected_backend, expected_target, replacement,
             expected_tracking, expected_tracking_tags):
    _name(name)
    previous = canonical_target(expected_backend, expected_target)
    heads = _tracking_pairs(expected_tracking)
    tags = _tracking_pairs(expected_tracking_tags)
    if len(heads) + len(tags) > core.TRACKING_UPDATE_MAX:
        _reject("tracking prune plan exceeds 256 rows", "invalid_bounds")
    with _transaction(repo, core.TXN_WRITE) as txn:
        _replace_in_transaction(txn, name, expected_backend, previous,
                                replacement, heads, tags)


def remove_remote(repo, name, expected_backend, expected_target, *,
                  expected_tracking=(), expected_tracking_tags=()):
    """Atomically prune explicitly expected head/tag tips and remove a definition."""
    _replace(repo, name, expected_backend, expected_target, None,
             expected_tracking, expected_tracking_tags)


def retarget_remote(repo, name, expected_backend, expected_target, backend, target, *,
                    expected_tracking=(), expected_tracking_tags=()):
    """Atomically prune, compare/delete the old definition, then create the new one."""
    replacement = backend, canonical_target(backend, target)
    _replace(repo, name, expected_backend, expected_target, replacement,
             expected_tracking, expected_tracking_tags)

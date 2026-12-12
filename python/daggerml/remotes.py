"""Repository-local named endpoints; credentials and runtime options stay external.

Names/backends are native name-profile bytes. Targets are JSON objects (dict,
JSON str or JSON bytes), persisted as compact sorted-key ASCII JSON *without*
a redundant backend member. Mutating helpers own one write transaction; explicit
tracking-tip pairs opt in to pruning, never to blind namespace deletion.
"""

from contextlib import contextmanager
from . import core
from ._sync_files import SyncError, decoded, encoded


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


def canonical_target(backend, target):
    """Return sealed canonical target bytes, validating built-in target schemas.

    Plugin backends accept any JSON object subject to the reserved external-field
    exclusions. This does not perform an adapter handshake or network access.
    """
    _name(backend)
    try:
        if isinstance(target, str):
            target = target.encode("utf-8", errors="strict")
        elif not isinstance(target, bytes):
            target = encoded(target, core.REMOTE_TARGET_MAX_SIZE)
        return core.structured_target(backend, target)
    except core.Error as error:
        raise SyncError(error.args[0], "target JSON") from error
    except (ValueError, TypeError, UnicodeError, RecursionError, OverflowError) as error:
        raise SyncError("invalid_argument", "target JSON") from error


def _decoded(backend, data):
    try:
        core.structured_target(backend, data, True)
        return decoded(data)
    except (core.Error, SyncError) as error:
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
    return backend, decoded(data)


def list_remotes(repo):
    """Return copied (name bytes, backend bytes, target dict) rows in key order."""
    with _transaction(repo, core.TXN_READ) as txn:
        rows = _list_definitions(txn)
    return [(name, backend, decoded(data)) for name, backend, data in rows]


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

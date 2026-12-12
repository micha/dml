"""Timestamped receipt inspection and exact-byte guarded pruning.

Pruning relinquishes historical acknowledgement, not cancellation or ID reuse.
"""

import re
from . import core
from ._sync_files import SyncError, checked_name, decoded, encoded, require

TOKEN_MAX = 512 << 10
UINT64_MAX = (1 << 64) - 1
LIST_MAX = 10 << 20
_FIELDS = {"profile", "operation_id", "created_at", "updates", "updates_sha256", "roots", "stream_sha256", "token"}


def epoch(value):
    require(type(value) is int and 0 <= value <= UINT64_MAX, "epoch seconds", "invalid_argument")
    return value


def duration(text):
    """Strict positive integer duration, with an explicit s/m/h/d suffix."""
    match = re.fullmatch(r"([1-9][0-9]*)([smhd])", text) if isinstance(text, str) else None
    require(match is not None and len(match[1]) <= 20, "duration: positive <N>s|m|h|d", "invalid_argument")
    value = int(match[1]) * {"s": 1, "m": 60, "h": 3600, "d": 86400}[match[2]]
    require(value <= UINT64_MAX, "duration overflow", "invalid_argument")
    return value


def receipt_intent(value):
    from ._incremental_sync import validate_intent
    require(isinstance(value, dict) and "created_at" in value, "CAS receipt timestamp", "invalid_argument")
    epoch(value["created_at"])
    return validate_intent({key: item for key, item in value.items() if key != "created_at"})


def token_bytes(token):
    require(isinstance(token, str) and 0 < len(token) <= TOKEN_MAX
            and len(token) % 2 == 0 and all(ch in "0123456789abcdef" for ch in token),
            "receipt token", "invalid_argument")
    return bytes.fromhex(token)


def descriptor_inspection(updates):
    """Native publication validation, canonical descriptors, digest and roots."""
    try:
        return core.ref_updates_inspect(updates)
    except core.Error as error:
        raise SyncError(error.args[0], "publication descriptors") from error
    except (TypeError, ValueError, OverflowError) as error:
        raise SyncError("invalid_argument", "publication descriptors") from error


def inspection(operation_id, value):
    """Copy the sole native projection or project the unchanged CAS stored intent."""
    checked_name(operation_id)
    require(isinstance(value, bytes) and 0 < len(value) * 2 <= TOKEN_MAX,
            "receipt bytes", "invalid_argument")
    if value.startswith(b"DMLP"):
        try:
            return core.push_receipt_inspect(operation_id.encode("ascii"), value)
        except core.Error as error:
            raise SyncError(error.args[0], "native receipt") from error
    stored = decoded(value)
    intent = receipt_intent(stored)
    require(intent["action"] == "push" and intent["operation_id"] == operation_id
            and encoded(stored) == value, "CAS receipt identity", "invalid_argument")
    # The CAS metadata envelope and saved intent stay unchanged until M18.
    updates = intent["updates"] if intent["profile"] == "dml-atomic-sync-v1" else [{
        "kind": intent.get("ref_kind", "head"), "name": intent["ref"],
        "op": "force_put" if intent.get("force", False) else "put",
        "expected": intent["expected"], "target": intent["root"]}]
    return {"profile": "dml-push-receipt-v1", "operation_id": operation_id,
            "created_at": stored["created_at"], **descriptor_inspection(updates),
            "stream_sha256": intent["stream_sha256"], "token": value.hex()}


def validate_inspection(value):
    require(isinstance(value, dict) and value.keys() == _FIELDS,
            "receipt inspection fields", "protocol_error")
    try:
        epoch(value["created_at"])
        require(inspection(value["operation_id"], token_bytes(value["token"])) == value,
                "receipt inspection identity", "protocol_error")
    except SyncError as error:
        raise SyncError("protocol_error", "receipt inspection identity") from error
    return value


def listing(pairs):
    """Bound a complete copied report; never return a truncated success."""
    rows, size = [], len(b'{"ok":[]}')
    for operation_id, value in pairs:
        row = inspection(operation_id, value)
        size += len(encoded(row)) + bool(rows)
        require(size <= LIST_MAX, "receipt list envelope", "invalid_bounds")
        rows.append(row)
    return rows


def validate_listing(rows):
    require(isinstance(rows, list), "receipt list", "protocol_error")
    names = []
    for row in rows:
        validate_inspection(row)
        names.append(row["operation_id"])
    require(names == sorted(set(names)), "receipt list order", "protocol_error")
    require(len(encoded({"ok": rows})) <= LIST_MAX, "receipt list envelope", "invalid_bounds")
    return rows


class Receipts:
    """Copied inspections and explicit acknowledgement release, local or remote."""

    def __init__(self, repo, remote=None):
        self._repo, self._remote = repo, remote

    def _call(self, method, *args):
        from . import core
        from ._porcelain_sync import _errors, _configuration, _target, _self_target
        from ._incremental_sync import endpoint, check_capabilities
        with _errors():
            self._repo._ensure_identity()
            if method in ('prune_receipt', 'prune_receipts_older_than'):
                self._repo._ensure_writable()
            if self._remote is not None:
                remote = self._remote
                _, options = _configuration(remote, {})
                target = _target(remote)
                _self_target(self._repo, target)
                with self._repo._transaction() as tx:
                    remote._check_current(tx)
                with endpoint(target, options) as receiver:
                    check_capabilities(receiver.capabilities())
                    return getattr(receiver, method)(*args)
            with self._repo._transaction(write=method in ('prune_receipt', 'prune_receipts_older_than')) as tx:
                if method == 'list_receipts':
                    return listing((name.decode('ascii'), value) for name, value in core.txn_push_receipt_list(tx))
                if method == 'inspect_receipt':
                    return inspection(args[0], core.txn_push_receipt_get(tx, checked_name(args[0]).encode('ascii')))
                if method == 'prune_receipt':
                    return core.txn_push_receipt_delete_expected(tx, checked_name(args[0]).encode('ascii'), token_bytes(args[1]))
                return core.txn_push_receipt_prune_older_than(tx, epoch(args[0]))

    def list(self):
        from ._porcelain_maintenance import ReceiptInfo
        return [ReceiptInfo._from_dict(value) for value in self._call('list_receipts')]

    def inspect(self, operation_id):
        from ._porcelain_maintenance import ReceiptInfo
        return ReceiptInfo._from_dict(self._call('inspect_receipt', operation_id))

    def prune(self, operation_id, *, expected):
        return self._call('prune_receipt', operation_id, expected)

    def prune_older_than(self, older_than):
        import time
        from ._porcelain_sync import _errors
        with _errors():
            self._repo._ensure_writable()
            seconds = duration(older_than)
            now = int(time.time())
            if seconds > now:
                self._call('list_receipts')  # Still validate the pinned endpoint/definition.
                return 0
            return self._call('prune_receipts_older_than', now - seconds)

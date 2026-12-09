"""Copied receipt inspection records and exact, opaque pruning guards.

Tokens identify stored values, not generations. Pruning relinquishes historical
acknowledgement; it neither cancels an in-flight push nor permits ID reuse.
"""

from ._sync_files import checked_name, decoded, encoded, require

TOKEN_MAX = 16 << 10
_FIELDS = {"operation_id", "token", "ref", "expected", "root", "stream_sha256"}


def token_bytes(token):
    require(isinstance(token, str) and 0 < len(token) <= TOKEN_MAX
            and len(token) % 2 == 0 and all(ch in "0123456789abcdef" for ch in token),
            "receipt token", "invalid_argument")
    return bytes.fromhex(token)


def inspection(operation_id, value):
    """Project validated native DMLP bytes or canonical CAS intent bytes."""
    checked_name(operation_id)
    require(isinstance(value, bytes) and 0 < len(value) * 2 <= TOKEN_MAX,
            "receipt bytes", "invalid_argument")
    if value.startswith((b"DMLP\x01", b"DMLP\x04")):
        tag = value[4] == 4
        require(71 <= len(value) <= 198 and value[5] in ((0,) if tag else (0, 1))
                and (value[5] == 1 or value[6:22] == bytes(16)),
                "native receipt", "invalid_argument")
        try:
            ref = value[70:].decode("ascii")
        except UnicodeError:
            require(False, "native receipt name", "invalid_argument")
        fields = {"ref": checked_name(ref), "expected": value[6:22].hex() if value[5] else None,
                  "root": value[22:38].hex(), "stream_sha256": value[38:70].hex()}
        if tag:
            fields["ref_kind"] = "tag"
    else:
        from ._incremental_sync import validate_intent
        intent = validate_intent(decoded(value))
        require(intent["action"] == "push" and intent["operation_id"] == operation_id
                and encoded(intent) == value, "CAS receipt identity", "invalid_argument")
        fields = {key: intent[key] for key in ("ref", "expected", "root", "stream_sha256")}
        if intent.get("ref_kind") == "tag":
            fields["ref_kind"] = "tag"
    return {"operation_id": operation_id, "token": value.hex(), **fields}


def validate_inspection(value):
    require(isinstance(value, dict) and value.keys() == (_FIELDS | {"ref_kind"} if value.get("ref_kind") == "tag" else _FIELDS),
            "receipt inspection fields", "protocol_error")
    require(inspection(value["operation_id"], token_bytes(value["token"])) == value,
            "receipt inspection identity", "protocol_error")
    return value


def validate_listing(rows):
    require(isinstance(rows, list), "receipt list", "protocol_error")
    names = []
    for row in rows:
        validate_inspection(row)
        names.append(row["operation_id"])
    require(names == sorted(set(names)), "receipt list order", "protocol_error")
    return rows

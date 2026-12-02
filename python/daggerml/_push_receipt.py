"""Operand files shared by the filesystem and SSH receipted-push commands."""

from hashlib import sha256
import json
import os
import re
from typing import NamedTuple


NAME = re.compile(rb"[a-zA-Z0-9][a-zA-Z0-9._-]{0,127}")
DIGEST_SIZE = 32
_PROFILE = "guarded-head-dmlb-v1"
_FILE_LIMIT = 1024
_FIELDS = {"profile", "operation_id", "destination_ref", "expected", "selected", "bundle_sha256"}


class LookupFileError(Exception):
    pass


class Operands(NamedTuple):
    operation_id: bytes
    destination_ref: bytes
    expected: bytes | None
    selected: bytes
    bundle_sha256: bytes


def save_lookup(path, operation_id, destination_ref, expected, selected, bundle):
    if not NAME.fullmatch(operation_id) or not NAME.fullmatch(destination_ref):
        raise LookupFileError("invalid_argument: expected DML names for operation ID and destination head")
    payload = json.dumps({
        "profile": _PROFILE,
        "operation_id": operation_id.decode("ascii"),
        "destination_ref": destination_ref.decode("ascii"),
        "expected": "absent" if expected is None else expected.hex(),
        "selected": selected.hex(),
        "bundle_sha256": sha256(bundle).hexdigest(),
    }).encode("ascii") + b"\n"
    try:
        with open(path, "xb") as stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
    except OSError as error:
        raise LookupFileError(f"storage_error: could not save lookup operands: {error}") from error


def _unique_fields(pairs):
    values = dict(pairs)
    if len(values) != len(pairs):
        raise ValueError
    return values


def _hex_bytes(text, length):
    if not re.fullmatch(r"[0-9a-fA-F]+", text) or len(text) != 2 * length:
        raise ValueError
    return bytes.fromhex(text)


def load_lookup(path):
    try:
        with open(path, "rb") as stream:
            payload = stream.read(_FILE_LIMIT + 1)
    except OSError as error:
        raise LookupFileError(f"storage_error: could not read lookup operands: {error}") from error
    try:
        if len(payload) > _FILE_LIMIT:
            raise ValueError
        fields = json.loads(payload.decode("ascii"), object_pairs_hook=_unique_fields)
        if (not isinstance(fields, dict) or fields.keys() != _FIELDS or fields["profile"] != _PROFILE
                or not all(isinstance(value, str) for value in fields.values())):
            raise ValueError
        operation_id = fields["operation_id"].encode("ascii")
        name = fields["destination_ref"].encode("ascii")
        if not NAME.fullmatch(operation_id) or not NAME.fullmatch(name):
            raise ValueError
        expected = None if fields["expected"] == "absent" else _hex_bytes(fields["expected"], 16)
        return Operands(operation_id, name, expected, _hex_bytes(fields["selected"], 16),
                        _hex_bytes(fields["bundle_sha256"], DIGEST_SIZE))
    except (ValueError, RecursionError) as error:
        raise LookupFileError("invalid_argument: malformed lookup operands") from error

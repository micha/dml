"""Read-only decoding of native datums for the local repository porcelain."""

from dataclasses import dataclass
import struct

from . import core
from ._porcelain_errors import IntegrityError, InvalidArgumentError, translate


@dataclass(frozen=True)
class Uri:
    """A canonical URI value, distinct from an ordinary decoded STRING."""

    text: str

    def __post_init__(self):
        if type(self.text) is not str:
            raise InvalidArgumentError("Uri requires a string")
        try:
            canonical = core.uri_canonicalize(self.text.encode("utf-8"))
        except core.Error as error:
            raise translate(error) from error
        except UnicodeError as error:
            raise InvalidArgumentError(f"invalid URI: {error}") from error
        object.__setattr__(self, "text", canonical.decode("ascii"))

    def __str__(self):
        return self.text


@dataclass(frozen=True, eq=False)
class _Datum:
    kind: int
    packed: bytes | None
    members: tuple = ()


def _children(datum):
    if datum.kind == core.DATUM_MAP:
        return tuple(part for pair in datum.members for part in pair)
    return datum.members


def _read_datum(tx, identifier):
    """Copy one native value graph without using Python's recursion stack."""
    cache, active, pending = {}, {}, [(identifier, False)]
    while pending:
        current, leaving = pending.pop()
        if current in cache:
            continue
        if leaving:
            kind, ids = active.pop(current)
            if kind == core.DATUM_MAP:
                members = tuple((cache[key], cache[value]) for key, value in ids)
            else:
                members = tuple(cache[item] for item in ids)
            cache[current] = _Datum(kind, None, members)
            continue
        if current in active:
            raise IntegrityError("cycle in datum collection graph")
        packed = core.txn_get_datum(tx, current)
        _, kind = core.datum_decode(packed)
        if kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP):
            ids = core.datum_members(packed)
            active[current] = (kind, ids)
            children = tuple(part for pair in ids for part in pair) if kind == core.DATUM_MAP else ids
            pending.append((current, True))
            pending.extend((item, False) for item in reversed(children))
        else:
            cache[current] = _Datum(kind, packed)
    return cache[identifier]


def _decode_scalar(datum):
    kind = datum.kind
    payload, _ = core.datum_decode(datum.packed)
    if kind == core.DATUM_NULL:
        return None
    if kind == core.DATUM_BOOL:
        return bool(payload[0])
    if kind == core.DATUM_I64:
        return int.from_bytes(payload, "little", signed=True)
    if kind == core.DATUM_F64:
        return struct.unpack("<d", payload)[0]
    if kind == core.DATUM_BYTES:
        return payload
    if kind == core.DATUM_STRING:
        return payload.decode("utf-8")
    if kind == core.DATUM_URI:
        return Uri(payload.decode("ascii"))
    raise IntegrityError("unknown datum kind")


def _decode(datum):
    """Return fresh Python containers, refusing lossy SET/MAP projections."""
    pending, values = [(datum, False)], []
    while pending:
        current, leaving = pending.pop()
        if current.packed is not None:
            values.append(_decode_scalar(current))
            continue
        if not leaving:
            pending.append((current, True))
            pending.extend((item, False) for item in reversed(_children(current)))
            continue
        count = len(current.members) * (2 if current.kind == core.DATUM_MAP else 1)
        children = values[-count:] if count else []
        if count:
            del values[-count:]
        if current.kind == core.DATUM_LIST:
            value = children
        elif current.kind == core.DATUM_SET:
            try:
                value = set(children)
            except TypeError as error:
                raise ValueError("DML SET contains an unhashable member") from error
            if len(value) != len(current.members):
                raise ValueError("DML SET members collapse under Python equality")
        else:
            try:
                value = dict(zip(children[::2], children[1::2]))
            except TypeError as error:
                raise ValueError("DML MAP contains an unhashable key") from error
            if len(value) != len(current.members):
                raise ValueError("DML MAP keys collapse under Python equality")
        values.append(value)
    return values[0]

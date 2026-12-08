"""Strict, dependency-free datum input and decoding for the local porcelain."""

from dataclasses import dataclass
from itertools import zip_longest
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


@dataclass(frozen=True, init=False)
class Map:
    """Explicit MAP pairs, including unhashable or Python-equal distinct keys."""

    pairs: tuple

    def __init__(self, pairs):
        try:
            copied = tuple(tuple(pair) for pair in pairs)
        except TypeError as error:
            raise InvalidArgumentError("Map requires key/value pairs") from error
        if any(len(pair) != 2 for pair in copied):
            raise InvalidArgumentError("Map requires key/value pairs")
        object.__setattr__(self, "pairs", copied)


@dataclass(frozen=True, init=False)
class Set:
    """Explicit SET members without Python equality or hashability restrictions."""

    items: tuple

    def __init__(self, items):
        try:
            object.__setattr__(self, "items", tuple(items))
        except TypeError as error:
            raise InvalidArgumentError("Set requires an iterable") from error


@dataclass(frozen=True, eq=False)
class _Key:
    """Canonical structural identity with iterative equality and ordering.

    Scalar packed bytes are already native-canonical. Collection keys are only
    an in-memory validation/cache aid: native IDs and SET/MAP storage ordering
    are still computed exclusively by the core during publication.
    """

    kind: int
    packed: bytes | None
    children: tuple = ()

    def __post_init__(self):
        object.__setattr__(self, "_hash", hash((self.kind, self.packed,
                                              tuple(hash(child) for child in self.children))))

    def __hash__(self):
        return self._hash

    def __eq__(self, other):
        if not isinstance(other, _Key):
            return False
        pending, seen = [(self, other)], set()
        while pending:
            left, right = pending.pop()
            if left is right or (id(left), id(right)) in seen:
                continue
            if (left._hash != right._hash or left.kind != right.kind or left.packed != right.packed or
                    len(left.children) != len(right.children)):
                return False
            seen.add((id(left), id(right)))
            pending.extend(zip(left.children, right.children))
        return True

    def _tokens(self):
        pending = [self]
        while pending:
            key = pending.pop()
            if key is None:
                yield (2, 0)
            else:
                yield (0, key.kind)
                if key.packed is not None:
                    yield (1, key.packed)
                else:
                    pending.append(None)
                    pending.extend(reversed(key.children))

    def __lt__(self, other):
        if self._hash != other._hash:
            return self._hash < other._hash
        for left, right in zip_longest(self._tokens(), other._tokens()):
            if left != right:
                return left is None or (right is not None and left < right)
        return False


@dataclass(frozen=True, eq=False)
class _Datum:
    kind: int
    packed: bytes | None
    members: tuple = ()
    key: _Key | None = None


def _scalar(value):
    kind = {
        type(None): core.DATUM_NULL,
        bool: core.DATUM_BOOL,
        int: core.DATUM_I64,
        float: core.DATUM_F64,
        bytes: core.DATUM_BYTES,
        str: core.DATUM_STRING,
        Uri: core.DATUM_URI,
    }.get(type(value))
    if kind is None:
        raise InvalidArgumentError(f"unsupported Python datum type: {type(value).__name__}")
    if type(value) is int and not -(1 << 63) <= value < (1 << 63):
        raise InvalidArgumentError("integer is outside signed 64-bit range")
    if type(value) is str:
        try:
            value = value.encode("utf-8")
        except UnicodeError as error:
            raise InvalidArgumentError("string is not valid UTF-8") from error
    elif type(value) is Uri:
        value = value.text.encode("ascii")
    try:
        packed = core.datum_encode(kind, value)
    except core.Error as error:
        raise translate(error) from error
    return _Datum(kind, packed, key=_Key(kind, packed))


def _collection(kind, members):
    members = tuple(members)
    if kind == core.DATUM_MAP:
        keys = [key.key for key, _ in members]
        if len(set(keys)) != len(keys):
            raise InvalidArgumentError("duplicate canonical MAP key")
        ordered = sorted((key.key, value.key) for key, value in members)
        signature = tuple(part for pair in ordered for part in pair)
    else:
        keys = tuple(member.key for member in members)
        if kind == core.DATUM_SET:
            if len(set(keys)) != len(keys):
                raise InvalidArgumentError("duplicate canonical SET member")
            signature = tuple(sorted(keys))
        else:
            signature = keys
    return _Datum(kind, None, members, _Key(kind, None, signature))


def _encode(value):
    """Freeze exact literal types without a repository or storage transaction."""
    return _freeze(value, _scalar, _collection)


def _freeze(value, scalar, collection):
    """Iterative exact-type traversal shared by literal and Node-aware staging."""
    kinds = {
        list: core.DATUM_LIST, tuple: core.DATUM_LIST,
        set: core.DATUM_SET, frozenset: core.DATUM_SET, Set: core.DATUM_SET,
        dict: core.DATUM_MAP, Map: core.DATUM_MAP,
    }
    pending, values, cache, active = [(value, None)], [], {}, set()
    while pending:
        current, frame = pending.pop()
        identity = id(current)
        if frame is not None:
            kind, count = frame
            children = values[-count:] if count else []
            if count:
                del values[-count:]
            members = tuple(zip(children[::2], children[1::2])) if kind == core.DATUM_MAP else children
            datum = collection(kind, members)
            cache[identity] = datum
            active.remove(identity)
            values.append(datum)
            continue
        kind = kinds.get(type(current))
        if kind is None:
            values.append(scalar(current))
            continue
        if identity in cache:
            values.append(cache[identity])
            continue
        if identity in active:
            raise InvalidArgumentError("cycle in Python datum collection")
        if type(current) is Map:
            children = tuple(part for pair in current.pairs for part in pair)
        elif type(current) is dict:
            children = tuple(part for pair in current.items() for part in pair)
        elif type(current) is Set:
            children = current.items
        else:
            children = tuple(current)
        active.add(identity)
        pending.append((current, (kind, len(children))))
        pending.extend((child, None) for child in reversed(children))
    return values[0]


def _write_datum(tx, datum, cache):
    """Publish a validated datum graph dependency-first in the caller's txn."""
    pending = [(datum, False)]
    while pending:
        current, leaving = pending.pop()
        if current.key in cache:
            continue
        if current.packed is not None:
            packed = current.packed
        elif not leaving:
            pending.append((current, True))
            pending.extend((item, False) for item in reversed(_children(current)))
            continue
        elif current.kind == core.DATUM_MAP:
            packed = core.datum_encode(current.kind, tuple((cache[key.key], cache[value.key])
                                                          for key, value in current.members))
        else:
            packed = core.datum_encode(current.kind, tuple(cache[item.key] for item in current.members))
        cache[current.key] = core.txn_put_datum(tx, packed)
    return cache[datum.key]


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
            cache[current] = _collection(kind, members)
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
            cache[current] = _Datum(kind, packed, key=_Key(kind, packed))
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

"""Strict, dependency-free datum input and decoding for the local porcelain."""

from dataclasses import dataclass, field
from itertools import zip_longest
import struct
import traceback as _traceback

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
class Error:
    """A standalone error value, not abnormal DAG termination or a Python dict.

    ``payload`` returns a fresh canonical field map. Native errors with a
    noncanonical payload preserve it instead, with unavailable ``type`` and
    ``message`` fields set to ``None``. Lossy raw maps/sets use Map/Set wrappers.
    """

    type: str
    message: str
    traceback: str = ""
    cause: "Error | None" = None
    context: "Error | None" = None
    _raw: object = field(default=None, init=False, repr=False)

    def __post_init__(self):
        if any(type(value) is not str for value in (self.type, self.message, self.traceback)):
            raise InvalidArgumentError("Error type, message and traceback require strings")
        if any(value is not None and type(value) is not Error for value in (self.cause, self.context)):
            raise InvalidArgumentError("Error cause and context require Error values or None")

    @property
    def payload(self):
        if self._raw is not None:
            return _decode(self._raw, lossless=True)
        payload = {"type": self.type, "message": self.message, "traceback": self.traceback}
        if self.cause is not None:
            payload["cause"] = self.cause
        if self.context is not None:
            payload["context"] = self.context
        return payload

    @classmethod
    def from_exception(cls, exc):
        """Copy exception diagnostics and explicit/unsuppressed implicit chains."""
        if not isinstance(exc, BaseException):
            raise InvalidArgumentError("Error.from_exception requires a BaseException")
        pending, active, copied = [(exc, False)], set(), {}
        while pending:
            current, leaving = pending.pop()
            identity = id(current)
            if identity in copied:
                continue
            if not leaving:
                active.add(identity)
                cause = current.__cause__
                context = current.__context__
                if current.__suppress_context__ or context is cause:
                    context = None
                # Back edges are omitted, but shared acyclic chains survive.
                edges = tuple(value if value is not None and id(value) not in active else None
                              for value in (cause, context))
                pending.append((current, edges))
                pending.extend((value, False) for value in reversed(edges) if value is not None)
                continue
            cause, context = leaving
            kind = type(current)
            copied[identity] = cls(f"{kind.__module__}.{kind.__qualname__}", str(current),
                                   "".join(_traceback.format_exception(kind, current,
                                                                        current.__traceback__, chain=False)),
                                   copied[id(cause)] if cause is not None else None,
                                   copied[id(context)] if context is not None else None)
            active.remove(identity)
        return copied[id(exc)]

    def __eq__(self, other):
        return type(other) is Error and _encode(self).key == _encode(other).key

    def __hash__(self):
        pending, seen = [self], {}
        while pending:
            current = pending.pop()
            if id(current) in seen:
                continue
            # Raw ERROR payloads decode to temporary Error objects. Retain them
            # so an identity cannot be reused before hashability is checked.
            seen[id(current)] = current
            if current._raw is not None:
                if current._raw.kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP):
                    raise TypeError("unhashable Error payload")
                if current._raw.kind == core.DATUM_ERROR:
                    pending.append(current.payload)
            else:
                pending.extend(value for value in (current.cause, current.context) if value is not None)
        return hash(_encode(self).key)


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
        Error: core.DATUM_ERROR,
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
            # Retain generated Error payload maps as well as caller containers:
            # their identities must not be reused during this traversal.
            cache[identity] = current, datum
            active.remove(identity)
            values.append(datum)
            continue
        kind = kinds.get(type(current))
        if kind is None:
            values.append(scalar(current))
            continue
        if identity in cache:
            values.append(cache[identity][1])
            continue
        if identity in active:
            raise InvalidArgumentError("cycle in Python datum collection")
        if type(current) is Error:
            children = (current.payload,)
        elif type(current) is Map:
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
        elif current.kind == core.DATUM_ERROR:
            packed = core.datum_encode(current.kind, cache[current.members[0].key])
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
    """Wrap native-checked dependency-first copies; no host graph validation."""
    cache = {}
    for current, packed in core.profile_datums(tx, identifier):
        _, kind = core.datum_decode(packed)
        if kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP, core.DATUM_ERROR):
            ids = core.datum_members(packed)
            members = (tuple((cache[key], cache[value]) for key, value in ids)
                       if kind == core.DATUM_MAP else tuple(cache[item] for item in ids))
            value = _collection(kind, members)
        else:
            value = _Datum(kind, packed, key=_Key(kind, packed))
        object.__setattr__(value, "_native_packed", packed)
        object.__setattr__(value, "_native_id", current)
        cache[current] = value
    return cache[identifier]


def _packed(datum):
    """Freeze a host datum plan through generic codecs, without publication.

    Native encoding and hashing determine identities. This transient adapter
    supplies selectors/containers to read-only queries; authoring stays separate.
    """
    pending, copied, visits, total = [(datum, False, 0)], {}, 0, 0
    while pending:
        current, leaving, depth = pending.pop()
        identity = id(current)
        if identity in copied:
            continue
        if depth > core.PROFILE_MAX_DEPTH:
            raise InvalidArgumentError("profile input nesting exceeds the native depth budget",
                                       status="invalid_bounds")
        packed = getattr(current, "_native_packed", current.packed)
        if packed is None and not leaving:
            pending.append((current, True, depth))
            pending.extend((child, False, depth + 1) for child in reversed(_children(current)))
            continue
        if packed is None:
            if current.kind == core.DATUM_MAP:
                value = tuple((copied[id(key)][0], copied[id(item)][0])
                              for key, item in current.members)
            elif current.kind == core.DATUM_ERROR:
                value = copied[id(current.members[0])][0]
            else:
                value = tuple(copied[id(child)][0] for child in current.members)
            packed = core.datum_encode(current.kind, value)
        visits += 1
        total += len(packed)
        if visits > core.PROFILE_MAX_VISITS or total > core.PROFILE_MAX_BYTES:
            raise InvalidArgumentError("profile input exceeds the native query budget", status="invalid_bounds")
        native_id = getattr(current, "_native_id", None)
        if native_id is None:
            native_id = core.datum_id(packed)
        copied[identity] = native_id, packed
        object.__setattr__(current, "_native_packed", packed)
        object.__setattr__(current, "_native_id", native_id)
    return copied[id(datum)][1]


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


def _decode(datum, *, lossless=False):
    """Return fresh containers; raw error payloads use lossless Map/Set wrappers."""
    pending, values = [(datum, False, lossless)], []
    while pending:
        current, leaving, raw = pending.pop()
        if current.packed is not None:
            values.append(_decode_scalar(current))
            continue
        if not leaving:
            pending.append((current, True, raw))
            pending.extend((item, False, raw or current.kind == core.DATUM_ERROR)
                           for item in reversed(_children(current)))
            continue
        count = len(current.members) * (2 if current.kind == core.DATUM_MAP else 1)
        children = values[-count:] if count else []
        if count:
            del values[-count:]
        if current.kind == core.DATUM_ERROR:
            payload = children[0]
            required = {"type", "message", "traceback"}
            optional = {"cause", "context"}
            if (type(payload) is dict and required <= payload.keys() <= required | optional
                    and all(type(payload[name]) is str for name in required)
                    and all(type(payload[name]) is Error for name in optional & payload.keys())):
                value = Error(**payload)
            else:
                value = Error.__new__(Error)
                for name, item in (("type", None), ("message", None), ("traceback", ""),
                                   ("cause", None), ("context", None), ("_raw", current.members[0])):
                    object.__setattr__(value, name, item)
        elif current.kind == core.DATUM_LIST:
            value = children
        elif current.kind == core.DATUM_SET:
            try:
                value = set(children)
            except TypeError as error:
                if not raw:
                    raise ValueError("DML SET contains an unhashable member") from error
                value = Set(children)
            else:
                if len(value) != len(current.members):
                    if not raw:
                        raise ValueError("DML SET members collapse under Python equality")
                    value = Set(children)
        else:
            pairs = tuple(zip(children[::2], children[1::2]))
            try:
                value = dict(pairs)
            except TypeError as error:
                if not raw:
                    raise ValueError("DML MAP contains an unhashable key") from error
                value = Map(pairs)
            else:
                if len(value) != len(current.members):
                    if not raw:
                        raise ValueError("DML MAP keys collapse under Python equality")
                    value = Map(pairs)
        values.append(value)
    return values[0]

"""Strict, dependency-free datum input and decoding for the local porcelain."""

from dataclasses import dataclass, field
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


@dataclass(frozen=True, init=False, eq=False)
class Multiset:
    """Unordered, lossless MULTISET members, retaining every typed occurrence."""

    items: tuple

    def __init__(self, items):
        try:
            object.__setattr__(self, "items", tuple(items))
        except TypeError as error:
            raise InvalidArgumentError("Multiset requires an iterable") from error

    def __iter__(self):
        return iter(self.items)

    def __len__(self):
        return len(self.items)

    def __eq__(self, other):
        return type(other) is Multiset and _equality_key(self) == _equality_key(other)

    __hash__ = None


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
        datum = self._raw if self._raw is not None else _encode(self).members[0]
        return _decode(datum, lossless=True)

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
                if current._raw.kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MULTISET, core.DATUM_MAP):
                    raise TypeError("unhashable Error payload")
                if current._raw.kind == core.DATUM_ERROR:
                    pending.append(current.payload)
            else:
                pending.extend(value for value in (current.cause, current.context) if value is not None)
        return hash(_encode(self).key)


@dataclass(frozen=True, eq=False)
class _Datum:
    """Frozen host operands plus immutable native copies, never a codec."""

    kind: int
    packed: bytes | None
    members: tuple = ()
    diagnostics: tuple | None = None

    @property
    def key(self):
        _packed(self)
        return self._native_id


def _scalar(value):
    if type(value) is _Datum:
        return value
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
    return _Datum(kind, packed)


def _collection(kind, members, diagnostics=None):
    return _Datum(kind, None, tuple(members), diagnostics)


def _encode(value):
    """Freeze host values, then let native authoring validate and encode."""
    datum = _freeze(value, _scalar, _collection)
    _packed(datum)
    return datum


def _equality_key(value):
    """Compare typed datum identities, reading Node operands without authoring."""
    # Imported lazily: Nodes use this module for their own literal conversion.
    from ._porcelain_nodes import Node

    nodes = {}

    def scalar(current):
        if isinstance(current, Node):
            identity = id(current)
            if identity not in nodes:
                nodes[identity] = current._data(allow_error=True)
            return nodes[identity]
        return _scalar(current)

    return _freeze(value, scalar, _collection).key


def _freeze(value, scalar, collection):
    """Iterative exact-type traversal shared by literal and Node-aware staging."""
    kinds = {
        list: core.DATUM_LIST, tuple: core.DATUM_LIST,
        set: core.DATUM_SET, frozenset: core.DATUM_SET, Set: core.DATUM_SET,
        Multiset: core.DATUM_MULTISET,
        dict: core.DATUM_MAP, Map: core.DATUM_MAP,
        Error: core.DATUM_ERROR,
    }
    pending, values, cache, active = [(value, None)], [], {}, set()
    while pending:
        current, frame = pending.pop()
        identity = id(current)
        if frame is not None:
            kind, count, diagnostics = frame
            children = values[-count:] if count else []
            if count:
                del values[-count:]
            members = tuple(zip(children[::2], children[1::2])) if kind == core.DATUM_MAP else children
            datum = collection(kind, members, diagnostics)
            # Retain generated Error payload maps as well as caller containers:
            # their identities must not be reused during this traversal.
            cache[identity] = current, datum
            active.remove(identity)
            values.append(datum)
            continue
        if type(current) is _Datum:
            values.append(scalar(current))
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
        diagnostics = None
        if type(current) is Error:
            if current._raw is not None:
                children = (current._raw,)
            else:
                diagnostics = (current.type, current.message, current.traceback,
                               current.cause is not None, current.context is not None)
                children = tuple(child for child in (current.cause, current.context) if child is not None)
        elif type(current) is Map:
            children = tuple(part for pair in current.pairs for part in pair)
        elif type(current) is dict:
            children = tuple(part for pair in current.items() for part in pair)
        elif type(current) in (Set, Multiset):
            children = current.items
        else:
            children = tuple(current)
        active.add(identity)
        pending.append((current, (kind, len(children), diagnostics)))
        pending.extend((child, None) for child in reversed(children))
    return values[0]


def _children(datum):
    if datum.kind == core.DATUM_MAP:
        return tuple(part for pair in datum.members for part in pair)
    return datum.members


def _from_graph(rows):
    """Wrap native dependency-first copies; schema classification stays native."""
    cache = {}
    for current, packed in rows:
        _, kind = core.datum_decode(packed)
        if kind in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MULTISET, core.DATUM_MAP, core.DATUM_ERROR):
            ids = core.datum_members(packed)
            members = (tuple((cache[key], cache[value]) for key, value in ids)
                       if kind == core.DATUM_MAP else tuple(cache[item] for item in ids))
            value = _collection(kind, members)
            if kind == core.DATUM_ERROR:
                object.__setattr__(value, "_native_error", core.author_error(rows, current))
        else:
            value = _Datum(kind, packed)
        object.__setattr__(value, "_native_packed", packed)
        object.__setattr__(value, "_native_id", current)
        cache[current] = value
    return cache


def _read_datum(tx, identifier):
    return _from_graph(core.profile_datums(tx, identifier))[identifier]


def _prepare_native(datum, covered=None):
    """Convert frozen host operands to native indexed values, without a txn."""
    pending, originals, indices = [datum], [], {}
    while pending:
        current = pending.pop()
        if id(current) in indices:
            continue
        indices[id(current)] = len(originals)
        originals.append(current)
        pending.extend(reversed(_children(current)))
    rows = []
    kinds = {core.DATUM_LIST: core.AUTHOR_LIST, core.DATUM_SET: core.AUTHOR_SET,
             core.DATUM_MULTISET: core.AUTHOR_MULTISET, core.DATUM_MAP: core.AUTHOR_MAP}
    try:
        for current in originals:
            children = tuple(indices[id(child)] for child in _children(current))
            if current.packed is not None:
                row = (core.AUTHOR_SCALAR, current.packed)
            elif current.kind == core.DATUM_ERROR:
                if current.diagnostics is None:
                    row = (core.AUTHOR_RAW_ERROR, children[0])
                else:
                    kind, message, trace, cause, context = current.diagnostics
                    row = (core.AUTHOR_ERROR, kind.encode("utf-8"), message.encode("utf-8"),
                           trace.encode("utf-8"), children[0] if cause else None,
                           children[-1] if context else None)
            else:
                row = (kinds[current.kind], children)
            rows.append(row)
        plan = core.author_plan(tuple(rows), indices[id(datum)])
        inputs, graph = core.author_plan_info(plan)
        wrapped = _from_graph(graph) if any(value.kind == core.DATUM_ERROR for value in originals) else {}
    except UnicodeError as error:
        raise InvalidArgumentError("Error diagnostic is not valid UTF-8") from error
    except core.Error as error:
        raise translate(error) from error
    for current, (identifier, packed) in zip(originals, inputs):
        object.__setattr__(current, "_native_packed", packed)
        object.__setattr__(current, "_native_id", identifier)
        if current.kind == core.DATUM_ERROR:
            native = wrapped[identifier]
            object.__setattr__(current, "members", native.members)
            object.__setattr__(current, "diagnostics", None)
            object.__setattr__(current, "_native_error", native._native_error)
    # Packed native membership is authoritative even before persistence. Keep
    # the existing child wrappers (and their associations), but expose native
    # SET/MULTISET/MAP order rather than the caller's freezing order. Profile source
    # edges live separately on Nodes and must never be rebound by this step.
    for current in originals:
        if current.kind == core.DATUM_MAP:
            by_id = {key._native_id: (key, value) for key, value in current.members}
            members = tuple(by_id[key] for key, _ in core.datum_members(current._native_packed))
            object.__setattr__(current, "members", members)
        elif current.kind in (core.DATUM_SET, core.DATUM_MULTISET):
            by_id = {member._native_id: member for member in current.members}
            members = tuple(by_id[item] for item in core.datum_members(current._native_packed))
            object.__setattr__(current, "members", members)
    if covered is not None:
        covered.update(identifier for identifier, _ in graph)
    return plan


def _packed(datum):
    if not hasattr(datum, "_native_packed"):
        _prepare_native(datum)
    return datum._native_packed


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
    _packed(datum)
    pending, values, decoded = [(datum, False, lossless)], [], {}
    while pending:
        current, leaving, raw = pending.pop()
        if current.packed is not None:
            value = _decode_scalar(current)
            decoded[current.key] = value
            values.append(value)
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
            fields = current._native_error
            if fields is not None:
                kind, message, trace, cause, context = fields
                value = Error(kind.decode("utf-8"), message.decode("utf-8"), trace.decode("utf-8"),
                              decoded[cause] if cause is not None else None,
                              decoded[context] if context is not None else None)
            else:
                value = Error.__new__(Error)
                for name, item in (("type", None), ("message", None), ("traceback", ""),
                                   ("cause", None), ("context", None), ("_raw", current.members[0])):
                    object.__setattr__(value, name, item)
        elif current.kind == core.DATUM_LIST:
            value = children
        elif current.kind == core.DATUM_MULTISET:
            value = Multiset(children)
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
        decoded[current.key] = value
        values.append(value)
    return values[0]

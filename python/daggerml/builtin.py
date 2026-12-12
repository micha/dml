"""Fixed versioned built-ins recorded as ordinary native DAGs.

ValueNode is a cooperative interface for trusted Python, not a sandbox. Only
trusted wrappers receive the recorder and publish its native records.
"""

from collections.abc import Mapping
from dataclasses import dataclass
from functools import wraps

from . import core


MAP_EMPTY = b"dml://builtin/map/empty"
MAP_INSERT = b"dml://builtin/map/insert"
MAP_GET = b"dml://builtin/map/get"
LIST_GET = b"dml://builtin/list/get"

BINDING_ROLE = b"builtin-binding-v1"
LITERAL_ROLE = b"builtin-literal-v1"
SOURCE_ROLE = b"builtin-literal-source-v1"
ARGUMENTS_ROLE = b"builtin-arguments-v1"
OPERATION_ROLE = b"builtin-operation-v1"
TRACE_ROLE = b"builtin-trace-v1"
RETURN_ROLE = b"builtin-return-v1"

MAX_ARGUMENTS = 16
MAX_POSITIONS = 16
MAX_RECORDS = 64
MAX_MAP_ENTRIES = 16


class BuiltinError(ValueError):
    """Invalid profile, unsupported built-in call or unusable recording scope."""


@dataclass(frozen=True, slots=True)
class Datum:
    kind: int
    payload: bytes

    def as_i64(self) -> int:
        if self.kind != core.DATUM_I64:
            raise BuiltinError("expected an I64 value")
        return int.from_bytes(self.payload, "little", signed=True)


@dataclass(frozen=True, slots=True)
class Binding:
    dag: bytes
    source_uri: bytes


@dataclass(frozen=True, slots=True)
class Description:
    dag: bytes
    datum: bytes
    value: Datum


@dataclass(frozen=True, slots=True)
class LiteralSource(Description):
    source_dag: bytes
    name: bytes
    source_node: bytes


@dataclass(frozen=True, slots=True)
class Arguments(Description):
    entries: tuple[tuple[bytes, Description], ...]


@dataclass(frozen=True, slots=True)
class Operation(Description):
    func_uri: bytes
    binding: Binding
    arguments: Arguments


@dataclass(frozen=True, slots=True)
class Return(Description):
    returned: Description
    trace: tuple[Operation, ...]
    inputs: Arguments


class ValueNode:
    """A copied value; the recorder separately owns its exact native association."""

    __slots__ = ("__value",)

    def __init__(self, value):
        self.__value = value

    @property
    def value(self) -> Datum:
        return self.__value


def _put_object(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def _literal(tx, datum):
    return _put_object(tx, core.REC_NODE, core.NODE_LITERAL, datum)


def _put_literal(tx, kind, value):
    return _literal(tx, core.txn_put_datum(tx, core.datum_encode(kind, value)))


def _record(tx, role, *, fields=(), links=(), root=b"role"):
    nodes = {b"role": _put_literal(tx, core.DATUM_STRING, role), **dict(fields)}
    nodes.update((name, _put_object(tx, core.REC_NODE, core.NODE_SUBDAG, dag)) for name, dag in links)
    return _put_object(tx, core.REC_DAG, nodes[root], *(item for pair in nodes.items() for item in pair))


def _node_target(tx, node, kind):
    packed = core.txn_get_object(tx, core.REC_NODE, node)
    _, target, _ = core.object_decode(packed)
    if packed != core.object_encode(core.REC_NODE, kind, target):
        raise BuiltinError("unexpected native node kind in builtin profile")
    return target


def _link(tx, node):
    return _node_target(tx, node, core.NODE_SUBDAG)


def _datum(packed):
    payload, kind = core.datum_decode(packed)
    return Datum(kind, payload)


def _read_value(tx, node):
    datum = _node_target(tx, node, core.NODE_LITERAL)
    return datum, _datum(core.txn_get_datum(tx, datum))


def _scalar(tx, node, kind):
    _, actual = _read_value(tx, node)
    if actual.kind != kind:
        raise BuiltinError("wrong datum kind in builtin profile")
    return actual.payload


def _lookup(tx, dag, name):
    try:
        return core.txn_lookup_node(tx, dag, name)
    except core.Error as error:
        if (error.args[0], error.args[2]) != ("not_found", "node name was not found in this DAG"):
            raise
        raise BuiltinError(f"missing builtin profile field {name!r}") from error


def _header(tx, dag):
    _, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, dag))
    return root, count


def _shape(tx, dag, header, names, *, root=b"value"):
    node, count = header
    if count != len(names):
        raise BuiltinError("builtin profile has wrong binding count")
    fields = {name: _lookup(tx, dag, name) for name in names}
    if fields[root] != node:
        raise BuiltinError("builtin profile has wrong root")
    return fields


def put_binding(tx, source_uri: bytes) -> bytes:
    """Store a structural internal binding, even for an unknown source URI."""
    source = _put_literal(tx, core.DATUM_URI, source_uri)
    absent = _put_literal(tx, core.DATUM_NULL, None)
    return _record(tx, BINDING_ROLE, fields=((b"adapter", absent), (b"source", source),
                                             (b"interpreter", absent), (b"timeout-ms", absent)))


def _native(action, *args):
    try:
        return action(*args)
    except core.Error as error:
        if error.args[0] not in {"unsupported_profile", "not_found", "conflict", "invalid_bounds"}:
            raise
        raise BuiltinError(error.args[2]) from error


def inspect_binding(tx, dag: bytes) -> Binding:
    """Read a strict binding without implying executable version support."""
    return _Inspection(tx, set()).binding(dag)


def _apply(tx, func, binding, arguments):
    return _native(core.builtin_evaluate, tx, func, binding.dag, arguments.dag)["packed"]


def _name(prefix, position):
    return prefix + f"-{position:02d}".encode("ascii")


def _expect(value, kind):
    if not isinstance(value, kind):
        raise BuiltinError(f"expected a builtin {kind.__name__} profile")
    return value


def _charge(seen, dag):
    if dag not in seen:
        if len(seen) >= MAX_RECORDS:
            raise BuiltinError("builtin reached profile limit exceeded")
        seen.add(dag)
    return dag


class _Inspection:
    """Hydrate copied native profiles; all validation and budgets stay in C."""

    def __init__(self, tx, seen):
        self.tx = tx
        self.seen = seen
        self.nodes = {}

    def _inspect(self, dag):
        if dag not in self.nodes:
            graph = _native(core.builtin_inspect, self.tx, dag, tuple(self.seen))
            self.seen.update(graph["reached"])
            rows = {row["dag"]: row for row in graph["profiles"]}

            def hydrate(identifier):
                if identifier in self.nodes:
                    return self.nodes[identifier]
                row = rows[identifier]
                role = row["role"]
                if role == "binding":
                    value = Binding(identifier, row["source_uri"])
                elif role == "trace":
                    value = tuple(hydrate(call) for call in row["calls"])
                else:
                    fields = (identifier, row["datum"], _datum(row["packed"]))
                    if role == "literal":
                        value = Description(*fields)
                    elif role == "literal-source":
                        value = LiteralSource(*fields, row["source_dag"], row["name"], row["source_node"])
                    elif role == "arguments":
                        value = Arguments(*fields, tuple((key, hydrate(source)) for key, source in row["entries"]))
                    elif role == "operation":
                        value = Operation(*fields, row["func_uri"], hydrate(row["binding"]), hydrate(row["arguments"]))
                    elif role == "return":
                        value = Return(*fields, hydrate(row["returned"]), hydrate(row["trace"]), hydrate(row["inputs"]))
                    else:
                        raise RuntimeError("unknown native builtin result role")
                self.nodes[identifier] = value
                return value

            return hydrate(dag)
        return self.nodes[dag]

    def binding(self, dag):
        return _expect(self._inspect(dag), Binding)

    def arguments(self, dag):
        return _expect(self.node(dag), Arguments)

    def operation(self, dag):
        return _expect(self.node(dag), Operation)

    def trace(self, dag):
        return _expect(self._inspect(dag), tuple)

    def node(self, dag):
        return _expect(self._inspect(dag), Description)


class Inspector:
    """Recompute fixed semantics without recording calls or executing user code."""

    def __init__(self, tx):
        self._tx = tx

    def node(self, dag: bytes) -> Description:
        return _Inspection(self._tx, set()).node(dag)

    def binding(self, dag: bytes) -> Binding:
        return inspect_binding(self._tx, dag)

    def arguments(self, dag: bytes) -> Arguments:
        return _expect(self.node(dag), Arguments)

    def operation(self, dag: bytes) -> Operation:
        return _expect(self.node(dag), Operation)

    def returned(self, dag: bytes) -> Return:
        return _expect(self.node(dag), Return)

    def trace(self, dag: bytes) -> tuple[Operation, ...]:
        return _Inspection(self._tx, set()).trace(dag)


def _author(action):
    @wraps(action)
    def checked(self, *args, **kwargs):
        if not self._active or self._failed:
            raise BuiltinError("builtin recording scope is inactive or poisoned")
        try:
            return action(self, *args, **kwargs)
        except BaseException:
            self._failed = True
            raise

    return checked


class NodeOperations:
    """The restricted operation interface passed to a logical callable."""

    __slots__ = ("__literal", "__map_get", "__list_get")

    def __init__(self, literal, map_get, list_get):
        self.__literal = literal
        self.__map_get = map_get
        self.__list_get = list_get

    def literal(self, kind: int, value: int | bytes) -> ValueNode:
        return self.__literal(kind, value)

    def map_get(self, container: ValueNode, key: bytes) -> ValueNode:
        return self.__map_get(container, key)

    def list_get(self, container: ValueNode, index: int) -> ValueNode:
        return self.__list_get(container, index)


class Recorder:
    """Single-use scope in a trusted wrapper's write transaction.

    Commit only after successful scope exit. An escaping error or a caught
    recording error aborts the entire supplied transaction. Distinct reached
    semantic DAGs (including bindings, trace and named source DAGs) are counted
    by native ID; identical operation IDs still occupy separate trace positions.
    """

    def __init__(self, tx):
        self._tx = tx
        self._seen = set()
        self._handles = {}
        self._positions = []
        self._active = self._entered = self._failed = False

    def __enter__(self):
        if self._entered:
            if self._active:
                self._failed = True
            raise BuiltinError("builtin recording scope cannot be reentered")
        self._active = self._entered = True
        return self

    def __exit__(self, kind, value, traceback):
        tx, self._tx = self._tx, None
        self._active = False
        self._handles.clear()
        if kind is not None or self._failed:
            core.txn_abort(tx)
            if kind is None:
                raise BuiltinError("caught error poisoned builtin recording scope")

    def _owned(self, node, reader):
        if type(node) is not ValueNode or node not in self._handles:
            raise BuiltinError("foreign or fabricated builtin value node")
        actual = reader.node(self._handles[node])
        if actual.value != node.value:
            raise BuiltinError("owned node value differs from native profile")
        return actual

    def _reader(self):
        return _Inspection(self._tx, self._seen)

    def _handle(self, dag, value):
        node = ValueNode(value)
        self._handles[node] = _charge(self._seen, dag)
        return node

    @_author
    def load(self, dag: bytes) -> ValueNode:
        """Reload an exact recorded node as a new handle in this scope."""
        actual = self._reader().node(dag)
        return self._handle(dag, actual.value)

    @_author
    def source(self, source_dag: bytes, name: bytes) -> ValueNode:
        """Select a named native literal in an explicit immutable source DAG."""
        tx = self._tx
        selected = _lookup(tx, _charge(self._seen, source_dag), name)
        _, value = _read_value(tx, selected)
        field = _put_literal(tx, core.DATUM_STRING, name)
        dag = _record(tx, SOURCE_ROLE, fields=((b"name", field), (b"value", selected)),
                      links=((b"source", source_dag),), root=b"value")
        return self._handle(dag, value)

    @_author
    def literal(self, kind: int, value) -> ValueNode:
        if kind == core.DATUM_I64 and type(value) is not int:
            raise BuiltinError("I64 literal requires an integer, not coercion")
        packed = core.datum_encode(kind, value)
        txn = self._tx
        node = _literal(txn, core.txn_put_datum(txn, packed))
        dag = _record(txn, LITERAL_ROLE, fields=((b"value", node),), root=b"value")
        return self._handle(dag, _datum(packed))

    def _argument_entries(self, entries):
        tx = self._tx
        reader = self._reader()
        found = {}
        for i, (key, source) in enumerate(entries.items() if isinstance(entries, Mapping) else entries):
            if i >= MAX_ARGUMENTS:
                raise BuiltinError("builtin argument limit exceeded")
            if type(key) is not bytes:
                raise BuiltinError("builtin argument key must be STRING bytes")
            packed = core.datum_encode(core.DATUM_STRING, key)
            canonical = _datum(packed).payload
            if canonical in found:
                raise BuiltinError("duplicate canonical argument key")
            found[canonical] = (core.txn_put_datum(tx, packed), self._owned(source, reader))
        return tuple(found[key] for key in sorted(found))

    @_author
    def arguments(self, entries=()) -> ValueNode:
        tx = self._tx
        entries = self._argument_entries(entries)
        packed = core.datum_encode(core.DATUM_MAP, tuple((key, source.datum) for key, source in entries))
        fields = [(b"value", _literal(tx, core.txn_put_datum(tx, packed)))]
        links = []
        for i, (key, source) in enumerate(entries):
            fields.append((_name(b"key", i), _literal(tx, key)))
            links.append((_name(b"source", i), source.dag))
        dag = _record(tx, ARGUMENTS_ROLE, fields=fields, links=links, root=b"value")
        return self._handle(dag, _datum(packed))

    @_author
    def call(self, func_uri: bytes, binding: bytes, arguments: ValueNode) -> ValueNode:
        if type(func_uri) is not bytes:
            raise BuiltinError("builtin func must be exact URI bytes")
        if len(self._positions) >= MAX_POSITIONS:
            raise BuiltinError("builtin call position limit exceeded")
        tx = self._tx
        reader = self._reader()
        args = _expect(self._owned(arguments, reader), Arguments)
        bound = reader.binding(binding)
        packed = _apply(tx, func_uri, bound, args)
        func = _put_literal(tx, core.DATUM_URI, func_uri)
        value = _literal(tx, core.txn_put_datum(tx, packed))
        dag = _record(tx, OPERATION_ROLE, fields=((b"func", func), (b"value", value)),
                      links=((b"binding", binding), (b"arguments", args.dag)), root=b"value")
        node = self._handle(dag, _datum(packed))
        self._positions.append(dag)
        return node

    @_author
    def dag(self, node: ValueNode) -> bytes:
        """Obtain the exact associated native DAG for trusted publication."""
        return self._owned(node, self._reader()).dag

    @_author
    def _map_get(self, binding, container, key):
        args = self.arguments({b"map": container, b"key": self.literal(core.DATUM_STRING, key)})
        return self.call(MAP_GET, binding, args)

    @_author
    def _list_get(self, binding, container, index):
        args = self.arguments({b"list": container, b"index": self.literal(core.DATUM_I64, index)})
        return self.call(LIST_GET, binding, args)

    @_author
    def _scalar_literal(self, kind, value):
        if type(kind) is not int or kind not in (core.DATUM_I64, core.DATUM_STRING):
            raise BuiltinError("logical literal requires I64 or STRING, not native IDs")
        return self.literal(kind, value)

    @_author
    def operations(self, *, map_binding: bytes, list_binding: bytes) -> NodeOperations:
        reader = self._reader()
        _native(core.builtin_supports, MAP_GET, reader.binding(map_binding).source_uri)
        _native(core.builtin_supports, LIST_GET, reader.binding(list_binding).source_uri)
        return NodeOperations(self._scalar_literal, lambda container, key: self._map_get(map_binding, container, key),
                              lambda container, index: self._list_get(list_binding, container, index))

    @_author
    def trace(self) -> bytes:
        links = tuple((_name(b"call", i), dag) for i, dag in enumerate(self._positions))
        return _charge(self._seen, _record(self._tx, TRACE_ROLE, links=links))

    @_author
    def returned(self, node: ValueNode, *, inputs: ValueNode) -> ValueNode:
        reader = self._reader()
        actual = self._owned(node, reader)
        args = _expect(self._owned(inputs, reader), Arguments)
        trace = self.trace()
        value = _literal(self._tx, actual.datum)
        dag = _record(self._tx, RETURN_ROLE, fields=((b"value", value),), root=b"value",
                      links=((b"returned", actual.dag), (b"trace", trace), (b"inputs", args.dag)))
        return self._handle(dag, actual.value)

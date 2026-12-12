"""Fixed versioned built-ins recorded as ordinary native DAGs.

ValueNode is a cooperative interface for trusted Python, not a sandbox. Only
trusted wrappers receive the recorder and publish its native records.
"""

from collections.abc import Mapping
from dataclasses import dataclass
from functools import wraps
from threading import current_thread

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


def _datum(packed):
    payload, kind = core.datum_decode(packed)
    return Datum(kind, payload)


def put_binding(tx, source_uri: bytes) -> bytes:
    """Store a structural internal binding, even for an unknown source URI."""
    return _native(core.calls_binding_put, tx, source_uri)


def _native(action, *args):
    try:
        return action(*args)
    except core.Error as error:
        if error.args[0] not in {"invalid_argument", "unsupported_profile", "not_found", "conflict", "invalid_bounds"}:
            raise
        raise BuiltinError(error.args[2]) from error


def inspect_binding(tx, dag: bytes) -> Binding:
    """Read a strict binding without implying executable version support."""
    return _Inspection(tx, set()).binding(dag)


def _expect(value, kind):
    if not isinstance(value, kind):
        raise BuiltinError(f"expected a builtin {kind.__name__} profile")
    return value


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
        self._check_thread()
        if not self._active or self._failed:
            raise BuiltinError("builtin recording scope is inactive or poisoned")
        try:
            return action(self, *args, **kwargs)
        except BaseException:
            self._failed = True
            core.calls_poison(self._native)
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
        self._owner = current_thread()
        self._native = core.calls_new()
        self._handles = {}
        self._active = self._entered = self._failed = False

    def _check_thread(self):
        if self._owner is not current_thread():
            raise BuiltinError("builtin recording scope belongs to another thread")

    def __enter__(self):
        self._check_thread()
        if self._entered:
            if self._active:
                self._failed = True
                core.calls_poison(self._native)
            raise BuiltinError("builtin recording scope cannot be reentered")
        self._active = self._entered = True
        return self

    def __exit__(self, kind, value, traceback):
        self._check_thread()
        tx, self._tx = self._tx, None
        self._active = False
        self._handles.clear()
        try:
            if kind is not None or self._failed:
                core.calls_poison(self._native)
                core.txn_abort(tx)
                if kind is None:
                    raise BuiltinError("caught error poisoned builtin recording scope")
            else:
                try:
                    _native(core.calls_finish, self._native)
                except BaseException:
                    core.txn_abort(tx)
                    raise
        finally:
            core.calls_close(self._native)

    def _owned(self, node):
        if type(node) is not ValueNode or node not in self._handles:
            raise BuiltinError("foreign or fabricated builtin value node")
        native, copied = self._handles[node]
        if node.value != copied:
            raise BuiltinError("owned node value differs from native profile")
        return native

    def _handle(self, result):
        native, packed = result
        value = _datum(packed)
        node = ValueNode(value)
        self._handles[node] = native, value
        return node

    @_author
    def load(self, dag: bytes) -> ValueNode:
        """Reload an exact recorded node as a new handle in this scope."""
        return self._handle(_native(core.calls_load, self._native, self._tx, dag))

    @_author
    def source(self, source_dag: bytes, name: bytes) -> ValueNode:
        """Select a named native literal in an explicit immutable source DAG."""
        return self._handle(_native(core.calls_source, self._native, self._tx, source_dag, name))

    @_author
    def literal(self, kind: int, value) -> ValueNode:
        if kind == core.DATUM_I64 and type(value) is not int:
            raise BuiltinError("I64 literal requires an integer, not coercion")
        packed = core.datum_encode(kind, value)
        return self._handle(_native(core.calls_literal, self._native, self._tx, packed))

    @_author
    def arguments(self, entries=()) -> ValueNode:
        frozen = []
        for key, source in entries.items() if isinstance(entries, Mapping) else entries:
            if len(frozen) >= MAX_ARGUMENTS:
                raise BuiltinError("builtin argument limit exceeded")
            frozen.append((key, self._owned(source)))
        return self._handle(_native(core.calls_arguments, self._native, self._tx, tuple(frozen)))

    @_author
    def call(self, func_uri: bytes, binding: bytes, arguments: ValueNode) -> ValueNode:
        return self._handle(_native(core.calls_call, self._native, self._tx,
                                    func_uri, binding, self._owned(arguments)))

    @_author
    def dag(self, node: ValueNode) -> bytes:
        """Obtain the exact associated native DAG for trusted publication."""
        return _native(core.calls_dag, self._native, self._tx, self._owned(node))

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
        _native(core.calls_supports, self._native, self._tx, MAP_GET, map_binding)
        _native(core.calls_supports, self._native, self._tx, LIST_GET, list_binding)
        return NodeOperations(self._scalar_literal, lambda container, key: self._map_get(map_binding, container, key),
                              lambda container, index: self._list_get(list_binding, container, index))

    @_author
    def trace(self) -> bytes:
        return _native(core.calls_trace, self._native, self._tx)

    @_author
    def returned(self, node: ValueNode, *, inputs: ValueNode) -> ValueNode:
        return self._handle(_native(core.calls_returned, self._native, self._tx,
                                    self._owned(node), self._owned(inputs)))

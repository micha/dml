"""Read-only graph values, lossless traversal and private staging seams."""

from collections.abc import Mapping
from contextvars import ContextVar

from . import core
from ._porcelain_datums import (
    Map, Set, _collection, _decode, _decode_scalar, _encode, _freeze, _packed, _read_datum, _scalar,
)
from ._porcelain_errors import (
    DagExecutionError, IntegrityError, InvalidArgumentError, InvalidStateError, NotFoundError, translate,
)
from ._porcelain_profiles import (
    COLLECTION_ROLES, INTRINSIC_ROLES, MAP_INSERT_ROLE, MAP_KEY_ROLE, PROJECTION_ROLES,
    _profile, _resolve_node, _source_names,
)


_ACTIVE_BUILDER = ContextVar("daggerml_active_builder", default=None)


def _name(name):
    if type(name) is not str:
        raise InvalidArgumentError("names require 1-128 ASCII name-profile characters")
    try:
        core.name_validate(name.encode("ascii"))
    except (UnicodeError, core.Error) as error:
        raise InvalidArgumentError("names require 1-128 ASCII name-profile characters") from error
    return name


def _id(identifier):
    if type(identifier) is not bytes or len(identifier) != 16:
        raise InvalidArgumentError("object ID must be exactly 16 bytes")
    return identifier


def _bindings(tx, identifier):
    view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    return {name.decode("ascii"): node for node, name in
            (core.object_view_binding(view, index) for index in range(count))}


def _resolve(tx, identifier, dag_id=None):
    kind, datum_id = _resolve_node(tx, identifier, dag_id)
    return kind, _read_datum(tx, datum_id)


def _select(datum, key, *, map_key=False):
    try:
        identifier, index = core.profile_select(_packed(datum), _packed(key), map_key)
    except core.Error as error:
        if error.args[0] == "unsupported_profile":
            raise TypeError(error.args[2]) from error
        if error.args[0] == "invalid_bounds" and error.stage == "profile.select":
            raise IndexError("DML LIST index out of range") from error
        raise translate(error) from error
    if datum.kind == core.DATUM_LIST:
        return datum.members[index]
    # Native SET/MAP canonical ordering may differ from host freezing order.
    candidates = ((key if map_key else value for key, value in datum.members)
                  if datum.kind == core.DATUM_MAP else iter(datum.members))
    return next(member for member in candidates if member._native_id == identifier)


def _collection_node(repo, kind, children, diagnostics=None, *, owner=None, operation=False,
                     members):
    """Combine already-frozen values without rereading their Node closures."""
    children = tuple(children)
    flat = tuple(part for pair in children for part in pair) if kind == core.DATUM_MAP else children
    datum = _collection(kind, members, diagnostics)
    op = None
    if operation:
        role = COLLECTION_ROLES[kind]
        op = role, tuple(zip(_source_names(role, len(flat)), flat))
    return Node._staged(owner, datum, op) if owner is not None else Node._view(repo, datum, op)


def _prepare_value(repo, value, adopt, *, owner=None, operation=False, operands=False):
    """Freeze literal/mixed inputs once, optionally making the root an expression."""
    if isinstance(value, Node):
        return adopt(value)
    adopted = {}

    def scalar(current):
        if isinstance(current, Node):
            if current not in adopted:
                node = adopt(current)
                adopted[current] = node._data(allow_error=True), node, True, ()
            return adopted[current]
        datum = _scalar(current)
        node = Node._staged(owner, datum) if owner is not None else Node._view(repo, datum)
        return datum, node, False, ()

    def collection(kind, children, diagnostics=None):
        children = tuple(children)
        flat = tuple(part for pair in children for part in pair) if kind == core.DATUM_MAP else children
        mixed = kind != core.DATUM_ERROR and any(child[2] for child in flat)
        nodes = (tuple((key[1], item[1]) for key, item in children)
                 if kind == core.DATUM_MAP else tuple(child[1] for child in children))
        members = (tuple((key[0], item[0]) for key, item in children)
                   if kind == core.DATUM_MAP else tuple(child[0] for child in children))
        node = _collection_node(repo, kind, nodes, diagnostics, owner=owner,
                                operation=mixed, members=members)
        return node._datum, node, mixed, tuple(child[1] for child in flat)

    datum, node, _, children = _freeze(value, scalar, collection)
    if operands:
        # The temporary argument tuple is not an expression or a dependency.
        return children
    if operation:
        role = COLLECTION_ROLES[datum.kind]
        node._op = role, tuple(zip(_source_names(role, len(children)), children))
    _packed(datum)
    return node


class Node:
    """A read-only value association, with identity equality and hashing."""

    __slots__ = ("_repo", "_id", "_dag_id", "_owner", "_datum", "_op", "_kind", "_source")

    def __init__(self, repo, node_id):
        self._repo = repo
        self._id = _id(node_id)
        self._dag_id = self._owner = self._datum = self._op = self._source = None
        self._kind = core.NODE_LITERAL

    @classmethod
    def _staged(cls, builder, datum, op=None):
        result = cls._view(builder._repo, datum, op)
        result._owner = builder
        return result

    @classmethod
    def _view(cls, repo, datum, op=None):
        # An ownerless projection is read-only, but its input edges survive if
        # subsequently consumed by a builder. Plain views are selector literals.
        result = cls.__new__(cls)
        result._repo, result._datum, result._op = repo, datum, op
        result._id = result._dag_id = result._owner = result._source = None
        result._kind = core.NODE_LITERAL
        return result

    @classmethod
    def _from_dag(cls, repo, dag_id):
        # A Tree entry always denotes a user boundary, even if profile-shaped.
        result = cls.__new__(cls)
        result._repo = repo
        result._id = None
        result._dag_id = _id(dag_id)
        result._owner = result._datum = result._op = result._source = None
        result._kind = core.NODE_LITERAL
        return result

    def _check(self):
        self._repo._ensure_open()
        if self._owner is not None:
            self._owner._check()

    def _data(self, *, allow_error=False):
        # Validate original dependencies on every read, but reuse immutable
        # results. Cached datums are not native object pins or validity proofs.
        # Long expression/projection chains use no Python stack.
        pending, active, values = [(self, False)], set(), {}
        while pending:
            current, leaving = pending.pop()
            if current in values:
                continue
            current._check()
            if current._owner is not None or current._op is None:
                if current._datum is not None:
                    values[current] = current._datum
                else:
                    with current._repo._transaction() as tx:
                        current._kind, values[current] = _resolve(tx, current._id, current._dag_id)
                continue
            _, edges = current._op
            if not leaving:
                if current in active:
                    raise IntegrityError("cycle in read-only projection provenance")
                active.add(current)
                pending.append((current, True))
                pending.extend((node, False) for _, node in reversed(edges))
                continue
            values[current] = current._datum
            active.remove(current)
        if not allow_error and self._kind == core.NODE_ERROR:
            raise DagExecutionError(_decode(values[self]))
        return values[self]

    def _operation(self):
        """Read an exact profile without losing the user's containing boundary."""
        if self._op is not None:
            return self._op
        if self._datum is not None:
            return None
        with self._repo._transaction() as tx:
            result = core.profile_operation(tx, core.REC_NODE if self._dag_id is None else core.REC_DAG,
                                            self._id if self._dag_id is None else self._dag_id)
        if result["classification"] == "incomplete":
            raise InvalidStateError("DAG is still in progress")
        if not result["role"]:
            return None
        return result["role"], tuple((name, Node(self._repo, node))
                                     for name, node in result["bindings"].items()
                                     if name not in ("role", "value"))

    def _member_source(self, key, *, map_key=False):
        """Return the complete source association and an optional fresh kind."""
        current, selectors = self, [(key, map_key)]
        while current is not None:
            if current._source is not None:
                current = current._source
                continue
            if current._op is None and (current._id is not None or current._dag_id is not None):
                selected, select_key = selectors.pop()
                with current._repo._transaction() as tx:
                    result = core.profile_provenance(tx,
                        core.REC_NODE if current._dag_id is None else core.REC_DAG,
                        current._id if current._dag_id is None else current._dag_id,
                        _packed(selected), select_key)
                if result["classification"] == "incomplete":
                    raise InvalidStateError("DAG is still in progress")
                if result["node_id"] == bytes(16):
                    return None, None
                current = Node(current._repo, result["node_id"])
                if not selectors:
                    # Only the final native query supplies this operation's kind.
                    return current, result["node_kind"]
                continue
            operation = current._operation()
            if operation is None:
                return None, None
            role, edges = operation
            fields = dict(edges)
            if role == MAP_INSERT_ROLE:
                if not selectors:
                    return current, None
                selected, select_key = selectors[-1]
                if fields["key"]._data(allow_error=True).key == selected.key:
                    selectors.pop()
                    current = fields["key" if select_key else "item"]
                    if not selectors:
                        return current, None
                else:
                    # Even an empty input map remains an original dependency.
                    current = fields["container"]
                continue
            if role not in COLLECTION_ROLES.values():
                selector = fields[_source_names(role, 2)[1]]
                selectors.append((selector._data(), role == MAP_KEY_ROLE))
                current = fields["container"]
                continue
            if not selectors:
                return current, None
            selected, select_key = selectors.pop()
            datum = current._data()
            names = _source_names(role, len(edges))
            if datum.kind == core.DATUM_LIST:
                name = names[_decode_scalar(selected) % len(datum.members)]
            else:
                candidates = edges[::2] if datum.kind == core.DATUM_MAP else edges
                position = next(index for index, (_, node) in enumerate(candidates)
                                if node._data(allow_error=True).key == selected.key)
                if datum.kind == core.DATUM_MAP:
                    position = position * 2 + (not select_key)
                name = names[position]
            current = fields[name]
            if not selectors:
                return current, None
        return None, None

    def _projection_builder(self, *nodes):
        """The top entered context owns projections, never a suspended outer."""
        builder = _ACTIVE_BUILDER.get()
        for node in (self, *nodes):
            if node._repo is not self._repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            node._check()
            if node._owner is not None and node._owner is not builder:
                raise InvalidStateError("Node belongs to another active DAG builder")
        if builder is not None and builder._repo is self._repo and builder._active:
            for node in (self, *nodes):
                builder._adopt(node)
            return builder
        return None

    def _selector(self, value):
        if isinstance(value, Node):
            self._projection_builder(value)
            return value
        self._projection_builder()
        return Node._view(self._repo, _encode(value))

    def _project(self, datum, key, kind, *, map_key=False):
        self._projection_builder(key)
        role = MAP_KEY_ROLE if map_key else PROJECTION_ROLES[kind]
        op = (role, tuple(zip(_source_names(role, 2), (self, key))))
        # Projection construction is always read-only, including inside with.
        # A consuming builder flushes the whole projection closure in one txn.
        result = Node._view(self._repo, datum, op)
        result._source, source_kind = self._member_source(key._data(), map_key=map_key)
        if result._source is not None:
            if source_kind is None:
                # Host/staged topology has no fresh native provenance metadata.
                result._source._data(allow_error=True)
                source_kind = result._source._kind
            result._kind = source_kind
        return result

    @property
    def error(self):
        datum = self._data(allow_error=True)
        return _decode(datum) if self._kind == core.NODE_ERROR else None

    @property
    def value(self):
        return _decode(self._data())

    @property
    def dag(self):
        self._check()
        if self._owner is not None or self._datum is not None:
            # Refresh ownerless projections too: an earlier read is not a pin.
            if self._owner is None and self._op is not None:
                self._data(allow_error=True)
            return None
        if self._dag_id is not None:
            return Dag(self._repo, self._dag_id)
        with self._repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, self._id))
            if core.object_view_info(view)[1] in (core.NODE_LITERAL, core.NODE_ERROR) or _profile(tx, target):
                return None
        return Dag(self._repo, target)

    def __call__(self, *args):
        """Evaluate a fixed collection intent without a write or callee edge."""
        datum = self._data()
        uri = _decode_scalar(datum).text if datum.kind == core.DATUM_URI else None
        role = INTRINSIC_ROLES.get(uri)
        if role is None:
            raise TypeError("only exact intrinsic collection URI Nodes are callable")
        self._projection_builder()

        def adopt(node):
            if node._repo is not self._repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            node._projection_builder()
            return node

        if role in COLLECTION_ROLES.values():
            if uri == "dml://builtin/map/empty" and args:
                raise TypeError("map/empty requires no operands")
            if role == COLLECTION_ROLES[core.DATUM_LIST]:
                value = args
            elif role == COLLECTION_ROLES[core.DATUM_SET]:
                value = Set(args)
            else:
                pairs = []
                for pair in args:
                    if isinstance(pair, Node):
                        adopt(pair)
                        data = pair._data()
                        if data.kind != core.DATUM_LIST or len(data.members) != 2:
                            raise TypeError("map requires two-item LIST Node or list/tuple pairs")
                        pairs.append((pair[0], pair[1]))
                    elif type(pair) in (list, tuple) and len(pair) == 2:
                        pairs.append(pair)
                    else:
                        raise TypeError("map requires two-item LIST Node or list/tuple pairs")
                value = Map(pairs)
            # One root snapshots shared raw operands and retains exact Nodes.
            return _prepare_value(self._repo, value, adopt, operation=True)

        count = 3 if role == MAP_INSERT_ROLE else 2
        if len(args) != count:
            raise TypeError(f"{uri} requires {count} positional operands")
        nodes = _prepare_value(self._repo, args, adopt, operands=True)
        container, key = nodes[:2]
        if role == MAP_INSERT_ROLE:
            return container._insert(key, nodes[2])
        kind = (core.DATUM_MAP if role == MAP_KEY_ROLE else
                next(kind for kind, projection in PROJECTION_ROLES.items() if projection == role))
        return container._get(key, expected=kind, map_key=role == MAP_KEY_ROLE)

    def _get(self, key, *, expected=None, map_key=False, datum=None):
        """Shared intrinsic and porcelain projection evaluation."""
        if datum is None:
            datum = self._data()
        if expected is not None and datum.kind != expected:
            raise TypeError("intrinsic container has the wrong collection kind")
        return self._project(_select(datum, key._data(), map_key=map_key), key,
                             datum.kind, map_key=map_key)

    def _insert(self, key, item):
        datum = self._data()
        if datum.kind != core.DATUM_MAP:
            raise TypeError("map/insert requires a MAP container")
        self._projection_builder(key, item)
        # Native authoring validates canonical duplicates and ordering, just as
        # for a mixed Map. Keep the whole original map as a separate source.
        result = _collection(core.DATUM_MAP,
                             (*datum.members, (key._data(allow_error=True), item._data(allow_error=True))))
        _packed(result)
        op = MAP_INSERT_ROLE, tuple(zip(_source_names(MAP_INSERT_ROLE, 3), (self, key, item)))
        return Node._view(self._repo, result, op)

    def __getitem__(self, value):
        datum = self._data()
        if datum.kind not in (core.DATUM_LIST, core.DATUM_MAP):
            raise TypeError("only DML LIST and MAP support indexing")
        return self._get(self._selector(value), datum=datum)

    def __len__(self):
        datum = self._data()
        if datum.kind not in PROJECTION_ROLES:
            raise TypeError("a scalar DML Node has no length")
        return len(datum.members)

    def __iter__(self):
        datum = self._data()
        if datum.kind == core.DATUM_LIST:
            nodes = [self._project(member, self._selector(index), datum.kind)
                     for index, member in enumerate(datum.members)]
        elif datum.kind == core.DATUM_SET:
            nodes = [self._project(member, Node._view(self._repo, member), datum.kind)
                     for member in datum.members]
        elif datum.kind == core.DATUM_MAP:
            nodes = [self._project(key, Node._view(self._repo, key), datum.kind, map_key=True)
                     for key, _ in datum.members]
        else:
            raise TypeError("a scalar DML Node is not iterable")
        return iter(nodes)

    def items(self):
        datum = self._data()
        if datum.kind != core.DATUM_MAP:
            raise TypeError("items() requires a DML MAP Node")
        return iter([(self._project(key, selector, datum.kind, map_key=True),
                      self._project(value, selector, datum.kind))
                     for key, value in datum.members
                     for selector in (Node._view(self._repo, key),)])

    def keys(self):
        if self._data().kind != core.DATUM_MAP:
            raise TypeError("keys() requires a DML MAP Node")
        return iter(self)


class Dag(Mapping):
    """Read-only canonical named bindings, deliberately without a value field."""

    __slots__ = ("_repo", "_id")

    def __init__(self, repo, dag_id):
        self._repo = repo
        self._id = _id(dag_id)

    def _bindings(self):
        with self._repo._transaction() as tx:
            return _bindings(tx, self._id)

    def __getitem__(self, name):
        _name(name)
        try:
            identifier = self._bindings()[name]
        except KeyError:
            raise NotFoundError(f"binding {name!r} was not found") from None
        return Node(self._repo, identifier)

    def __iter__(self):
        return iter(self._bindings())

    def __len__(self):
        return len(self._bindings())

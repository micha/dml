"""Stored graph references, lossless inspection and immediate authoring."""

from collections.abc import Mapping
from contextvars import ContextVar

from . import core
from ._porcelain_datums import (
    Map, Set, Multiset, _collection, _decode, _decode_scalar, _encode, _freeze, _packed,
    _prepare_native, _read_datum, _scalar,
)
from ._porcelain_errors import (
    DagExecutionError, InvalidArgumentError, InvalidStateError, NotFoundError, translate,
)
from ._porcelain_profiles import (
    COLLECTION_ROLES, INTRINSIC_ROLES, MAP_INSERT_ROLE, MAP_KEY_ROLE, PROJECTION_ROLES,
    ROLE_IDS, _profile, _resolve_node, _source_names,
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
            raise IndexError("DML MULTISET occurrence out of range" if datum.kind == core.DATUM_MULTISET
                             else "DML LIST index out of range") from error
        raise translate(error) from error
    if datum.kind == core.DATUM_LIST:
        return datum.members[index]
    candidates = ((key if map_key else value for key, value in datum.members)
                  if datum.kind == core.DATUM_MAP else iter(datum.members))
    return next(member for member in candidates if member.key == identifier)


class _Draft:
    """Conversion buffer for one operation; never returned as a public Node."""

    def __init__(self, datum, op=None, kind=core.NODE_LITERAL):
        self.datum, self.op, self.kind = datum, op, kind

    def _data(self, *, allow_error=False):
        if self.kind == core.NODE_ERROR and not allow_error:
            raise DagExecutionError(_decode(self.datum))
        return self.datum

    def _member_kind(self, key, *, map_key=False):
        """Failure metadata for mixed literal operands in this operation only."""
        if self.op is None:
            return core.NODE_LITERAL
        role, edges = self.op
        sources = tuple(node for _, node in edges)
        if role == COLLECTION_ROLES[core.DATUM_LIST]:
            source = sources[_decode_scalar(key) % len(sources)]
        elif role in (COLLECTION_ROLES[core.DATUM_SET], COLLECTION_ROLES[core.DATUM_MAP]):
            mapping = role == COLLECTION_ROLES[core.DATUM_MAP]
            candidates = sources[::2] if mapping else sources
            position = next(index for index, node in enumerate(candidates)
                            if node._data(allow_error=True).key == key.key)
            source = sources[position * 2 + (not map_key)] if mapping else sources[position]
        else:
            raise InvalidStateError("unexpected temporary collection profile")
        return source._resolved()[0] if isinstance(source, Node) else source.kind


def _prepare_value(repo, value, adopt, *, operation=False, operands=False):
    """Convert one host input, retaining no Python graph after the write."""
    if isinstance(value, Node):
        return adopt(value)
    adopted = {}

    def scalar(current):
        if isinstance(current, _Draft):
            return current.datum, current, True, ()
        if isinstance(current, Node):
            if current not in adopted:
                node = adopt(current)
                adopted[current] = node._data(allow_error=True), node, True, ()
            return adopted[current]
        datum = _scalar(current)
        return datum, _Draft(datum), False, ()

    def collection(kind, children, diagnostics=None):
        children = tuple(children)
        flat = tuple(part for pair in children for part in pair) if kind == core.DATUM_MAP else children
        mixed = kind != core.DATUM_ERROR and any(child[2] for child in flat)
        datum = _collection(kind, (tuple((key[0], item[0]) for key, item in children)
                                  if kind == core.DATUM_MAP else tuple(child[0] for child in children)), diagnostics)
        sources = tuple(child[1] for child in flat)
        role = COLLECTION_ROLES.get(kind)
        node = _Draft(datum, (role, tuple(zip(_source_names(role, len(sources)), sources)))
                      if mixed else None)
        return datum, node, mixed, sources

    datum, node, _, children = _freeze(value, scalar, collection)
    if operands:
        return children
    if operation:
        role = COLLECTION_ROLES[datum.kind]
        node.op = role, tuple(zip(_source_names(role, len(children)), children))
    _packed(datum)
    return node


def _plan_node(node):
    return _plan_nodes((node,))


def _plan_nodes(roots):
    """Build one temporary forest plan; public inputs already have real IDs."""
    originals, indices, pending = [], {}, list(reversed(roots))
    while pending:
        current = pending.pop()
        if current in indices:
            continue
        indices[current] = len(originals)
        originals.append(current)
        if isinstance(current, Node):
            current._check()
        elif current.op is not None:
            pending.extend(child for _, child in reversed(current.op[1]))
    rows, datums, covered = [], {}, set()
    for current in originals:
        if isinstance(current, Node):
            row = (core.AUTHOR_NODE_DAG, current._dag_id, 0, 0, ()) if current._dag_id is not None else (
                core.AUTHOR_NODE_STORED, current._id, 0, 0, ())
        else:
            datum = current.datum
            if datum.key not in covered:
                plan = _prepare_native(datum, covered)
                datums[id(plan)] = plan
            if current.op is None:
                row = core.AUTHOR_NODE_DATUM, datum.key, current.kind, 0, ()
            else:
                role, links = current.op
                row = (core.AUTHOR_NODE_PROFILE, datum.key, current.kind,
                       ROLE_IDS[role], tuple(indices[child] for _, child in links))
        rows.append(row)
    try:
        selected = tuple(indices[root] for root in roots)
        plan = core.author_nodes_plan(tuple(rows), selected[0] if len(selected) == 1 else selected,
                                      tuple(datums.values()))
    except core.Error as error:
        raise translate(error) from error
    return plan, originals


def _author(repo, draft):
    return _author_many(repo, (draft,))[0]


def _author_many(repo, drafts):
    """Allocate immediately; only an entered same-repository builder retains it."""
    repo._ensure_writable()
    if not drafts:
        return ()
    builder = _ACTIVE_BUILDER.get()
    if builder is not None and builder._repo is repo and builder._active:
        return builder._store_drafts(drafts)
    plan, originals = _plan_nodes(drafts)
    positions = {node: index for index, node in enumerate(originals)}
    root_positions = tuple(positions[draft] for draft in drafts)
    results = tuple(Node(repo, bytes(16)) for _ in drafts)
    with repo._transaction(write=True) as tx:
        identifiers = core.author_nodes_write(tx, plan)
        written = tuple((node, identifier) for node, identifier in zip(originals, identifiers)
                        if isinstance(node, Node)) + tuple(
                            (result, identifiers[position]) for result, position in zip(results, root_positions))
    for node, identifier in written:
        Node._id.__set__(node, identifier)
    return results


class Node:
    """A repository and stored identity, with reference equality and hashing."""

    __slots__ = ("_repo", "_id", "_dag_id")

    def __init__(self, repo, node_id):
        self._repo, self._id, self._dag_id = repo, _id(node_id), None

    @classmethod
    def _from_dag(cls, repo, dag_id):
        # A Tree entry is always a complete user boundary, even if profile-shaped.
        result = cls.__new__(cls)
        result._repo, result._id, result._dag_id = repo, None, _id(dag_id)
        return result

    def _check(self):
        self._repo._ensure_open()

    def _resolved(self):
        self._check()
        with self._repo._transaction() as tx:
            return _resolve(tx, self._id, self._dag_id)

    def _data(self, *, allow_error=False):
        kind, datum = self._resolved()
        if not allow_error and kind == core.NODE_ERROR:
            raise DagExecutionError(_decode(datum))
        return datum

    def _operation(self):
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
        with self._repo._transaction() as tx:
            result = core.profile_provenance(tx,
                core.REC_NODE if self._dag_id is None else core.REC_DAG,
                self._id if self._dag_id is None else self._dag_id, _packed(key), map_key)
        if result["classification"] == "incomplete":
            raise InvalidStateError("DAG is still in progress")
        if result["node_id"] == bytes(16):
            return None, None
        return Node(self._repo, result["node_id"]), result["node_kind"]

    def _projection_builder(self, *nodes):
        for node in (self, *nodes):
            if not isinstance(node, Node):
                continue
            if node._repo is not self._repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            node._check()
        self._repo._ensure_writable()
        builder = _ACTIVE_BUILDER.get()
        if builder is not None and builder._repo is self._repo and builder._active:
            for node in (self, *nodes):
                if isinstance(node, Node):
                    builder._adopt(node)
            return builder
        return None

    def _selector(self, value):
        self._projection_builder(value)
        return value if isinstance(value, Node) else _Draft(_encode(value))

    def _project(self, datum, key, kind, *, map_key=False):
        self._projection_builder(key)
        role = MAP_KEY_ROLE if map_key else PROJECTION_ROLES[kind]
        _, source_kind = self._member_source(key._data(), map_key=map_key)
        return _author(self._repo, _Draft(datum,
            (role, tuple(zip(_source_names(role, 2), (self, key)))),
            core.NODE_LITERAL if source_kind is None else source_kind))

    @property
    def error(self):
        kind, datum = self._resolved()
        return _decode(datum) if kind == core.NODE_ERROR else None

    @property
    def value(self):
        return _decode(self._data())

    @property
    def dag(self):
        self._check()
        if self._dag_id is not None:
            # WIP bindings are inspectable even when its root is unfinished.
            with self._repo._transaction() as tx:
                core.txn_get_object(tx, core.REC_DAG, self._dag_id)
            return Dag(self._repo, self._dag_id)
        with self._repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, self._id))
            if core.object_view_info(view)[1] in (core.NODE_LITERAL, core.NODE_ERROR) or _profile(tx, target):
                return None
        return Dag(self._repo, target)

    def __call__(self, *args):
        """Apply an exact intrinsic and store its fulfilled result before return."""
        datum = self._data()
        uri = _decode_scalar(datum).text if datum.kind == core.DATUM_URI else None
        role = INTRINSIC_ROLES.get(uri)
        if role is None:
            raise TypeError("only exact intrinsic collection URI Nodes are callable")
        self._projection_builder()

        def adopt(node):
            self._projection_builder(node)
            return node

        if role in COLLECTION_ROLES.values():
            if uri == "dml://builtin/map/empty" and args:
                raise TypeError("map/empty requires no operands")
            if role == COLLECTION_ROLES[core.DATUM_LIST]:
                value = args
            elif role == COLLECTION_ROLES[core.DATUM_SET]:
                value = Set(args)
            elif role == COLLECTION_ROLES[core.DATUM_MULTISET]:
                value = Multiset(args)
            else:
                pairs = []
                for pair in args:
                    if isinstance(pair, Node):
                        adopt(pair)
                        data = pair._data()
                        if data.kind != core.DATUM_LIST or len(data.members) != 2:
                            raise TypeError("map/from_pairs requires pairs")
                        # Keep all pair projections in this application's temporary
                        # plan, so invalid later operands cannot leave partial writes.
                        pairs.append(pair._projection_drafts(data))
                    else:
                        if type(pair) not in (list, tuple) or len(pair) != 2:
                            raise TypeError("map/from_pairs requires pairs")
                        pairs.append(tuple(pair))
                value = Map(pairs)
            return _author(self._repo, _prepare_value(self._repo, value, adopt, operation=True))
        arity = 3 if role == MAP_INSERT_ROLE else 2
        if len(args) != arity:
            raise TypeError(f"intrinsic requires {arity} operands")
        nodes = _prepare_value(self._repo, args, adopt, operands=True)
        container, key = nodes[:2]
        # Literal operands are conversion buffers until this one application is stored.
        if not isinstance(container, Node):
            data = container._data()
            kind = core.DATUM_MAP if role in (MAP_INSERT_ROLE, MAP_KEY_ROLE) else next(
                kind for kind, projection in PROJECTION_ROLES.items() if projection == role)
            if data.kind != kind:
                raise TypeError("intrinsic container has the wrong collection kind")
            if role == MAP_INSERT_ROLE:
                result = _collection(core.DATUM_MAP, (*data.members,
                    (key._data(allow_error=True), nodes[2]._data(allow_error=True))))
            else:
                result = _select(data, key._data(), map_key=role == MAP_KEY_ROLE)
            _packed(result)
            result_kind = (core.NODE_LITERAL if role == MAP_INSERT_ROLE else
                           container._member_kind(key._data(), map_key=role == MAP_KEY_ROLE))
            return _author(self._repo, _Draft(result, (role,
                tuple(zip(_source_names(role, len(nodes)), nodes))), result_kind))
        if role == MAP_INSERT_ROLE:
            return container._insert(key, nodes[2])
        kind = core.DATUM_MAP if role == MAP_KEY_ROLE else next(
            kind for kind, projection in PROJECTION_ROLES.items() if projection == role)
        return container._get(key, expected=kind, map_key=role == MAP_KEY_ROLE)

    def _get(self, key, *, expected=None, map_key=False, datum=None):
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
        result = _collection(core.DATUM_MAP,
                             (*datum.members, (key._data(allow_error=True), item._data(allow_error=True))))
        _packed(result)
        return _author(self._repo, _Draft(result, (MAP_INSERT_ROLE,
            tuple(zip(_source_names(MAP_INSERT_ROLE, 3), (self, key, item))))))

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

    def _projection_drafts(self, datum, *, items=False):
        if datum.kind not in PROJECTION_ROLES:
            raise TypeError("a scalar DML Node is not iterable")
        self._projection_builder()
        with self._repo._transaction() as tx:
            sources = core.profile_members(tx, core.REC_NODE if self._dag_id is None else core.REC_DAG,
                                           self._id if self._dag_id is None else self._dag_id)
        drafts = []
        def append(member, selector, position, map_key=False):
            role = MAP_KEY_ROLE if map_key else PROJECTION_ROLES[datum.kind]
            _, kind = sources[position]
            drafts.append(_Draft(member, (role, tuple(zip(_source_names(role, 2), (self, selector)))),
                                 kind if kind else core.NODE_LITERAL))
        if datum.kind in (core.DATUM_LIST, core.DATUM_MULTISET):
            for index, member in enumerate(datum.members):
                append(member, _Draft(_scalar(index)), index)
        elif datum.kind == core.DATUM_SET:
            for index, member in enumerate(datum.members):
                append(member, _Draft(member), index)
        elif datum.kind == core.DATUM_MAP:
            for index, (key, value) in enumerate(datum.members):
                selector = _Draft(key)
                append(key, selector, index * 2, True)
                if items:
                    append(value, selector, index * 2 + 1)
        else:
            raise TypeError("a scalar DML Node is not iterable")
        return tuple(drafts)

    def __iter__(self):
        return iter(_author_many(self._repo, self._projection_drafts(self._data())))

    def items(self):
        datum = self._data()
        if datum.kind != core.DATUM_MAP:
            raise TypeError("items() requires a DML MAP Node")
        nodes = _author_many(self._repo, self._projection_drafts(datum, items=True))
        return iter(zip(nodes[::2], nodes[1::2]))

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

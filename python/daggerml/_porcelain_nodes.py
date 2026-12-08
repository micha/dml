"""Local DAG authoring and provenance-preserving value nodes."""

from collections.abc import Mapping
from contextvars import ContextVar
import re

from . import core
from ._porcelain_datums import (Map, Set, _collection, _decode, _read_datum,
                               _scalar, _write_datum)
from ._porcelain_errors import (IntegrityError, InvalidArgumentError, InvalidStateError,
                                NotFoundError)


_ACTIVE = ContextVar("daggerml_porcelain_builder", default=None)
_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,127}\Z", re.ASCII)
_ROLES = {
    core.DATUM_LIST: b"dml-porcelain-list-v1",
    core.DATUM_SET: b"dml-porcelain-set-v1",
    core.DATUM_MAP: b"dml-porcelain-map-v1",
}
_LIST_GET = b"dml-porcelain-list-get-v1"
_MAP_GET = b"dml-porcelain-map-get-v1"
# Lossless SET members and MAP keys are projections, not MAP value lookups.
_SET_GET = b"dml-porcelain-set-get-v1"
_MAP_KEY = b"dml-porcelain-map-key-v1"


def _name(name):
    if type(name) is not str or _NAME.fullmatch(name) is None:
        raise InvalidArgumentError("names require 1-128 ASCII name-profile characters")
    return name


def _put(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def _bindings(tx, identifier):
    view, root, count = core.object_decode(core.txn_get_object(tx, core.REC_DAG, identifier))
    return root, {name.decode("ascii"): node for node, name in
                  (core.object_view_binding(view, index) for index in range(count))}


def _resolve(tx, identifier, dag_id=None):
    """Resolve nested roots iteratively, including externally authored DAGs."""
    seen = set()
    if dag_id is not None:
        _, identifier, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, dag_id))
    while True:
        if identifier in seen:
            raise IntegrityError("cycle in nested node/DAG roots")
        seen.add(identifier)
        view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, identifier))
        _, kind = core.object_view_info(view)
        if kind == core.NODE_LITERAL:
            return _read_datum(tx, target)
        if kind != core.NODE_SUBDAG:
            raise IntegrityError("unsupported native node kind")
        _, identifier, _ = core.object_decode(core.txn_get_object(tx, core.REC_DAG, target))


class Node:
    """An immutable value association, never equal to a raw Python value.

    Nodes use object identity for equality and hashing. Use ``.value`` to compare
    ordinary Python values; canonical datum equality is checked independently
    when constructing native collections.
    """

    __slots__ = ("_repo", "_id", "_builder", "_datum_cache", "_role", "_links", "_dag_id")

    def __init__(self, repo, node_id, builder=None):
        self._repo = repo
        self._id = node_id
        self._builder = builder
        self._datum_cache = None
        self._role = None
        self._links = ()
        self._dag_id = None

    @classmethod
    def _from_dag(cls, repo, dag_id):
        # A Tree entry denotes the complete user DAG, not merely its result node.
        result = cls(repo, None)
        result._dag_id = dag_id
        return result

    @classmethod
    def _staged(cls, repo, datum, builder=None, *, role=None, links=()):
        result = cls(repo, None, builder)
        result._datum_cache = datum
        result._role = role
        result._links = tuple(links)
        return result

    def _datum(self):
        self._repo._ensure_open()
        if self._builder is not None and self._id is None and not self._builder._active:
            raise InvalidStateError("node belongs to an inactive, uncommitted DAG builder")
        if self._datum_cache is None:
            with self._repo._transaction() as tx:
                self._datum_cache = _resolve(tx, self._id, self._dag_id)
        return self._datum_cache

    @property
    def value(self):
        return _decode(self._datum())

    @property
    def dag(self):
        self._repo._ensure_open()
        if self._dag_id is not None:
            return Dag(self._repo, self._dag_id)
        if self._role is not None or self._id is None:
            return None
        with self._repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, self._id))
            if core.object_view_info(view)[1] == core.NODE_LITERAL:
                return None
            root, fields = _bindings(tx, target)
            if "role" in fields and fields.get("value") == root:
                role = _resolve(tx, fields["role"])
                if role.kind == core.DATUM_STRING and _decode(role).encode("utf-8") in (
                        *_ROLES.values(), _LIST_GET, _MAP_GET, _SET_GET, _MAP_KEY):
                    return None
        return Dag(self._repo, target)

    def __len__(self):
        datum = self._datum()
        if datum.kind not in (core.DATUM_LIST, core.DATUM_SET, core.DATUM_MAP):
            raise TypeError("only collection Nodes have a length")
        return len(datum.members)

    def _child(self, datum, key, role):
        active = _ACTIVE.get()
        if active is not None:
            active._check()
            active._adopt(self)
            key_node = active.put(key)
            return Node._staged(self._repo, datum, active, role=role,
                                links=(("container", self),
                                       ("index" if role == _LIST_GET else "key", key_node)))
        # A read-only projection retains its source if later bound into a DAG.
        key_node = Node._staged(self._repo, _scalar(key)) if not isinstance(key, Node) else key
        return Node._staged(self._repo, datum, role=role,
                            links=(("container", self),
                                   ("index" if role == _LIST_GET else "key", key_node)))

    def __getitem__(self, key):
        datum = self._datum()
        if datum.kind == core.DATUM_LIST:
            if type(key) is not int:
                raise TypeError("LIST index must be an integer")
            index = key if key >= 0 else len(datum.members) + key
            if not 0 <= index < len(datum.members):
                raise IndexError("LIST index out of range")
            return self._child(datum.members[index], key, _LIST_GET)
        if datum.kind == core.DATUM_MAP:
            active = _ACTIVE.get()
            if active is not None:
                key_node = active.put(key)
            elif isinstance(key, Node):
                if key._repo is not self._repo:
                    raise InvalidArgumentError("key Node belongs to another Repository")
                key_node = key
            else:
                key_node = _coerce(self._repo, None, key)[0]
            canonical = key_node._datum().key
            for candidate, value in datum.members:
                if candidate.key == canonical:
                    return self._child(value, key_node, _MAP_GET)
            raise KeyError(key)
        raise TypeError("only LIST and MAP Nodes support indexing")

    def __iter__(self):
        datum = self._datum()
        if datum.kind == core.DATUM_LIST:
            for index, item in enumerate(datum.members):
                yield self._child(item, index, _LIST_GET)
        elif datum.kind == core.DATUM_SET:
            # Retain the container and canonical member as a SET projection.
            for item in datum.members:
                active = _ACTIVE.get()
                if active is not None:
                    active._check()
                    active._adopt(self)
                yield Node._staged(self._repo, item, active,
                                   role=_SET_GET,
                                   links=(("container", self),
                                          ("key", Node._staged(self._repo, item, active))))
        else:
            raise TypeError("iterate LIST/SET Nodes; use items() for MAP Nodes")

    def items(self):
        datum = self._datum()
        if datum.kind != core.DATUM_MAP:
            raise TypeError("items() requires a MAP Node")
        for key, value in datum.members:
            active = _ACTIVE.get()
            if active is not None:
                active._check()
                active._adopt(self)
            key_node = Node._staged(self._repo, key, active,
                                    role=_MAP_KEY,
                                    links=(("container", self),
                                           ("key", Node._staged(self._repo, key, active))))
            yield key_node, self._child(value, key_node, _MAP_GET)


class Dag(Mapping):
    """Read-only named bindings of one committed user DAG (not its value)."""

    def __init__(self, repo, dag_id):
        self._repo = repo
        self._id = dag_id

    def _bindings(self):
        with self._repo._transaction() as tx:
            return _bindings(tx, self._id)[1]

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


def _coerce(repo, builder, value):
    pending, values, ancestors = [(value, None)], [], set()
    kinds = {list: core.DATUM_LIST, tuple: core.DATUM_LIST,
             set: core.DATUM_SET, frozenset: core.DATUM_SET,
             Set: core.DATUM_SET, dict: core.DATUM_MAP, Map: core.DATUM_MAP}
    while pending:
        current, finishing = pending.pop()
        if finishing is not None:
            kind, count = finishing
            children = values[-count:] if count else []
            if count:
                del values[-count:]
            ancestors.remove(id(current))
            has_node = any(has for _, has in children)
            if kind == core.DATUM_MAP:
                pairs = tuple(zip(children[::2], children[1::2]))
                members = tuple((key._datum(), item._datum())
                                for (key, _), (item, _) in pairs)
                links = tuple(part for index, ((key, _), (item, _)) in enumerate(pairs)
                              for part in ((f"key-{index}", key), (f"item-{index}", item)))
            else:
                members = tuple(node._datum() for node, _ in children)
                links = tuple((f"item-{index}", node) for index, (node, _) in enumerate(children))
            datum = _collection(kind, members)
            values.append((Node._staged(repo, datum, builder,
                                       role=_ROLES[kind] if has_node else None,
                                       links=links if has_node else ()), has_node))
        elif isinstance(current, Node):
            if builder is not None:
                builder._adopt(current)
            elif current._repo is not repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            current._datum()
            values.append((current, True))
        elif type(current) not in kinds:
            values.append((Node._staged(repo, _scalar(current), builder), False))
        else:
            if id(current) in ancestors:
                raise InvalidArgumentError("cyclic Python collections cannot be datums")
            ancestors.add(id(current))
            kind = kinds[type(current)]
            if kind == core.DATUM_MAP:
                pairs = current.pairs if type(current) is Map else current.items()
                children = tuple(part for pair in pairs for part in pair)
            else:
                children = tuple(current.items if type(current) is Set else current)
            pending.append((current, (kind, len(children))))
            pending.extend((item, None) for item in reversed(children))
    return values[0]


def _write_node(tx, node, written, datums):
    pending, active = [(node, False)], set()
    while pending:
        current, leaving = pending.pop()
        if current in written:
            continue
        if current._dag_id is not None:
            # Validate the exact foreign/GC-sensitive target in this txn.
            core.txn_get_object(tx, core.REC_DAG, current._dag_id)
            identifier = _put(tx, core.REC_NODE, core.NODE_SUBDAG, current._dag_id)
        elif current._id is not None:
            core.txn_get_object(tx, core.REC_NODE, current._id)
            identifier = current._id
        elif current._role is not None and not leaving:
            if current in active:
                raise IntegrityError("cycle in staged node graph")
            active.add(current)
            pending.append((current, True))
            pending.extend((link, False) for _, link in reversed(current._links))
            continue
        else:
            datum_id = _write_datum(tx, current._datum_cache, datums)
            root = _put(tx, core.REC_NODE, core.NODE_LITERAL, datum_id)
            if current._role is None:
                identifier = root
            else:
                role_id = _write_datum(tx, _scalar(current._role.decode("ascii")), datums)
                role_node = _put(tx, core.REC_NODE, core.NODE_LITERAL, role_id)
                fields = {"role": role_node, "value": root}
                fields.update((name, written[link]) for name, link in current._links)
                dag = _put(tx, core.REC_DAG, root,
                           *(part for name, link in fields.items() for part in (name.encode("ascii"), link)))
                identifier = _put(tx, core.REC_NODE, core.NODE_SUBDAG, dag)
                active.remove(current)
        written[current] = identifier
    return written[node]


class DagBuilder(Mapping):
    """An in-memory authoring scope; only commit briefly opens a write txn."""

    def __init__(self, head, name):
        self._head = head
        self._repo = head._repo
        self._name = _name(name)
        self._bindings = {}
        self._active = False
        self._entered = False
        self._token = None
        self._result = None
        self._written = None

    def __enter__(self):
        self._repo._ensure_open()
        if self._entered:
            raise InvalidStateError("DAG builder cannot be reentered")
        self._entered = self._active = True
        self._token = _ACTIVE.set(self)
        return self

    def __exit__(self, kind, value, traceback):
        self._active = False
        _ACTIVE.reset(self._token)

    def _check(self):
        self._repo._ensure_open()
        if not self._active:
            raise InvalidStateError("DAG builder is inactive or sealed")

    def _adopt(self, node):
        self._check()
        if node._repo is not self._repo:
            raise InvalidArgumentError("Node belongs to another Repository")
        if node._builder is not None and node._builder is not self and node._id is None:
            raise InvalidStateError("Node belongs to another uncommitted DAG builder")

    def put(self, value):
        self._check()
        return _coerce(self._repo, self, value)[0]

    def __setitem__(self, name, value):
        self._check()
        self._bindings[_name(name)] = self.put(value)

    def __getitem__(self, name):
        self._check()
        return self._bindings[name]

    def __iter__(self):
        self._check()
        return iter(sorted(self._bindings))

    def __len__(self):
        self._check()
        return len(self._bindings)

    def _write_dag(self, tx):
        written, datums = {}, {}
        root = _write_node(tx, self._result, written, datums)
        fields = [(name.encode("ascii"), _write_node(tx, node, written, datums))
                  for name, node in self._bindings.items()]
        identifier = _put(tx, core.REC_DAG, root, *(part for pair in fields for part in pair))
        self._written = written
        return identifier

    def commit(self, result):
        self._check()
        self._result = self.put(result)
        commit = self._head._publish_dag(self._name, self._write_dag)
        for node, identifier in self._written.items():
            node._id = identifier
        self._active = False
        return commit

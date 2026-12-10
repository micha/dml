"""In-memory DAG authoring with one short atomic publication."""

from collections.abc import Mapping

from . import core
from ._porcelain import _name, _put
from ._porcelain_datums import _collection, _freeze, _scalar, _write_datum
from ._porcelain_errors import (DagExecutionError, IntegrityError, InvalidArgumentError,
                                InvalidStateError, NotFoundError)
from ._porcelain_nodes import Node, _ACTIVE_BUILDER
from ._porcelain_profiles import COLLECTION_ROLES


class DagBuilder(Mapping):
    """A single-use authoring context; exiting without commit silently aborts."""

    def __init__(self, head, name):
        _name(name)
        head._repo._ensure_open()
        self._head, self._repo, self._name = head, head._repo, name
        self._base = None
        self._bindings = {}
        self._active = self._entered = False
        self._token = None

    def __enter__(self):
        self._repo._ensure_open()
        if self._entered:
            raise InvalidStateError("DAG builder cannot be reentered")
        self._base = self._head.commit
        self._entered = self._active = True
        self._token = _ACTIVE_BUILDER.set(self)
        return self

    def __exit__(self, *exc):
        self._active = False
        if self._token is not None:
            _ACTIVE_BUILDER.reset(self._token)
            self._token = None

    def _check(self):
        self._repo._ensure_open()
        if not self._active:
            raise InvalidStateError("DAG builder is inactive or sealed")

    def _adopt(self, node):
        """Check every staged/synthetic edge, without reading committed aliases."""
        self._check()
        pending, seen = [node], set()
        while pending:
            current = pending.pop()
            if current in seen:
                continue
            seen.add(current)
            if current._repo is not self._repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            current._check()
            if current._owner is not None and current._owner is not self:
                raise InvalidStateError("Node belongs to another active DAG builder")
            if current._op is not None:
                pending.extend(child for _, child in current._op[1])
                if current._owner is None:
                    # Refresh outside the write transaction. The writer validates
                    # each native source again and uses only this immutable copy.
                    current._datum = current._data(allow_error=True)
        return node

    def put(self, value):
        self._check()
        if isinstance(value, Node):
            return self._adopt(value)

        def scalar(current):
            if isinstance(current, Node):
                node = self._adopt(current)
                return node._data(allow_error=True), node, True
            datum = _scalar(current)
            return datum, Node._staged(self, datum), False

        def collection(kind, children):
            children = tuple(children)
            flat = tuple(part for pair in children for part in pair) if kind == core.DATUM_MAP else children
            members = (tuple((key[0], item[0]) for key, item in children)
                       if kind == core.DATUM_MAP else tuple(child[0] for child in children))
            datum = _collection(kind, members)
            mixed = any(child[2] for child in flat)
            if kind == core.DATUM_ERROR:
                return datum, Node._staged(self, datum), False
            op = None
            if mixed:
                if kind == core.DATUM_MAP:
                    links = tuple(link for index, (key, item) in enumerate(children)
                                  for link in ((f"key.{index}", key[1]), (f"item.{index}", item[1])))
                else:
                    links = tuple((f"member.{index}", child[1]) for index, child in enumerate(children))
                op = COLLECTION_ROLES[kind], links
            return datum, Node._staged(self, datum, op), mixed

        # All Python collection traversal, copying and validation precedes LMDB.
        return _freeze(value, scalar, collection)[1]

    def __setitem__(self, name, value):
        self._check()
        _name(name)
        self._bindings[name] = self.put(value)

    def __getitem__(self, name):
        self._check()
        _name(name)
        try:
            return self._bindings[name]
        except KeyError:
            raise NotFoundError(f"binding {name!r} was not found") from None

    def __iter__(self):
        self._check()
        return iter(sorted(self._bindings))

    def __len__(self):
        self._check()
        return len(self._bindings)

    def commit(self, result):
        self._check()
        root = self.put(result)
        error = root.error
        if error is not None:
            raise DagExecutionError(error)
        for node in self._bindings.values():
            self._adopt(node)
        written, datums = {}, {}

        def write_node(tx, node):
            pending, active = [(node, False)], set()
            while pending:
                current, leaving = pending.pop()
                if current in written:
                    continue
                if not leaving:
                    if current in active:
                        raise IntegrityError("cycle in staged Node provenance")
                    current._check()
                    if current._dag_id is not None:
                        # Keep the complete selected boundary and named bindings.
                        core.txn_get_object(tx, core.REC_DAG, current._dag_id)
                        written[current] = _put(tx, core.REC_NODE, core.NODE_SUBDAG, current._dag_id)
                        continue
                    if current._id is not None:
                        core.txn_get_object(tx, core.REC_NODE, current._id)
                        written[current] = current._id
                        continue
                    if current._op is not None:
                        active.add(current)
                        pending.append((current, True))
                        pending.extend((child, False) for _, child in reversed(current._op[1]))
                        continue
                literal = _put(tx, core.REC_NODE, current._kind,
                               _write_datum(tx, current._datum, datums))
                if current._op is None:
                    written[current] = literal
                    continue
                role, links = current._op
                role_node = _put(tx, core.REC_NODE, core.NODE_LITERAL,
                                 _write_datum(tx, _scalar(role), datums))
                fields = [("role", role_node), ("value", literal)]
                fields.extend((name, written[child]) for name, child in links)
                dag_id = _put(tx, core.REC_DAG, literal,
                              *(part for name, identifier in fields
                                for part in (name.encode("ascii"), identifier)))
                written[current] = _put(tx, core.REC_NODE, core.NODE_SUBDAG, dag_id)
                active.remove(current)
            return written[node]

        def write_dag(tx):
            root_id = write_node(tx, root)
            fields = [(name.encode("ascii"), write_node(tx, node))
                      for name, node in self._bindings.items()]
            return _put(tx, core.REC_DAG, root_id,
                        *(part for pair in fields for part in pair))

        commit = self._head._publish_dag(self._name, self._base, write_dag)
        # Never promote wrappers or advance their lifetime before txn_commit.
        for node, identifier in written.items():
            if node._owner is self:
                node._id = identifier
                node._owner = node._datum = node._op = None
        self._active = False
        return commit

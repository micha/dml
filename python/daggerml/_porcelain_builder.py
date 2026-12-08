"""In-memory literal DAG authoring with one short atomic publication."""

from collections.abc import Mapping

from . import core
from ._porcelain import _name, _put
from ._porcelain_datums import _encode, _write_datum
from ._porcelain_errors import InvalidArgumentError, InvalidStateError, NotFoundError
from ._porcelain_nodes import Node


class DagBuilder(Mapping):
    """A single-use authoring context; exiting without commit silently aborts."""

    def __init__(self, head, name):
        _name(name)
        head._repo._ensure_open()
        self._head, self._repo, self._name = head, head._repo, name
        self._base = None
        self._bindings = {}
        self._active = self._entered = False

    def __enter__(self):
        self._repo._ensure_open()
        if self._entered:
            raise InvalidStateError("DAG builder cannot be reentered")
        self._base = self._head.commit
        self._entered = self._active = True
        return self

    def __exit__(self, *exc):
        self._active = False

    def _check(self):
        self._repo._ensure_open()
        if not self._active:
            raise InvalidStateError("DAG builder is inactive or sealed")

    def put(self, value):
        self._check()
        if isinstance(value, Node):
            if value._repo is not self._repo:
                raise InvalidArgumentError("Node belongs to another Repository")
            value._check()
            if value._owner is not None and value._owner is not self:
                raise InvalidStateError("Node belongs to another active DAG builder")
            return value
        # Exact immutable staged values: no encoding or user collection traversal
        # is deferred to the publication transaction. Nested Nodes are rejected.
        return Node._staged(self, _encode(value))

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
        written, datums = {}, {}

        def write_node(tx, node):
            if node in written:
                return written[node]
            if node._dag_id is not None:
                # Retain the whole selected DAG, including its named bindings.
                core.txn_get_object(tx, core.REC_DAG, node._dag_id)
                identifier = _put(tx, core.REC_NODE, core.NODE_SUBDAG, node._dag_id)
            elif node._id is not None:
                core.txn_get_object(tx, core.REC_NODE, node._id)
                identifier = node._id
            else:
                identifier = _put(tx, core.REC_NODE, core.NODE_LITERAL,
                                  _write_datum(tx, node._datum, datums))
            written[node] = identifier
            return identifier

        def write_dag(tx):
            root_id = write_node(tx, root)
            fields = [(name.encode("ascii"), write_node(tx, node))
                      for name, node in self._bindings.items()]
            return _put(tx, core.REC_DAG, root_id,
                        *(part for pair in fields for part in pair))

        commit = self._head._publish_dag(self._name, self._base, write_dag)
        # Do not promote wrappers or advance their lifetime before txn_commit.
        for node, identifier in written.items():
            if node._owner is self:
                node._id = identifier
                node._owner = node._datum = None
        self._active = False
        return commit

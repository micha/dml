"""Read-only committed views and the private literal-staging Node seam."""

from collections.abc import Mapping
import re

from . import core
from ._porcelain_datums import _decode, _read_datum
from ._porcelain_errors import IntegrityError, InvalidArgumentError, NotFoundError


_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,127}\Z", re.ASCII)


def _name(name):
    if type(name) is not str or _NAME.fullmatch(name) is None:
        raise InvalidArgumentError("names require 1-128 ASCII name-profile characters")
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
    """Follow native sub-DAG roots iteratively, without executing anything."""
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
    """A read-only native value association, with identity equality/hashing."""

    __slots__ = ("_repo", "_id", "_dag_id", "_owner", "_datum")

    def __init__(self, repo, node_id):
        self._repo = repo
        self._id = _id(node_id)
        self._dag_id = self._owner = self._datum = None

    @classmethod
    def _staged(cls, builder, datum):
        result = cls.__new__(cls)
        result._repo = builder._repo
        result._id = result._dag_id = None
        result._owner, result._datum = builder, datum
        return result

    @classmethod
    def _from_dag(cls, repo, dag_id):
        # A Tree entry denotes its whole DAG, even when that DAG's root is literal.
        result = cls.__new__(cls)
        result._repo = repo
        result._id = None
        result._dag_id = _id(dag_id)
        result._owner = result._datum = None
        return result

    def _check(self):
        self._repo._ensure_open()
        if self._owner is not None:
            self._owner._check()

    @property
    def value(self):
        self._check()
        if self._owner is not None:
            return _decode(self._datum)
        with self._repo._transaction() as tx:
            datum = _resolve(tx, self._id, self._dag_id)
        return _decode(datum)

    @property
    def dag(self):
        self._check()
        if self._owner is not None:
            return None
        if self._dag_id is not None:
            return Dag(self._repo, self._dag_id)
        with self._repo._transaction() as tx:
            view, target, _ = core.object_decode(core.txn_get_object(tx, core.REC_NODE, self._id))
            if core.object_view_info(view)[1] == core.NODE_LITERAL:
                return None
        return Dag(self._repo, target)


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

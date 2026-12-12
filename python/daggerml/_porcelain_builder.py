"""Write-through DAG authoring, durable WIP roots and atomic publication."""

from collections.abc import Mapping
import secrets
import time

from . import core
from ._porcelain import Commit, _name, _put, _write_tree
from ._porcelain_datums import Error, _collection, _encode, _freeze, _scalar, _write_datum
from ._porcelain_errors import (ConflictError, DagExecutionError, IntegrityError,
                                InvalidArgumentError, InvalidStateError, NotFoundError)
from ._porcelain_nodes import Node, _ACTIVE_BUILDER
from ._porcelain_profiles import COLLECTION_ROLES, WIP_ROLE, _is_wip_root


class DagBuilder(Mapping):
    """A single-use, immediately active builder, with or without a context."""

    def __init__(self, head, name):
        _name(name)
        head._repo._ensure_open()
        self._head, self._repo, self._name = head, head._repo, name
        self._base = head.commit
        self._bindings, self._pins = {}, frozenset()
        self._active, self._entered, self._token = True, False, None
        self._index_name = f"{time.time_ns():020d}-{secrets.token_hex(12)}"
        with self._repo._transaction(write=True) as tx:
            identifier = self._write_wip(tx, {}, self._pins)
            core.txn_index_create(tx, _name(self.index_name), identifier)
        self._wip_id = identifier

    @property
    def index_name(self):
        """Durable, local-only staging ref name (also retained after sealing)."""
        return self._index_name

    def __enter__(self):
        self._check()
        if self._entered:
            raise InvalidStateError("DAG builder cannot be reentered")
        self._entered = True
        self._token = _ACTIVE_BUILDER.set(self)
        return self

    def __exit__(self, exc_type, exc, tb):
        # Even closed repositories and post-terminal exceptions restore context.
        if self._token is not None:
            _ACTIVE_BUILDER.reset(self._token)
            self._token = None
        if not self._active:
            return False
        if exc_type is not None:
            self._exit_fail(exc)
            return False
        # Raise before publication so a publication failure has the missing
        # terminal operation as its real Python exception context too.
        try:
            raise InvalidStateError("DAG exited without calling commit(), fail(), or abort()")
        except InvalidStateError as missing:
            self._exit_fail(missing)
            raise

    def _exit_fail(self, error):
        try:
            self.fail(error)
        except BaseException as failure:
            if isinstance(failure, ConflictError):
                try:
                    self._retain_error(error)
                except BaseException:
                    # Never replace the publication error or recreate a removed
                    # index. If storage is unavailable, the last WIP stays put.
                    pass
            self._active = False
            # Translation may already carry a native explicit cause. Preserve
            # that diagnostic while making the triggering user error direct.
            failure.__context__ = error
            raise

    def _check(self):
        self._repo._ensure_open()
        if not self._active:
            raise InvalidStateError("DAG builder is inactive or sealed")

    def _guard_index(self, tx):
        try:
            core.txn_ref_check_expected(tx, core.REF_INDEX, None, _name(self.index_name), self._wip_id)
        except core.Error as error:
            if error.args[0] == "invalid_state":
                raise ConflictError("DAG index was deleted or moved", native_code=error.args[1]) from error
            raise

    def _adopt(self, node):
        """Validate lazy edges before the write; native sources are rechecked in it."""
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
            if current._id is not None or current._dag_id is not None:
                with self._repo._transaction() as tx:
                    if _is_wip_root(tx, current._id, current._dag_id):
                        raise InvalidStateError("DAG is still in progress")
            if current._op is not None:
                pending.extend(child for _, child in current._op[1])
                current._datum = current._data(allow_error=True)
        return node

    def _prepare(self, value):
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

        # Python collection traversal, copying and validation never hold a writer.
        return _freeze(value, scalar, collection)[1]

    def _write_node(self, tx, node):
        written, datums = {}, {}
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
        return written[node], written

    @staticmethod
    def _promote(written):
        # No wrapper or builder state changes before native txn_commit succeeds.
        for node, identifier in written.items():
            node._id = identifier
            node._owner = node._datum = node._op = node._source = None

    def _write_wip(self, tx, bindings, pins, error_id=None):
        datums = {}
        role = _put(tx, core.REC_NODE, core.NODE_LITERAL,
                    _write_datum(tx, _scalar(WIP_ROLE), datums))
        value = error_id if error_id is not None else _put(
            tx, core.REC_NODE, core.NODE_LITERAL, _write_datum(tx, _scalar(None), datums))
        fields = [(b"role", role), (b"value", value)]
        fields.extend((f"pin.{index}".encode("ascii"), identifier)
                      for index, identifier in enumerate(sorted(pins)))
        envelope = _put(tx, core.REC_DAG, value, *(part for pair in fields for part in pair))
        root = _put(tx, core.REC_NODE, core.NODE_SUBDAG, envelope)
        dag = _put(tx, core.REC_DAG, root,
                   *(part for name, identifier in bindings.items()
                     for part in (_name(name), identifier)))
        entries = self._base._tree(tx)
        entries[self._name] = dag
        return _put(tx, core.REC_COMMIT, _write_tree(tx, entries), self._base.id)

    def _store(self, value, binding=None):
        self._check()
        root = self._prepare(value)
        fields = {name: node._id for name, node in self._bindings.items()}
        with self._repo._transaction(write=True) as tx:
            self._guard_index(tx)
            identifier, written = self._write_node(tx, root)
            pins = self._pins.union(written.values())
            if binding is not None:
                fields[binding] = identifier
            wip = self._write_wip(tx, fields, pins)
            core.txn_ref_update_expected(tx, core.REF_INDEX, _name(self.index_name), wip, self._wip_id)
        self._promote(written)
        self._pins, self._wip_id = pins, wip
        if binding is not None:
            self._bindings[binding] = root
        return root

    def put(self, value):
        return self._store(value)

    def __setitem__(self, name, value):
        self._check()
        _name(name)
        self._store(value, name)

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

    def _publish(self, root):
        with self._repo._transaction(write=True) as tx:
            self._head._guard(tx, self._base.id)
            self._guard_index(tx)
            core.txn_index_delete_expected(tx, _name(self.index_name), self._wip_id)
            identifier, written = self._write_node(tx, root)
            fields = [(name.encode("ascii"), node._id) for name, node in self._bindings.items()]
            dag = _put(tx, core.REC_DAG, identifier, *(part for pair in fields for part in pair))
            entries = self._base._tree(tx)
            entries[self._name] = dag
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), self._base.id)
            core.txn_ref_update_expected(tx, core.REF_HEAD, _name(self._head.name), new_id, self._base.id)
        self._promote(written)
        self._head._commit = Commit(self._repo, new_id)
        self._active = False
        return self._head.commit

    def commit(self, result):
        self._check()
        root = self._prepare(result)
        error = root.error
        if error is not None:
            raise DagExecutionError(error)
        return self._publish(root)

    def _error_node(self, error):
        if isinstance(error, BaseException):
            error = Error.from_exception(error)
        elif type(error) is str:
            error = Error("builtins.RuntimeError", error)
        elif type(error) is not Error:
            raise InvalidArgumentError("fail requires a BaseException, Error or str")
        node = Node._staged(self, _encode(error))
        node._kind = core.NODE_ERROR
        return node

    def fail(self, error):
        self._check()
        return self._publish(self._error_node(error))

    def _retain_error(self, error):
        root = self._error_node(error)
        with self._repo._transaction(write=True) as tx:
            self._guard_index(tx)
            identifier, written = self._write_node(tx, root)
            pins = self._pins.union(written.values())
            fields = {name: node._id for name, node in self._bindings.items()}
            wip = self._write_wip(tx, fields, pins, identifier)
            core.txn_ref_update_expected(tx, core.REF_INDEX, _name(self.index_name), wip, self._wip_id)
        self._pins, self._wip_id = pins, wip

    def abort(self):
        self._check()
        with self._repo._transaction(write=True) as tx:
            self._guard_index(tx)
            core.txn_index_delete_expected(tx, _name(self.index_name), self._wip_id)
        self._active = False

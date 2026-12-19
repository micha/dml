"""Write-through DAG authoring, durable WIP roots and atomic publication."""

from collections.abc import Mapping
import secrets
import time

from . import core
from ._porcelain import Commit, _name
from ._porcelain_datums import Error, _encode
from ._porcelain_errors import (ConflictError, DagExecutionError,
                                InvalidArgumentError, InvalidStateError, NotFoundError,
                                translate)
from ._porcelain_nodes import Node, _Draft, _ACTIVE_BUILDER, _plan_node, _plan_nodes, _prepare_value
from ._porcelain_profiles import ROLE_IDS, _is_wip_root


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
        with self._repo._transaction() as tx:
            capture = core.author_capture(tx, _name(head.name), self._base.id,
                                          _name(name), _name(self.index_name))
        with self._repo._transaction(write=True) as tx:
            capture, identifier = core.author_wip_start(tx, capture)
        self._capture, self._wip_id = capture, identifier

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

    def _adopt(self, node):
        """Check repository and WIP boundaries; the writer rechecks sources."""
        self._check()
        if node._repo is not self._repo:
            raise InvalidArgumentError("Node belongs to another Repository")
        node._check()
        with self._repo._transaction() as tx:
            if _is_wip_root(tx, node._id, node._dag_id):
                raise InvalidStateError("DAG is still in progress")
        return node

    def _prepare(self, value):
        return _prepare_value(self._repo, value, self._adopt)

    _plan_node = staticmethod(_plan_node)

    def _store_drafts(self, roots, binding=None):
        self._check()
        plan, originals = self._plan_node(roots[0]) if len(roots) == 1 else _plan_nodes(roots)
        positions = {node: index for index, node in enumerate(originals)}
        root_positions = tuple(positions[root] for root in roots)
        results = tuple(root if isinstance(root, Node) else Node(self._repo, bytes(16)) for root in roots)
        bindings = dict(self._bindings)
        if binding is not None:
            bindings[binding] = results[0]
        with self._repo._transaction(write=True) as tx:
            capture, wip, ids = core.author_wip_append(
                tx, self._capture, plan, None if binding is None else _name(binding))
            pins = frozenset(core.author_capture_info(capture)[3])
            written = tuple((node, identifier) for node, identifier in zip(originals, ids)
                            if isinstance(node, Node)) + tuple(
                                (result, ids[position]) for result, position in zip(results, root_positions))
        # All fallible result/binding allocation precedes commit. Publish real
        # identities and the immutable successor only after storage succeeds.
        for node, identifier in written:
            Node._id.__set__(node, identifier)
        self._capture, self._pins, self._wip_id = capture, pins, wip
        self._bindings = bindings
        return results

    def _store_draft(self, root, binding=None):
        return self._store_drafts((root,), binding)[0]

    def _store(self, value, binding=None):
        self._check()
        return self._store_draft(self._prepare(value), binding)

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
        stored = isinstance(root, Node) and root._dag_id is None
        plan, _ = (None, ()) if stored else self._plan_node(root)
        with self._repo._transaction(write=True) as tx:
            if stored:
                capture, outcome = core.author_promote(tx, self._capture, root._id)
            else:
                capture, outcome, _ = core.author_finalize(tx, self._capture, plan)
            published = Commit(self._repo, outcome["commit"])
        self._capture = capture
        self._head._commit = published
        self._active = False
        return self._head.commit

    def commit(self, result):
        self._check()
        root = self._prepare(result)
        # Resolve stored Nodes without converting failures into literal ERRORs.
        if isinstance(root, Node):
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
        return _Draft(_encode(error), kind=core.NODE_ERROR)

    def fail(self, error):
        self._check()
        return self._publish(self._error_node(error))

    def _retain_error(self, error):
        root = self._error_node(error)
        plan, _ = self._plan_node(root)
        with self._repo._transaction(write=True) as tx:
            capture, outcome, _ = core.author_retain_error(tx, self._capture, plan)
            pins = frozenset(core.author_capture_info(capture)[3])
        self._capture, self._pins, self._wip_id = capture, pins, outcome["index"]

    def abort(self):
        self._check()
        with self._repo._transaction(write=True) as tx:
            capture, _ = core.author_abort(tx, self._capture)
        self._capture = capture
        self._active = False

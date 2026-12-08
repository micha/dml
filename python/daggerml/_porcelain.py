"""Local branch porcelain over the unchanged native repository API."""

from collections.abc import Mapping, MutableMapping
from contextlib import contextmanager
import os
import re

from . import core
from ._porcelain_errors import (
    ConflictError, IntegrityError, InvalidArgumentError, InvalidStateError,
    MergeConflictError, NotFoundError, translate,
)


_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}\Z", re.ASCII)
# Fail closed rather than consuming unbounded memory on an imported history.
_MAX_COMMITS = 100_000
_MAX_PARENT_EDGES = 1_000_000


def _name(value):
    if type(value) is not str or _NAME.fullmatch(value) is None:
        raise InvalidArgumentError("names must be 1–128 ASCII letters, digits, '.', '_' or '-', starting with a letter or digit")
    return value.encode("ascii")


def _put(tx, kind, *fields):
    return core.txn_put_object(tx, kind, core.object_encode(kind, *fields))


def _tree(tx, commit_id):
    _, tree_id, _ = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, commit_id))
    view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_TREE, tree_id))
    return {name.decode("ascii"): dag_id for dag_id, name in
            (core.object_view_entry(view, i) for i in range(count))}


def _write_tree(tx, entries):
    return _put(tx, core.REC_TREE,
                *(field for name, dag in entries.items() for field in (_name(name), dag)))


class Repository:
    """An explicitly closed local repository; IDs are always 16-byte bytes."""

    def __init__(self, path, *, create=False, default_branch="main", map_size=0):
        if type(create) is not bool:
            raise InvalidArgumentError("create must be bool")
        if type(map_size) is not int or not 0 <= map_size <= (1 << 64) - 1:
            raise InvalidArgumentError("map_size must be a nonnegative 64-bit integer")
        if default_branch is not None:
            _name(default_branch)
        self._handle = None
        # A ref-less *existing* environment is not a newly initialized repo.
        path = os.fspath(path)
        data = os.path.join(path, b"data.mdb" if isinstance(path, bytes) else "data.mdb")
        new = create and not os.path.lexists(data)
        try:
            self._handle = core.repo_open(path, create, map_size)
            self.refs = Refs(self)
            if new and default_branch is not None:
                with self._transaction(write=True) as tx:
                    stats = core.txn_stats(tx)
                    if stats["entries"] == 1 and stats["schema"] == 1:
                        tree = _put(tx, core.REC_TREE)
                        root = _put(tx, core.REC_COMMIT, tree)
                        core.txn_ref_create(tx, _name(default_branch), root)
        except core.Error as error:
            self.close()
            raise translate(error) from error
        except BaseException:
            self.close()
            raise

    def _ensure_open(self):
        if self._handle is None:
            raise InvalidStateError("repository is closed")

    @contextmanager
    def _transaction(self, write=False):
        self._ensure_open()
        tx = None
        try:
            tx = core.txn_begin(self._handle, core.TXN_WRITE if write else core.TXN_READ)
            yield tx
            if write:
                core.txn_commit(tx)
        except core.Error as error:
            raise translate(error) from error
        finally:
            if tx is not None:
                core.txn_abort(tx)

    def close(self):
        if self._handle is not None:
            try:
                core.repo_close(self._handle)
            except core.Error as error:
                raise translate(error) from error
            self._handle = None

    def __enter__(self):
        self._ensure_open()
        return self

    def __exit__(self, *exc):
        self.close()


class Refs:
    """The local heads namespace."""

    def __init__(self, repo):
        self.heads = Heads(repo)


class Heads(MutableMapping):
    def __init__(self, repo):
        self._repo = repo

    def __getitem__(self, name):
        encoded = _name(name)
        with self._repo._transaction() as tx:
            tip = core.txn_ref_get(tx, encoded)
        return Head(self._repo, name, tip)

    def __setitem__(self, name, value):
        encoded = _name(name)
        commit = _same_commit(self._repo, value)
        with self._repo._transaction(write=True) as tx:
            core.txn_ref_create(tx, encoded, commit.id)

    def __delitem__(self, name):
        self.pop(name)

    def __iter__(self):
        with self._repo._transaction() as tx:
            names = [name.decode("ascii") for name, _ in core.txn_ref_list(tx)]
        return iter(names)

    def __len__(self):
        with self._repo._transaction() as tx:
            return len(core.txn_ref_list(tx))

    def pop(self, name, *default):
        if len(default) > 1:
            raise TypeError(f"pop expected at most 2 arguments, got {len(default) + 1}")
        encoded = _name(name)
        with self._repo._transaction(write=True) as tx:
            try:
                tip = core.txn_ref_get(tx, encoded)
            except core.Error as error:
                if error.args[0] == "not_found" and default:
                    return default[0]
                raise
            core.txn_ref_delete_expected(tx, encoded, tip)
        return Commit(self._repo, tip)


class Commit(Mapping):
    """An immutable snapshot, never an authoring target."""

    __slots__ = ("_repo", "_id")

    def __init__(self, repo, id):
        if type(id) is not bytes or len(id) != 16:
            raise InvalidArgumentError("commit ID must be exactly 16 bytes")
        self._repo, self._id = repo, id

    @property
    def id(self):
        return self._id

    @property
    def parents(self):
        with self._repo._transaction() as tx:
            view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, self.id))
            return tuple(Commit(self._repo, core.object_view_parent(view, i)) for i in range(count))

    def _tree(self, tx):
        return _tree(tx, self.id)

    def __getitem__(self, name):
        from ._porcelain_nodes import Node
        _name(name)
        with self._repo._transaction() as tx:
            try:
                dag_id = self._tree(tx)[name]
            except KeyError:
                raise NotFoundError(f"DAG {name!r} was not found") from None
        return Node._from_dag(self._repo, dag_id)

    def __iter__(self):
        with self._repo._transaction() as tx:
            return iter(self._tree(tx))

    def __len__(self):
        with self._repo._transaction() as tx:
            return len(self._tree(tx))

    def __eq__(self, other):
        if not isinstance(other, Commit):
            return False
        return self._repo is other._repo and self.id == other.id

    def __hash__(self):
        return hash((id(self._repo), self.id))


class Head(Mapping):
    """A mutable branch handle pinned to its last observed commit."""

    def __init__(self, repo, name, id):
        _name(name)
        self._repo, self._name, self._commit = repo, name, Commit(repo, id)

    @property
    def name(self):
        return self._name

    @property
    def commit(self):
        return self._commit

    @property
    def id(self):
        return self.commit.id

    @property
    def parents(self):
        return self.commit.parents

    def __getitem__(self, name):
        return self.commit[name]

    def __iter__(self):
        return iter(self.commit)

    def __len__(self):
        return len(self.commit)

    def _guard(self, tx):
        try:
            actual = core.txn_ref_get(tx, _name(self.name))
        except core.Error as error:
            if error.args[0] == "not_found":
                raise ConflictError("branch was deleted") from error
            raise
        if actual != self.id:
            raise ConflictError("branch moved since this Head was observed")

    def _publish_dag(self, name, writer):
        _name(name)
        with self._repo._transaction(write=True) as tx:
            self._guard(tx)
            entries = self.commit._tree(tx)
            entries[name] = writer(tx)
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), self.id)
            core.txn_ref_update(tx, _name(self.name), new_id)
        self._commit = Commit(self._repo, new_id)
        return self.commit

    def dag(self, name):
        from ._porcelain_nodes import DagBuilder
        _name(name)
        self._repo._ensure_open()
        return DagBuilder(self, name)

    def __delitem__(self, name):
        _name(name)
        with self._repo._transaction(write=True) as tx:
            self._guard(tx)
            entries = self.commit._tree(tx)
            if name not in entries:
                raise NotFoundError(f"DAG {name!r} was not found")
            del entries[name]
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), self.id)
            core.txn_ref_update(tx, _name(self.name), new_id)
        self._commit = Commit(self._repo, new_id)

    def delete(self):
        with self._repo._transaction(write=True) as tx:
            self._guard(tx)
            core.txn_ref_delete_expected(tx, _name(self.name), self.id)

    def merge(self, other, *, ff_only=False):
        if type(ff_only) is not bool:
            raise InvalidArgumentError("ff_only must be bool")
        theirs = _same_commit(self._repo, other)
        with self._repo._transaction(write=True) as tx:
            self._guard(tx)
            graph = _commit_graph(tx, (self.id, theirs.id))
            ours_anc = _ancestors(graph, self.id)
            their_anc = _ancestors(graph, theirs.id)
            if theirs.id in ours_anc:
                return self.commit
            if self.id in their_anc:
                new_id = theirs.id
            else:
                if ff_only:
                    raise MergeConflictError("diverged histories cannot fast-forward")
                common = ours_anc & their_anc
                # Every common ancestor that is a parent of another common
                # ancestor is not lowest. Closure means direct parents suffice.
                nonlowest = {p for c in common for p in graph[c] if p in common}
                lowest = common - nonlowest
                if len(lowest) != 1:
                    raise MergeConflictError("merge requires exactly one lowest common ancestor")
                base = _tree(tx, next(iter(lowest)))
                ours, theirs_tree = self.commit._tree(tx), theirs._tree(tx)
                entries = _merge_trees(base, ours, theirs_tree)
                new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), self.id, theirs.id)
            core.txn_ref_update(tx, _name(self.name), new_id)
        self._commit = Commit(self._repo, new_id)
        return self.commit


def _same_commit(repo, value):
    if isinstance(value, Head):
        value = value.commit
    if not isinstance(value, Commit) or value._repo is not repo:
        raise InvalidArgumentError("expected a Head or Commit from this Repository")
    return value


def _commit_graph(tx, roots):
    """Tri-color iterative DFS: bound vertices/edges and reject cycles."""
    graph, colors = {}, {}
    edges = 0
    for root in roots:
        stack = [(root, False)]
        while stack:
            current, leaving = stack.pop()
            if leaving:
                colors[current] = 2
                continue
            color = colors.get(current, 0)
            if color == 1:
                raise IntegrityError("cycle in commit graph")
            if color == 2:
                continue
            if len(graph) >= _MAX_COMMITS:
                raise IntegrityError("commit traversal limit exceeded")
            view, _, count = core.object_decode(core.txn_get_object(tx, core.REC_COMMIT, current))
            edges += count
            if edges > _MAX_PARENT_EDGES:
                raise IntegrityError("commit parent-edge traversal limit exceeded")
            parents = tuple(core.object_view_parent(view, i) for i in range(count))
            graph[current] = parents
            colors[current] = 1
            stack.append((current, True))
            stack.extend((p, False) for p in reversed(parents))
    return graph


def _ancestors(graph, root):
    seen, stack = set(), [root]
    while stack:
        current = stack.pop()
        if current not in seen:
            seen.add(current)
            stack.extend(graph[current])
    return seen


def _merge_trees(base, ours, theirs):
    absent = object()
    result = {}
    for name in base.keys() | ours.keys() | theirs.keys():
        b, o, t = base.get(name, absent), ours.get(name, absent), theirs.get(name, absent)
        if o == t or t == b:
            chosen = o
        elif o == b:
            chosen = t
        else:
            raise MergeConflictError(f"conflicting edits to DAG {name!r}")
        if chosen is not absent:
            result[name] = chosen
    return result


def open(path, *, create=False, default_branch="main", map_size=0):
    """Open a local repository, optionally initializing its default branch."""
    return Repository(path, create=create, default_branch=default_branch, map_size=map_size)

"""Local branch and tag porcelain over the native repository API."""

from collections.abc import Mapping, MutableMapping
from contextlib import contextmanager
import os
import re
import weakref

from . import core
from ._porcelain_errors import (
    ConflictError, IntegrityError, InvalidArgumentError, InvalidStateError,
    MergeConflictError, NotFoundError, translate,
)


_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}\Z", re.ASCII)

# Total union-closure limits, not recursion-depth limits or configurable fault state.
_MERGE_MAX_COMMITS = 100_000
_MERGE_MAX_EDGES = 1_000_000
_MERGE_GRAPH_ERRORS = frozenset({
    "not_found", "invalid_header", "invalid_bounds", "invalid_kind",
    "invalid_payload", "invalid_utf8", "unsupported_schema", "integrity_error",
})


_OPEN_REPOSITORIES = weakref.WeakSet()


def _physical_repository(path):
    try:
        stat = os.stat(os.path.join(os.fsdecode(path), "data.mdb"))
    except FileNotFoundError:
        return None
    return stat.st_dev, stat.st_ino


def _check_not_open(path):
    identity = _physical_repository(path)
    if identity is not None and any(repo._handle is not None and repo._physical_key == identity
                                    for repo in list(_OPEN_REPOSITORIES)):
        raise InvalidStateError("physical repository already has a live Repository")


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


def _merge_integrity(error):
    status, native_code, detail = error.args
    return IntegrityError(detail, status=status, native_code=native_code)


def _commit_graph(tx, roots):
    """Validate the complete union parent closure with bounded iterative DFS."""
    graph, colors, edges = {}, {}, 0
    try:
        for root in roots:
            pending = [(root, False)]
            while pending:
                identifier, leaving = pending.pop()
                if leaving:
                    colors[identifier] = 2
                    continue
                color = colors.get(identifier, 0)
                if color == 2:
                    continue
                if color == 1:
                    raise IntegrityError("cycle in merge commit graph")
                if len(graph) >= _MERGE_MAX_COMMITS:
                    raise IntegrityError("merge commit graph exceeds commit limit")
                view, _, count = core.object_decode(
                    core.txn_get_object(tx, core.REC_COMMIT, identifier))
                if core.object_view_info(view)[0] != core.REC_COMMIT:
                    raise IntegrityError("merge graph contains a non-commit record")
                if count > _MERGE_MAX_EDGES - edges:
                    raise IntegrityError("merge commit graph exceeds parent-edge limit")
                parents = tuple(core.object_view_parent(view, i) for i in range(count))
                edges += count
                graph[identifier] = parents
                colors[identifier] = 1
                pending.append((identifier, True))
                pending.extend((parent, False) for parent in reversed(parents))
    except core.Error as error:
        if error.args[0] in _MERGE_GRAPH_ERRORS:
            raise _merge_integrity(error) from error
        raise
    return graph


def _ancestor_ids(graph, root):
    seen, pending = {root}, [root]
    while pending:
        for parent in graph[pending.pop()]:
            if parent not in seen:
                seen.add(parent)
                pending.append(parent)
    return seen


def _lowest_common_ancestors(graph, ours, theirs):
    common = _ancestor_ids(graph, ours) & _ancestor_ids(graph, theirs)
    # Common ancestors are downward-closed: every intermediate parent on a
    # path between two common ancestors is common too. Thus removing direct
    # parents of common vertices removes exactly all non-lowest candidates.
    # This is linear in the bounded graph, not a distance heuristic or one
    # reachability traversal per candidate.
    return common - {parent for identifier in common for parent in graph[identifier]}


def _merge_trees(bases, ours, theirs, *, strict):
    if strict and len(bases) != 1:
        raise MergeConflictError("merge requires exactly one lowest common ancestor")
    if not bases:
        return {**theirs, **ours}
    names = ours.keys() | theirs.keys()
    for base in bases:
        names.update(base)
    merged = {}
    for name in sorted(names):
        left, right = ours.get(name), theirs.get(name)
        if strict:
            before = bases[0].get(name)
            if left == right or right == before:
                selected = left
            elif left == before:
                selected = right
            else:
                raise MergeConflictError(f"conflicting edits to DAG {name!r}")
        else:
            selected = right if all(base.get(name) == left for base in bases) else left
        if selected is not None:
            merged[name] = selected
    return merged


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
        _check_not_open(path)
        try:
            self._handle = core.repo_open(path, create, map_size)
            self._path = os.path.realpath(os.path.abspath(os.fsdecode(path)))
            self._physical_key = _physical_repository(self._path)
            _OPEN_REPOSITORIES.add(self)
            self.refs = Refs(self)
            from ._porcelain_remotes import Remotes
            self.remotes = Remotes(self)
            if new and default_branch is not None:
                with self._transaction(write=True) as tx:
                    stats = core.txn_stats(tx)
                    if stats["entries"] == 1 and stats["schema"] == 1:
                        tree = _put(tx, core.REC_TREE)
                        root = _put(tx, core.REC_COMMIT, tree)
                        core.txn_ref_create(tx, _name(default_branch), root)
            with self._transaction() as tx:
                self._map_size = core.txn_stats(tx)["map_size"]
        except core.Error as error:
            self.close()
            raise translate(error) from error
        except BaseException:
            self.close()
            raise

    def _ensure_open(self):
        if self._handle is None:
            raise InvalidStateError("repository is closed")

    def _ensure_identity(self):
        self._ensure_open()
        if _physical_repository(self._path) != self._physical_key:
            raise ConflictError("open repository path identity changed")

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
            _OPEN_REPOSITORIES.discard(self)

    def __enter__(self):
        self._ensure_open()
        return self

    def __exit__(self, *exc):
        self.close()


class Refs:
    """Separate local head/tag and offline typed tracking namespaces."""

    def __init__(self, repo):
        from ._porcelain_tracking import TrackingRemotes
        self.heads = Heads(repo)
        self.tags = Tags(repo)
        self.index = IndexRefs(repo)
        self.remotes = TrackingRemotes(repo)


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


class Tags(MutableMapping):
    """Create-only local tags returning immutable, explicitly named snapshots."""

    def __init__(self, repo):
        self._repo = repo

    def __getitem__(self, name):
        encoded = _name(name)
        with self._repo._transaction() as tx:
            tip = core.txn_tag_get(tx, encoded)
        return Commit._from_tag(self._repo, tip, name)

    def __setitem__(self, name, value):
        encoded = _name(name)
        commit = _same_commit(self._repo, value)
        with self._repo._transaction(write=True) as tx:
            core.txn_tag_create(tx, encoded, commit.id)

    def __delitem__(self, name):
        self.pop(name)

    def __iter__(self):
        with self._repo._transaction() as tx:
            names = [name.decode("ascii") for name, _ in core.txn_tag_list(tx)]
        return iter(names)

    def __len__(self):
        with self._repo._transaction() as tx:
            return len(core.txn_tag_list(tx))

    def pop(self, name, *default):
        if len(default) > 1:
            raise TypeError(f"pop expected at most 2 arguments, got {len(default) + 1}")
        encoded = _name(name)
        with self._repo._transaction(write=True) as tx:
            try:
                tip = core.txn_tag_get(tx, encoded)
            except core.Error as error:
                if error.args[0] == "not_found" and default:
                    return default[0]
                raise
            core.txn_tag_delete_expected(tx, encoded, tip)
        return Commit._from_tag(self._repo, tip, name)


class IndexRefs(Mapping):
    """Live local WIP snapshots: read/inspect or explicitly release, never assign."""

    def __init__(self, repo):
        self._repo = repo

    def __getitem__(self, name):
        encoded = _name(name)
        with self._repo._transaction() as tx:
            identifier = core.txn_index_get(tx, encoded)
        return Commit(self._repo, identifier)

    def __iter__(self):
        with self._repo._transaction() as tx:
            names = [name.decode("ascii") for name, _ in core.txn_index_list(tx)]
        return iter(names)

    def __len__(self):
        with self._repo._transaction() as tx:
            return len(core.txn_index_list(tx))

    def __delitem__(self, name):
        self.pop(name)

    def pop(self, name, *default):
        if len(default) > 1:
            raise TypeError(f"pop expected at most 2 arguments, got {len(default) + 1}")
        encoded = _name(name)
        with self._repo._transaction(write=True) as tx:
            try:
                identifier = core.txn_index_get(tx, encoded)
            except core.Error as error:
                if error.args[0] == "not_found" and default:
                    return default[0]
                raise
            core.txn_index_delete_expected(tx, encoded, identifier)
        return Commit(self._repo, identifier)


class Commit(Mapping):
    """An immutable snapshot, never an authoring target."""

    __slots__ = ("_repo", "_id", "_tag_name")

    def __init__(self, repo, id):
        if type(id) is not bytes or len(id) != 16:
            raise InvalidArgumentError("commit ID must be exactly 16 bytes")
        self._repo, self._id, self._tag_name = repo, id, None

    @classmethod
    def _from_tag(cls, repo, id, name):
        _name(name)
        snapshot = cls(repo, id)
        snapshot._tag_name = name
        return snapshot

    @property
    def id(self):
        return self._id

    @property
    def tag_name(self):
        """Observed local tag origin, not a live ref or part of commit identity."""
        return self._tag_name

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
    """A pinned local branch handle, advanced only by successful publication."""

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

    def _guard(self, tx, expected=None, *, graph=False):
        expected = self.id if expected is None else expected
        encoded = _name(self.name)
        try:
            actual = core.txn_ref_get(tx, encoded)
        except core.Error as error:
            if graph and error.args[0] in _MERGE_GRAPH_ERRORS:
                # Native get validates before returning the tip. Inspect raw
                # rows exceptionally, so even a move to a damaged commit is a
                # conflict rather than damage attributed to the pinned history.
                # An unreadable ref namespace still fails closed natively.
                if dict(core.txn_ref_list(tx)).get(encoded) != expected:
                    raise ConflictError("branch was deleted or moved") from error
                raise _merge_integrity(error) from error
            if error.args[0] == "not_found":
                raise ConflictError("branch was deleted or moved") from error
            raise
        if actual != expected:
            raise ConflictError("branch moved since this Head was observed")

    def dag(self, name):
        from ._porcelain_builder import DagBuilder
        return DagBuilder(self, name)

    def _publish_dag(self, name, base, writer):
        with self._repo._transaction(write=True) as tx:
            self._guard(tx, base.id)
            entries = base._tree(tx)
            entries[name] = writer(tx)
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), base.id)
            core.txn_ref_update(tx, _name(self.name), new_id)
        self._commit = Commit(self._repo, new_id)
        return self.commit

    def __delitem__(self, name):
        _name(name)
        base = self.commit
        with self._repo._transaction(write=True) as tx:
            self._guard(tx, base.id)
            entries = base._tree(tx)
            if name not in entries:
                raise NotFoundError(f"DAG {name!r} was not found")
            del entries[name]
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), base.id)
            core.txn_ref_update(tx, _name(self.name), new_id)
        self._commit = Commit(self._repo, new_id)

    def merge(self, other, *, ff_only=False, strict=False):
        """Merge a pinned snapshot with -X ours, or reject ambiguity when strict."""
        theirs = _same_commit(self._repo, other)
        if type(ff_only) is not bool:
            raise InvalidArgumentError("ff_only must be bool")
        if type(strict) is not bool:
            raise InvalidArgumentError("strict must be bool")
        ours = self.commit
        result = ours
        with self._repo._transaction(write=True) as tx:
            try:
                # Even equal/ancestor no-ops must reject stale/deleted heads.
                self._guard(tx, ours.id, graph=True)
                graph = _commit_graph(tx, (ours.id, theirs.id))
                if theirs.id in _ancestor_ids(graph, ours.id):
                    pass
                elif ours.id in _ancestor_ids(graph, theirs.id):
                    core.txn_ref_update(tx, _name(self.name), theirs.id)
                    # Adoption changes a head, not the origin of its snapshots.
                    result = Commit(self._repo, theirs.id)
                elif ff_only:
                    raise MergeConflictError("diverged history cannot fast-forward")
                else:
                    base_ids = _lowest_common_ancestors(graph, ours.id, theirs.id)
                    if strict and len(base_ids) != 1:
                        raise MergeConflictError("merge requires exactly one lowest common ancestor")
                    bases = [_tree(tx, identifier) for identifier in sorted(base_ids)]
                    entries = _merge_trees(bases, ours._tree(tx), theirs._tree(tx),
                                           strict=strict)
                    new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries),
                                  ours.id, theirs.id)
                    core.txn_ref_update(tx, _name(self.name), new_id)
                    result = Commit(self._repo, new_id)
            except core.Error as error:
                if error.args[0] in _MERGE_GRAPH_ERRORS:
                    raise _merge_integrity(error) from error
                raise
        # Publication (including transaction commit) must succeed first.
        self._commit = result
        return result

    def delete(self):
        with self._repo._transaction(write=True) as tx:
            self._guard(tx)
            core.txn_ref_delete_expected(tx, _name(self.name), self.id)


def _same_commit(repo, value):
    if isinstance(value, Head):
        value = value.commit
    if not isinstance(value, Commit) or value._repo is not repo:
        raise InvalidArgumentError("expected a Head or Commit from this Repository")
    return value


def open(path, *, create=False, default_branch="main", map_size=0):
    """Open a local repository, optionally initializing its default branch."""
    return Repository(path, create=create, default_branch=default_branch, map_size=map_size)

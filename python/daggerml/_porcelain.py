"""Local branch and tag porcelain over the native repository API."""

from collections.abc import Mapping, MutableMapping
from contextlib import contextmanager
import os
import weakref

from . import core, _merge
from ._porcelain_errors import (
    ConflictError, InvalidArgumentError, InvalidStateError, NotFoundError, translate,
)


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
    if type(value) is not str:
        raise InvalidArgumentError("names must be 1–128 ASCII letters, digits, '.', '_' or '-', starting with a letter or digit")
    try:
        encoded = value.encode("ascii")
        core.name_validate(encoded)
    except (UnicodeError, core.Error) as error:
        raise InvalidArgumentError("names must be 1–128 ASCII letters, digits, '.', '_' or '-', starting with a letter or digit") from error
    return encoded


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

    def __init__(self, path, *, create=False, default_branch="main", map_size=0, read_only=False):
        if type(create) is not bool or type(read_only) is not bool:
            raise InvalidArgumentError("create and read_only must be bool")
        if read_only and create:
            raise InvalidStateError("read-only repositories cannot be created")
        self._read_only = read_only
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
            self._handle = (core.repo_open_readonly(path) if read_only else core.repo_open(path, create, map_size))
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

    @property
    def receipts(self):
        from ._push_receipts import Receipts
        self._ensure_open()
        return Receipts(self)

    @property
    def read_only(self):
        return self._read_only

    @property
    def staging(self):
        from ._porcelain_maintenance import Staging
        self._ensure_open()
        return Staging(self)

    def stats(self):
        from ._porcelain_maintenance import stats
        return stats(self)

    def check(self, *, include_unreachable=False):
        from ._porcelain_maintenance import check
        return check(self, include_unreachable=include_unreachable)

    def gc(self):
        from ._porcelain_maintenance import gc
        return gc(self)

    def compact(self, destination):
        from ._porcelain_maintenance import compact
        return compact(self, destination)

    def log(self, start, *, all_parents=False, limit=None):
        from ._porcelain_maintenance import log
        return log(self, start, all_parents=all_parents, limit=limit)

    def _ensure_writable(self):
        self._ensure_identity()
        if self._read_only:
            raise InvalidStateError("repository is read-only")

    def _ensure_open(self):
        if self._handle is None:
            raise InvalidStateError("repository is closed")

    def _ensure_identity(self):
        self._ensure_open()
        if _physical_repository(self._path) != self._physical_key:
            raise ConflictError("open repository path identity changed")

    @contextmanager
    def _transaction(self, write=False):
        self._ensure_writable() if write else self._ensure_open()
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

    def history(self, *, all_parents=False, limit=None):
        return self._repo.log(self, all_parents=all_parents, limit=limit)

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

    def _guard(self, tx, expected=None):
        expected = self.id if expected is None else expected
        try:
            core.txn_ref_check_expected(tx, core.REF_HEAD, None, _name(self.name), expected)
        except core.Error as error:
            if error.args[0] == "invalid_state":
                raise ConflictError("branch was deleted or moved", native_code=error.args[1]) from error
            raise

    def dag(self, name):
        from ._porcelain_builder import DagBuilder
        self._repo._ensure_writable()
        return DagBuilder(self, name)

    def _publish_dag(self, name, base, writer):
        with self._repo._transaction(write=True) as tx:
            self._guard(tx, base.id)
            entries = base._tree(tx)
            entries[name] = writer(tx)
            new_id = _put(tx, core.REC_COMMIT, _write_tree(tx, entries), base.id)
            core.txn_ref_update_expected(tx, core.REF_HEAD, _name(self.name), new_id, base.id)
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
            core.txn_ref_update_expected(tx, core.REF_HEAD, _name(self.name), new_id, base.id)
        self._commit = Commit(self._repo, new_id)

    def merge(self, other, *, ff_only=False, strict=False):
        """Merge a pinned snapshot with -X ours, or reject ambiguity when strict."""
        theirs = _same_commit(self._repo, other)
        if type(ff_only) is not bool:
            raise InvalidArgumentError("ff_only must be bool")
        if type(strict) is not bool:
            raise InvalidArgumentError("strict must be bool")
        ours = self.commit
        with self._repo._transaction(write=True) as tx:
            result = _merge.merge(tx, _name(self.name), ours.id, theirs.id,
                                  ff_only=ff_only, strict=strict)
        # Publication (including transaction commit) must succeed first. Adoption
        # changes a head, not tag origin; no-ops retain the current wrapper.
        self._commit = ours if result.new == ours.id else Commit(self._repo, result.new)
        return self.commit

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


def open(path, *, create=False, default_branch="main", map_size=0, read_only=False):
    """Open a local repository; read-only opens never extend data.mdb."""
    return Repository(path, create=create, default_branch=default_branch, map_size=map_size,
                      read_only=read_only)

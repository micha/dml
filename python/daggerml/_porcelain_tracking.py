"""Offline typed tracking inspection and explicit guarded release, never sync."""

from collections.abc import Mapping

from . import core
from ._porcelain import Commit, _name, _same_commit
from ._porcelain_errors import NotFoundError


class TrackingRemotes:
    """Namespace handles; enumeration observes local tracking labels only."""

    def __init__(self, repo):
        self._repo = repo

    def __getitem__(self, remote):
        _name(remote)
        self._repo._ensure_open()
        return TrackingRemote(self._repo, remote)

    def __iter__(self):
        with self._repo._transaction() as tx:
            rows = core.txn_tracking_ref_list(tx) + core.txn_tracking_tag_list(tx)
            names = sorted({remote.decode("ascii") for remote, _, _ in rows})
        return iter(names)

    def __len__(self):
        return len(list(iter(self)))

    def __contains__(self, remote):
        _name(remote)
        return remote in iter(self)


class TrackingRemote:
    def __init__(self, repo, remote):
        self.heads = TrackingRefs(repo, remote, tag=False)
        self.tags = TrackingRefs(repo, remote, tag=True)


class TrackingRefs(Mapping):
    """Pinned Commit reads, no assignment; deletion never changes local refs."""

    def __init__(self, repo, remote, *, tag):
        self._repo, self._remote = repo, _name(remote)
        self._kind = core.REF_TAG if tag else core.REF_HEAD
        self._get = core.txn_tracking_tag_get if tag else core.txn_tracking_ref_get
        self._list = core.txn_tracking_tag_list if tag else core.txn_tracking_ref_list
        self._delete = (core.txn_tracking_tag_delete_expected if tag else
                        core.txn_tracking_ref_delete_expected)

    def __getitem__(self, name):
        encoded = _name(name)
        with self._repo._transaction() as tx:
            tip = self._get(tx, self._remote, encoded)
        # Tracking tag identity is not a local tag origin.
        return Commit(self._repo, tip)

    def __iter__(self):
        with self._repo._transaction() as tx:
            names = [name.decode("ascii") for _, name, _ in self._list(tx, self._remote)]
        return iter(names)

    def __len__(self):
        with self._repo._transaction() as tx:
            return len(self._list(tx, self._remote))

    def __delitem__(self, name):
        self.pop(name)

    def pop(self, name, *default):
        if len(default) > 1:
            raise TypeError(f"pop expected at most 2 arguments, got {len(default) + 1}")
        encoded = _name(name)
        with self._repo._transaction(write=True) as tx:
            tip = core.txn_ref_read_raw(tx, self._kind, self._remote, encoded)
            if tip is None:
                if default:
                    return default[0]
                raise NotFoundError(f"tracking ref {name!r} was not found")
            self._delete(tx, self._remote, encoded, tip)
        return Commit(self._repo, tip)

    def delete_expected(self, name, snapshot):
        """Release only the exact pinned same-Repository ID, without refreshing."""
        encoded = _name(name)
        expected = _same_commit(self._repo, snapshot)
        with self._repo._transaction(write=True) as tx:
            self._delete(tx, self._remote, encoded, expected.id)

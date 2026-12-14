"""Copied, immutable maintenance reports over existing native and remote APIs."""

from contextlib import contextmanager
from dataclasses import dataclass
import os

from . import core
from ._porcelain_errors import InvalidArgumentError, StorageError, UnsupportedProfileError, translate
from ._remote_admin import DAMAGE


@dataclass(frozen=True)
class RepoStats:
    map_size: int
    page_size: int
    depth: int
    branch_pages: int
    leaf_pages: int
    overflow_pages: int
    entries: int
    snapshot_txn_id: int
    last_page_number: int
    last_txn_id: int
    max_readers: int
    num_readers: int
    schema: int
    datums: int
    nodes: int
    dags: int
    trees: int
    commits: int
    heads: int
    tags: int
    index: int
    tracking: int
    named_remotes: int
    push_receipts: int
    unknown_malformed: int


@dataclass(frozen=True)
class IntegrityReport:
    refs: int
    broken_refs: int
    invalid_entries: int
    invalid_objects: int
    reachable_objects: int
    broken_reachable_edges: int
    broken_unreachable_edges: int
    intact_unreachable_objects: int
    broken_unreachable_objects: int
    unreachable: tuple | None = None

    @property
    def clean(self):
        return not any(getattr(self, name) for name in DAMAGE)


@dataclass(frozen=True)
class ReceiptUpdate:
    kind: str
    name: str
    op: str
    expected: str | None
    target: str | None


@dataclass(frozen=True)
class ReceiptInfo:
    profile: str
    operation_id: str
    created_at: int
    updates: tuple[ReceiptUpdate, ...]
    updates_sha256: str
    roots: tuple[str, ...]
    stream_sha256: str | None
    token: str

    @classmethod
    def _from_dict(cls, value):
        return cls(**{**value, "updates": tuple(ReceiptUpdate(**row) for row in value["updates"]),
                      "roots": tuple(value["roots"])})


@dataclass(frozen=True)
class ObjectCounts:
    count: int = 0
    bytes: int = 0


@dataclass(frozen=True)
class StagingTemporary:
    files: int
    directories: int
    bytes: int
    paths: tuple


@dataclass(frozen=True)
class StagingIssue:
    path: str
    reason: str


@dataclass(frozen=True)
class StagingReport:
    profile: str
    path: str
    present: bool
    pieces: ObjectCounts
    manifests: ObjectCounts
    temporary: StagingTemporary
    issues: tuple
    cleanup_allowed: bool
    token: str | None

    @classmethod
    def _from_dict(cls, value):
        value = dict(value)
        for name in ("pieces", "manifests"):
            value[name] = ObjectCounts(**value[name])
        value["temporary"] = StagingTemporary(**{**value["temporary"],
                                                "paths": tuple(value["temporary"]["paths"])})
        value["issues"] = tuple(StagingIssue(**issue) for issue in value["issues"])
        return cls(**value)


@dataclass(frozen=True)
class StagingCleanup:
    path: str
    removed_files: int
    removed_directories: int
    removed_bytes: int


@dataclass(frozen=True)
class GcReport:
    """Native integrity/stats or CAS inventory; collection fills removal counts."""

    backend: str
    clean: bool | None = None
    report: IntegrityReport | None = None
    stats: RepoStats | None = None
    profile: str | None = None
    metadata_etag: str | None = None
    target: dict | None = None
    deep: bool | None = None
    heads: int | None = None
    tags: int | None = None
    receipts: int | None = None
    live: ObjectCounts | None = None
    unreachable: ObjectCounts | None = None
    foreign_count: int | None = None
    foreign_keys: tuple = ()
    foreign_keys_truncated: bool = False
    collectible: bool | None = None
    token: str | None = None
    removed: int | None = None
    removed_bytes: int | None = None

    @classmethod
    def _from_dict(cls, value, *, cas):
        value = dict(value)
        if cas:
            for name in ("live", "unreachable"):
                if name in value:
                    value[name] = ObjectCounts(**value[name])
            if "foreign_keys" in value:
                value["foreign_keys"] = tuple(value["foreign_keys"])
        elif "report" in value:
            value["report"] = IntegrityReport(**value["report"])
            value["stats"] = RepoStats(**value["stats"])
        return cls(backend="cas" if cas else "native", **value)


def stats(repo):
    with repo._transaction() as tx:
        return RepoStats(**core.txn_stats(tx))


def check(repo, *, include_unreachable=False):
    if type(include_unreachable) is not bool:
        raise InvalidArgumentError("include_unreachable must be bool")
    with repo._transaction() as tx:
        if include_unreachable:
            report, unreachable = core.txn_check_integrity(tx, True)
            return IntegrityReport(**report, unreachable=tuple(sorted(unreachable)))
        return IntegrityReport(**core.txn_check_integrity(tx))


def gc(repo):
    repo._ensure_writable()
    with repo._transaction(write=True) as tx:
        return core.txn_collect_garbage(tx)


def compact(repo, destination):
    repo._ensure_identity()
    try:
        destination = os.fspath(destination)
        from ._porcelain import _check_not_open
        _check_not_open(destination)
        return core.repo_compact(repo._handle, destination)
    except core.Error as error:
        raise translate(error) from error
    except (TypeError, ValueError):
        raise InvalidArgumentError("compact destination must be a filesystem path") from None
    except OSError:
        raise StorageError("compact destination is inaccessible") from None


@contextmanager
def _history_cursor(tx, root, all_parents, limit):
    """Checked native cleanup without replacing a primary host/native failure."""
    cursor = core.history_open(tx, root, all_parents, limit)
    try:
        yield cursor
    except BaseException as primary:
        try:
            core.history_close(cursor)
        except BaseException as cleanup:
            try:
                primary.cleanup_native_code = getattr(cleanup, "cleanup_native_code", 0)
                primary.cleanup_detail = getattr(cleanup, "cleanup_detail", type(cleanup).__name__)
            except BaseException:
                # Reporting failure (including OOM or a hostile exception setter)
                # must not replace the original operation failure.
                pass
        raise
    else:
        core.history_close(cursor)


def log(repo, start, *, all_parents=False, limit=None):
    """Copy native history IDs, without pinning or validating past the limit."""
    from ._porcelain import Commit, _same_commit
    repo._ensure_open()
    if type(all_parents) is not bool or (limit is not None and (type(limit) is not int or not 0 <= limit <= (1 << 64) - 1)):
        raise InvalidArgumentError("history requires bool all_parents and nonnegative integer limit")
    root = Commit(repo, start) if type(start) is bytes else _same_commit(repo, start)
    result = []
    with repo._transaction() as tx:
        with _history_cursor(tx, root.id, all_parents, limit) as cursor:
            while True:
                state, row = core.history_next(cursor)
                if state != "row":
                    break
                result.append(Commit(repo, row["id"]))
    return tuple(result)


@contextmanager
def _endpoint(remote, *, write=False):
    from ._porcelain_sync import _configuration, _errors, _self_target, _target
    from ._incremental_sync import endpoint, check_capabilities
    with _errors():
        repo = remote._repo
        if write:
            repo._ensure_writable()
        _, options = _configuration(remote, {})
        if options.pack_cache is not None or options.piece_budget is not None:
            raise InvalidArgumentError("maintenance rejects pack_cache and piece_budget")
        target = _target(remote)
        _self_target(repo, target)
        with repo._transaction() as tx:
            remote._check_current(tx)
        with endpoint(target, options) as receiver:
            check_capabilities(receiver.capabilities())
            yield receiver


def remote_gc_inspect(remote, *, deep=False):
    from ._object_store import ObjectStoreEndpoint
    if type(deep) is not bool:
        raise InvalidArgumentError("deep must be bool")
    with _endpoint(remote) as receiver:
        cas = isinstance(receiver, ObjectStoreEndpoint)
        if deep and not cas:
            raise InvalidArgumentError("deep requires a packed CAS endpoint")
        return GcReport._from_dict(receiver.gc_inspect(deep=deep) if cas else receiver.gc_inspect(), cas=cas)


def remote_gc(remote, *, expected=None, quiescent=False, deep=False):
    from ._object_store import ObjectStoreEndpoint
    remote._repo._ensure_writable()
    if type(quiescent) is not bool or type(deep) is not bool:
        raise InvalidArgumentError("quiescent and deep must be bool")
    receiver = None
    try:
        with _endpoint(remote, write=True) as receiver:
            cas = isinstance(receiver, ObjectStoreEndpoint)
            if cas:
                result = receiver.gc_collect(expected, quiescent, deep=deep)
            else:
                if expected is not None or quiescent or deep:
                    raise InvalidArgumentError("native GC does not accept CAS token/quiescence guards")
                result = receiver.gc_collect()
            return GcReport._from_dict(result, cas=cas)
    except BaseException as error:
        # Endpoint closure/porcelain translation may replace the inner error.
        # Preserve copied native counts without retaining a plan or claiming the
        # uncertain final deletion. The shared session owns final classification.
        report = getattr(receiver, "_gc_report", None)
        if report is not None:
            try:
                error.gc_report = dict(report)
                if getattr(error, "status", None) == "outcome_unknown":
                    error.gc_report["unknown"] = True
            except BaseException:
                pass  # Evidence allocation must not replace the primary failure.
        raise


class Staging:
    """Exact-inspection-token administration, never implicit cleanup."""

    def __init__(self, repo, remote=None):
        self._repo, self._remote = repo, remote

    def _call(self, *, cleanup=False, expected=None, quiescent=False):
        from . import _staging_admin
        from ._object_store import ObjectStoreEndpoint
        from ._porcelain_sync import _errors
        with _errors():
            self._repo._ensure_identity()
            if cleanup:
                self._repo._ensure_writable()
            if self._remote is None:
                value = (_staging_admin.cleanup(self._repo._path, expected, quiescent) if cleanup else
                         _staging_admin.inspect(self._repo._path))
            else:
                with _endpoint(self._remote, write=cleanup) as receiver:
                    if isinstance(receiver, ObjectStoreEndpoint):
                        raise UnsupportedProfileError("CAS stores do not support native staging administration")
                    value = receiver.staging_cleanup(expected, quiescent) if cleanup else receiver.staging_inspect()
            return StagingCleanup(**value) if cleanup else StagingReport._from_dict(value)

    def inspect(self):
        return self._call()

    def cleanup(self, *, expected, quiescent=True):
        from ._sync_files import checked_digest
        from ._porcelain_sync import _errors
        with _errors():
            self._repo._ensure_writable()
            checked_digest(expected)
            if type(quiescent) is not bool or not quiescent:
                raise InvalidArgumentError("staging cleanup requires quiescent=True")
            return self._call(cleanup=True, expected=expected, quiescent=quiescent)

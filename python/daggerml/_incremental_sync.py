"""Typed missing-record sync over filesystem, restricted SSH or executable adapters."""

from contextlib import contextmanager
from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core
from ._sync_files import (COUNT_MAX, TOTAL_MAX, PIECE_MAX, MANIFEST_MAX, MAP_SIZE,
                         Files, SyncError, checked_digest, checked_id,
                         checked_name, encoded, file_hash, repository, require)
from ._incremental_files import PROFILE, CanonicalManifest, capture, materialize
from . import _operation as operation

COMMAND = PROFILE


def validate_intent(intent):
    return operation.intent(intent)


def validate_target(target):
    require(isinstance(target, dict) and isinstance(target.get("backend"), str), "target", "invalid_argument")
    from .remotes import canonical_target
    backend = target["backend"]
    try:
        canonical_target(backend.encode("ascii"), {key: value for key, value in target.items() if key != "backend"})
    except UnicodeError as error:
        raise SyncError("invalid_argument", "backend") from error
    return target


def validate_ref_target(target, ref_kind="head"):
    validate_target(target)
    require(ref_kind in ("head", "tag"), "ref kind", "invalid_argument")
    return target


def prepare_capabilities(target, args, ref_kind, force=False):
    """Negotiate payload mode before prepare; never reserve a metadata guard.

    Callers validate local operands first. Execution independently revalidates
    capabilities. Read-only negotiation does not consult or create pack caches.
    """
    validate_ref_target(target, ref_kind)
    if force or target["backend"] not in ("filesystem", "ssh"):
        with endpoint(target, args) as remote:
            check_capabilities(remote.capabilities(), ref_kind)
            if hasattr(remote, "store"):
                require("get_range" in remote._driver_capabilities().get("features", ()),
                        "packed CAS range capability", "unsupported_profile")
            if force:
                require("force_push" in getattr(remote, "features", ()), "force push capability", "unsupported_profile")
            return hasattr(remote, "store")
    return False


BASE_FEATURES = ("has_batch", "list_heads", "push_receipts", "atomic_batch")
LOCAL_FEATURES = (*BASE_FEATURES, "force_push", "receipt_expiry", "reachable_recovery",
                  "head_delete", "tag_delete", "native_gc", "staging_admin")


def capabilities(identity, *, typed_refs=True, features=None):
    require(typed_refs is True, "current typed protocol", "unsupported_profile")
    return {"profile": PROFILE, "inventory_scope": "typed-sha256", "identity": identity,
            "piece_max": PIECE_MAX, "manifest_max": MANIFEST_MAX, "count_max": COUNT_MAX,
            "total_max": TOTAL_MAX, "ref_kinds": ["head", "tag"], "batch_max": 256,
            "features": list(LOCAL_FEATURES if features is None else features)}


def check_capabilities(caps, ref_kind="head"):
    require(ref_kind in ("head", "tag"), "ref kind", "invalid_argument")
    try:
        core.endpoint_validate_capabilities("ssh", encoded(caps))
    except core.Error as error:
        raise SyncError("unsupported_profile", "current capabilities") from error
    return caps


def receiver_identity(path):
    return operation.path_identity(path, repository=True)


class LocalEndpoint:
    features = LOCAL_FEATURES

    def __init__(self, path, map_size=MAP_SIZE, *, repo_handle=None, receipt_ttl_seconds=0):
        self.path = Path(path).resolve(strict=True)
        self.map_size = map_size
        self.repo_handle = repo_handle
        from ._push_receipts import epoch
        self.receipt_ttl_seconds = epoch(receipt_ttl_seconds)
        self.files = Files(self.path / ".dml-incremental-sync-v1")
        self.scope = None

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def scoped_files(self, kind):
        require(kind in ("pieces", "manifests"), "file kind", "invalid_argument")
        return self.files

    def capabilities(self):
        with repository(self.path, self.map_size, repo_handle=self.repo_handle):
            pass
        return capabilities(receiver_identity(self.path), features=self.features)

    batch_max = 256

    def has(self, kind, digest, size=None):
        return self.scoped_files(kind).has(kind, digest, size)

    def has_batch(self, kind, items):
        require(0 < len(items) <= self.batch_max, "inventory batch", "invalid_bounds")
        return [self.has(kind, digest, size) for digest, size in items]

    def put(self, kind, digest, size, stream):
        self.scoped_files(kind).put(kind, digest, size, stream)

    def get(self, kind, digest, stream, size=None):
        return self.scoped_files(kind).get(kind, digest, stream, size)

    def select(self, ref, root):
        return self._select(ref, root, "head")

    def select_tag(self, ref, root):
        return self._select(ref, root, "tag")

    def _select(self, ref, root, ref_kind):
        checked_name(ref)
        manifest = capture(self.path, checked_id(root), self.files, self.map_size, ref, ref_kind,
                           repo_handle=self.repo_handle)
        self.set_scope(manifest.stream_hash)
        return {"manifest_sha256": manifest.digest, "root": manifest.root,
                "stream_sha256": manifest.stream_hash}

    def preflight(self, intent):
        # External staging cannot repair native published rows; final native
        # publication validates that old closure before any object insertion.
        validate_intent(intent)

    def inventory(self, digest):
        manifest = CanonicalManifest(self.files.path("manifests", digest), digest)
        materialize(self.path, self.files, manifest, self.map_size, repo_handle=self.repo_handle)

    def select_batch(self, updates):
        from ._atomic_sync import local_select
        return local_select(self, updates)

    def preflight_batch(self, intent):
        validate_intent(intent)

    def lookup_batch(self, intent):
        from ._atomic_sync import local_lookup
        return local_lookup(self, intent)

    def publish_batch(self, intent):
        from ._atomic_sync import local_publish
        return local_publish(self, intent)

    def recover_fetch(self, intent):
        """Trusted filesystem recovery may read an exact retained native root.

        The wire uses recover_select instead: saved caller state is not authority
        to read an unreachable root. Neither path adopts a moving current ref.
        """
        intent = validate_intent(intent)
        require(intent["action"] == "fetch", "recovery action", "invalid_argument")
        from ._atomic_sync import capture_batch
        return capture_batch(self.path, intent["updates"], self.files, self.map_size,
                             repo_handle=self.repo_handle)

    def recover_select(self, ref_kind, ref, root, stream_sha256, manifest_sha256, updates=None):
        """Rebuild only roots authorized by live heads/tags in the export snapshot."""
        checked_digest(stream_sha256)
        checked_digest(manifest_sha256)
        self._check_maintenance_handle()
        if updates is not None:
            from ._atomic_sync import capture_batch, validate_updates
            require(ref_kind is None and ref is None and root is None, "batch recovery fields", "invalid_argument")
            validate_updates(updates, tracking=True)
            result = capture_batch(self.path, updates, self.files, self.map_size,
                                   repo_handle=self.repo_handle, reachable_only=True)
        else:
            require(ref_kind in ("head", "tag"), "recovery ref kind", "invalid_argument")
            checked_name(ref)
            manifest = capture(self.path, checked_id(root), self.files, self.map_size,
                               ref_kind=ref_kind, repo_handle=self.repo_handle, reachable_only=True)
            result = {"root": manifest.root, "manifest_sha256": manifest.digest,
                      "stream_sha256": manifest.stream_hash}
        require(result["stream_sha256"] == stream_sha256 and result["manifest_sha256"] == manifest_sha256,
                "changed recovery selection", "invalid_state")
        self.set_scope(result["stream_sha256"])
        return result

    def _check_maintenance_handle(self):
        if self.repo_handle is None:
            from ._porcelain import _check_not_open
            from ._porcelain_errors import InvalidStateError
            try:
                _check_not_open(self.path)
            except InvalidStateError as error:
                raise SyncError("invalid_state", "physical repository is already open") from error

    @contextmanager
    def _maintenance_repository(self, *, read_only=False):
        self._check_maintenance_handle()
        if read_only and self.repo_handle is None:
            handle = core.repo_open_readonly(self.path)
            try:
                yield handle
            finally:
                core.repo_close(handle)
        else:
            with repository(self.path, self.map_size, repo_handle=self.repo_handle) as handle:
                yield handle

    def gc_inspect(self):
        with self._maintenance_repository(read_only=True) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                report, stats = core.txn_check_integrity(txn), core.txn_stats(txn)
                damage = ("broken_refs", "invalid_entries", "invalid_objects", "broken_reachable_edges",
                          "broken_unreachable_edges", "broken_unreachable_objects")
                return {"report": report, "stats": stats, "clean": not any(report[key] for key in damage)}
            finally:
                core.txn_abort(txn)

    def gc_collect(self):
        # The core rechecks integrity and roots inside this serialized writer;
        # an earlier read-only inspection is never a deletion plan.
        with self._maintenance_repository() as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                removed = core.txn_collect_garbage(txn)
                core.txn_commit(txn)
                return {"removed": removed}
            finally:
                core.txn_abort(txn)

    def staging_inspect(self):
        from ._staging_admin import inspect
        self._check_maintenance_handle()
        return inspect(self.path)

    def staging_cleanup(self, expected, quiescent=True):
        from ._staging_admin import cleanup
        self._check_maintenance_handle()
        checked_digest(expected)
        require(type(quiescent) is bool and quiescent, "staging requires quiescence", "invalid_argument")
        return cleanup(self.path, expected, quiescent)

    def tip(self, ref):
        return self._tip(ref, core.txn_ref_get)

    def tip_tag(self, ref):
        return self._tip(ref, core.txn_tag_get)

    def _tip(self, ref, getter):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return getter(txn, checked_name(ref).encode("ascii")).hex()
            finally:
                core.txn_abort(txn)

    def list_refs(self):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return {kind: {name.decode("ascii"): tip.hex() for name, tip in getter(txn)}
                        for kind, getter in (("heads", core.txn_ref_list), ("tags", core.txn_tag_list))}
            finally:
                core.txn_abort(txn)

    def list_heads(self):
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return {name.decode("ascii"): tip.hex() for name, tip in core.txn_ref_list(txn)}
            finally:
                core.txn_abort(txn)

    def delete_head(self, ref, expected):
        """Release only the exact raw head; graph/staging/receipts stay untouched."""
        name, identifier = checked_name(ref).encode("ascii"), checked_id(expected)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_ref_delete_expected(txn, name, identifier)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def delete_tag(self, ref, expected):
        """Release only the exact raw tag; other rows and staging stay untouched."""
        name, identifier = checked_name(ref).encode("ascii"), checked_id(expected)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_tag_delete_expected(txn, name, identifier)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def list_receipts(self):
        from ._push_receipts import listing
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                return listing((name.decode("ascii"), value)
                               for name, value in core.txn_push_receipt_list(txn))
            finally:
                core.txn_abort(txn)

    def inspect_receipt(self, operation_id):
        from ._push_receipts import inspection
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                value = core.txn_push_receipt_get(txn, checked_name(operation_id).encode("ascii"))
                return inspection(operation_id, value)
            finally:
                core.txn_abort(txn)

    def prune_receipt(self, operation_id, token):
        from ._push_receipts import token_bytes
        name, expected = checked_name(operation_id).encode("ascii"), token_bytes(token)
        with repository(self.path, self.map_size) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                core.txn_push_receipt_delete_expected(txn, name, expected)
                core.txn_commit(txn)
            finally:
                core.txn_abort(txn)

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        cutoff = epoch(cutoff)
        with repository(self.path, self.map_size, repo_handle=self.repo_handle) as repo:
            txn = core.txn_begin(repo, core.TXN_WRITE)
            try:
                removed = core.txn_push_receipt_prune_older_than(txn, cutoff)
                core.txn_commit(txn)
                return removed
            finally:
                core.txn_abort(txn)

    def lookup(self, intent):
        return operation.scalar_result(intent, self.lookup_batch(intent))

    def publish(self, intent):
        return operation.scalar_result(intent, self.publish_batch(intent))


def recover_remote_fetch(remote, intent):
    """Execute the native driver's exact reachable-only recovery action.

    The driver decides whether recovery is needed. M20 validates the wire reply
    against this request; the driver then opens the exact saved manifest itself.
    """
    intent = validate_intent(intent)
    require(intent["action"] == "fetch", "recovery action", "invalid_argument")
    require("reachable_recovery" in getattr(remote, "features", ()),
            "reachable recovery capability", "unsupported_profile")
    scalar = len(intent["updates"]) == 1
    row = intent["updates"][0]
    return remote.recover_select(row["kind"] if scalar else None,
                                 row["name"] if scalar else None, row["target"] if scalar else None,
                                 intent["stream_sha256"], intent["manifest_sha256"],
                                 updates=None if scalar else intent["updates"])


def save_state(state, intent):
    intent = validate_intent(intent)
    with operation.State(state, intent):
        if intent["stream_sha256"] is None:
            (Path(state) / "data").mkdir(exist_ok=True)


def load_state(state):
    with operation.State(state) as saved:
        return saved.intent


def bind_state(state, intent, caps, destination_identity=None, *, saved=None, check=False):
    check_capabilities(caps, "tag" if any(row["kind"] == "tag" for row in intent["updates"]) else "head")
    if saved is None:
        with operation.State(state) as opened:
            opened.check_intent(intent)
            opened.bind(caps["identity"], destination_identity, check=check)
    else:
        saved.check_intent(intent)
        saved.bind(caps["identity"], destination_identity, check=check)


@contextmanager
def endpoint(target, args, cache=None):
    validate_target(target)
    pack_cache = getattr(args, "pack_cache", None)
    require(pack_cache is None or target["backend"] not in ("filesystem", "ssh"),
            "pack cache requires CAS store", "invalid_argument")
    if target["backend"] == "filesystem":
        yield LocalEndpoint(target["repository"], args.map_size)
    elif target["backend"] == "ssh":
        from ._incremental_ssh import SSHEndpoint
        with SSHEndpoint(target["host"], args.ssh_config, args.timeout,
                         ssh_command=getattr(args, "ssh_command", ("ssh",))) as remote:
            yield remote
    else:
        from .remote_adapter import open_adapter
        runtime_options = getattr(args, "runtime_options", {})
        with open_adapter(target["backend"], {key: value for key, value in target.items() if key != "backend"},
                          runtime_options, args.timeout, args.map_size, cache, pack_cache) as remote:
            yield remote


def _manifest_from_remote(remote, digest, files):
    if not files.has("manifests", digest):
        files.directory.mkdir(parents=True, exist_ok=True)
        with TemporaryDirectory(prefix=".manifest-", dir=files.directory) as tmp:
            path = Path(tmp) / "manifest"
            with path.open("wb") as out:
                remote.get("manifests", digest, out)
            actual, size = file_hash(path, MANIFEST_MAX)
            require(actual == digest, "manifest digest")
            with path.open("rb") as source:
                files.put("manifests", digest, size, source)
    return CanonicalManifest(files.path("manifests", digest), digest)


def batches(rows, maximum=256):
    from itertools import islice
    require(type(maximum) is int and 0 < maximum <= 256, "batch maximum", "invalid_bounds")
    iterator = iter(rows)
    while group := list(islice(iterator, maximum)):
        yield group


def has_batch(remote, kind, items):
    method = getattr(remote, "has_batch", None)
    require(callable(method), "mandatory availability batch", "unsupported_profile")
    results = method(kind, items)
    require(isinstance(results, list) and len(results) == len(items)
            and all(type(value) is bool for value in results), "availability batch shape", "protocol_error")
    return results


def _copy_push(remote, files, manifest, budget=None):
    from ._sync_driver import transfer
    return transfer(remote, files, manifest, True, budget)


def resume(state, args, lookup=False, *, local_handle=None, expected_remote=None, batch_result=False, saved=None):
    from ._sync_driver import resume as drive
    if saved is None:
        with operation.State(state) as opened:
            return resume(state, args, lookup, local_handle=local_handle, expected_remote=expected_remote,
                          batch_result=batch_result, saved=opened)
    intent = saved.intent
    if lookup:
        result = drive(state, args, lookup=True, local_handle=local_handle, expected_remote=expected_remote,
                       batch_result=batch_result, saved=saved)
        saved.info  # Recheck attachment after clean endpoint closure.
        return result
    try:
        result = drive(state, args, local_handle=local_handle, expected_remote=expected_remote,
                       batch_result=batch_result, saved=saved)
    except BaseException as error:
        try:
            info = saved.info
            if info["classification"] != "outcome_unknown":
                saved.mark("paused" if getattr(error, "status", None) == "paused" or info["acknowledged"]
                           else "pre_mutation_failed")
        except BaseException as cleanup_error:
            error.cleanup_error = cleanup_error
        raise
    return result  # Native FINISH/INTEGRATED own ACK and completion.


if __name__ == "__main__":
    raise SystemExit("Private sync plumbing is not a command; use dml (or python -m daggerml).")

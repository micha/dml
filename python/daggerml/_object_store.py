"""Transport-only host callbacks for native packed CAS services."""

from contextlib import contextmanager
import hashlib
import json
import sys
import time

from daggerml import core
from ._sync_files import SyncError, checked_digest, checked_id, encoded, require
from ._incremental_files import native_manifest
from . import _operation as operation
from ._incremental_sync import capabilities, validate_target

METADATA_MAX = 1 << 20
PACK_MAX = 1 << 31


class ObjectStoreEndpoint:
    features = ("has_batch", "list_heads", "push_receipts", "atomic_batch",
                "force_push", "receipt_expiry", "head_delete", "tag_delete")
    per_root_fetch = True

    def __init__(self, store, target, map_size, cache=None, pack_cache=None):
        self.store = store
        self.target = validate_target(target)
        self.map_size = map_size
        self.pack_cache = pack_cache
        self._gc_report = None

    @staticmethod
    def _key(digest):
        return "packs/" + checked_digest(digest)

    @contextmanager
    def _native_snapshot(self, data, etag):
        require(data is None or isinstance(data, bytes), "metadata bytes", "invalid_bounds")
        require(etag is None or isinstance(etag, str), "metadata ETag")
        try:
            guard = None if etag is None else etag.encode("ascii")
            snapshot = core.cas_snapshot_open(data, guard, encoded(self.target))
        except UnicodeError as error:
            raise SyncError("integrity_error", "metadata ETag") from error
        except core.Error as error:
            status = error.cause if error.args[0] in ("core_error", "resource_error") and error.cause != "ok" else error.args[0]
            raise SyncError(status, "CAS metadata") from error
        try:
            yield snapshot
        except core.Error as error:
            status = error.cause if error.args[0] in ("core_error", "resource_error") and error.cause != "ok" else error.args[0]
            raise SyncError(status, "CAS validation") from error
        finally:
            core.cas_snapshot_close(snapshot)

    def _snapshot(self):
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            info = core.cas_snapshot_info(snapshot)
        return (None if info["etag"] is None else info["etag"].decode("ascii"),
                json.loads(info["metadata"]))

    def capabilities(self):
        # Capability negotiation is local/handshake-only. Metadata belongs to
        # execution actions, never prepare (including zero-HTTP S3 prepare).
        return capabilities(self.store.identity, features=self.features)

    def _driver_capabilities(self):
        session = getattr(self.store, "session", None)
        if session is not None:
            return session.caps
        return {"protocol": "dml-remote-adapter-v1", "mode": "cas-store",
                "identity": self.store.identity, "checksum": "sha256",
                "limits": {"object_max": PACK_MAX, "metadata_max": METADATA_MAX,
                           "batch_max": 256}, "features": ["head_batch", "get_range"]}

    def _driver_snapshot(self):
        return self.store.get_metadata()

    @property
    def batch_max(self):
        return min(getattr(self.store, "batch_max", 256), 256)

    @staticmethod
    def _head(value, digest, size):
        if value is None:
            return False
        require(isinstance(value, dict) and value.keys() == {"size", "sha256"}
                and type(value["size"]) is int and 0 < value["size"] <= PACK_MAX
                and value["size"] == size and value["sha256"] == digest,
                "immutable pack checksum", "integrity_error")
        return True

    def available(self, packs):
        require(0 < len(packs) <= self.batch_max, "HEAD batch bound", "invalid_bounds")
        method = getattr(self.store, "head_batch", None)
        require(callable(method), "CAS HEAD batching", "unsupported_profile")
        results = method([self._key(pack["sha256"]) for pack in packs])
        require(type(results) is list and len(results) == len(packs), "HEAD batch shape", "protocol_error")
        return tuple(self._head(value, pack["sha256"], pack["size"]) for value, pack in zip(results, packs))

    def fetch(self, digest, size, ranged, start, end, destination):
        require(type(size) is int and 0 < size <= PACK_MAX, "GET pack size", "invalid_bounds")
        require(type(ranged) is bool, "GET range flag", "invalid_argument")
        # Native code verifies the descriptor-bound whole or index digest and
        # DMLK structure. This bridge checks only the transport's own checksum.
        actual = hashlib.sha256()
        with open(destination, "xb") as output:
            class Sink:
                def write(self, data):
                    actual.update(data)
                    return output.write(data)
            try:
                result = self.store.get(self._key(digest), Sink(), end-start+1 if ranged else size,
                                        **({"range": (start, end)} if ranged else {}))
            except SyncError as error:
                # Project definite transport absence, not an application verdict.
                # Native catalog/body validation owns stored-damage classification.
                if error.status == "not_found": return False
                raise
        require(type(result) is dict and result.keys() == {"size", "sha256"}
                and result["size"] == (end-start+1 if ranged else size)
                and result["sha256"] == actual.hexdigest(), "GET transport checksum", "integrity_error")

    def put(self, pack, path):
        with open(path, "rb") as source:
            created = self.store.put_immutable(self._key(pack["sha256"]), pack["size"], pack["sha256"], source)
        require(type(created) is bool, "PUT created flag", "protocol_error")
        # created=true is the transport's checksum assertion. Native code asks
        # for exactly one HEAD on created=false, never a mandatory GET readback.
        return created

    def _driver_publish(self, metadata, etag):
        return self.store.cas_metadata(None if etag is None else etag.decode("ascii"), metadata)

    def repack(self):
        """Run native policy, then consume the session's final close evidence."""
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            plan = native_manifest(core.cas_repack_open, snapshot, self.pack_cache, None, self.map_size)
        session = getattr(self.store, "session", None)
        def finish_transport(exc_info=(None, None, None)):
            if session is not None:
                session.__exit__(*exc_info)
                return session.outcome.info()["failure"] == "ok"
            return True
        def attempt():
            callback = getattr(self, "_driver_attempt", None)
            if callback is not None:
                callback()
        try:
            try:
                native_manifest(core.cas_repack_apply, plan, self.fetch, self.available, attempt,
                                self.put, lambda guard, metadata: self._driver_publish(metadata, guard))
            except BaseException as error:
                clean = False
                try:
                    clean = finish_transport(sys.exc_info())
                except BaseException as cleanup_error:
                    # A failed close after CAS overrides a provisional conflict.
                    if getattr(cleanup_error, "status", None) == "outcome_unknown":
                        cleanup_error.cleanup_error = error
                        error = cleanup_error
                    else:
                        error.cleanup_error = cleanup_error
                try:
                    native_manifest(core.cas_repack_finish, plan, clean)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                raise error
            try:
                clean = finish_transport()
            except BaseException as error:
                try:
                    native_manifest(core.cas_repack_finish, plan, False)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                raise
            native_manifest(core.cas_repack_finish, plan, clean)
            return core.cas_repack_info(plan)
        finally:
            core.cas_repack_close(plan)

    @contextmanager
    def _gc_plan(self, deep):
        require(type(deep) is bool, "GC depth", "invalid_argument")
        require(getattr(self.store, "gc_supported", False), "CAS GC capability", "unsupported_profile")
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            plan = native_manifest(core.cas_gc_open, snapshot, deep, None, self.map_size)
        try:
            yield plan
        finally:
            core.cas_gc_close(plan)

    def _gc_io(self):
        def listing(continuation, limit):
            return encoded(self.store.list_page(continuation, limit), 1 << 20)
        def metadata():
            etag, data = self.store.get_metadata()
            return data, None if etag is None else etag.encode("ascii")
        return listing, self.fetch, self.available, metadata

    def gc_inspect(self, *, deep=False):
        with self._gc_plan(deep) as plan:
            return json.loads(native_manifest(core.cas_gc_inspect, plan, *self._gc_io()))

    def gc_collect(self, expected, quiescent, *, deep=False):
        self._gc_report = None
        checked_digest(expected)
        native_manifest(core.cas_gc_validate, expected.encode("ascii"), quiescent)
        with self._gc_plan(deep) as plan:
            def attempt():
                callback = getattr(self, "_driver_attempt", None)
                if callback is not None:
                    callback()
            try:
                result = native_manifest(core.cas_gc_collect, plan, expected.encode("ascii"),
                    quiescent, int(time.time()), *self._gc_io(), attempt,
                    lambda etag, metadata: self._driver_publish(metadata, etag), self.store.delete_object)
            except BaseException as error:
                try:
                    self._gc_report = core.cas_gc_info(plan)
                    error.gc_report = self._gc_report
                    native_manifest(core.cas_gc_finish, plan, True)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                raise
            native_manifest(core.cas_gc_finish, plan, True)
            self._gc_report = core.cas_gc_info(plan)
            return json.loads(result)

    def _admin(self, kind, *, name=None, token=None, ref_kind=0, expected=None,
               value=0, enabled=False):
        native_manifest(core.cas_admin_validate, encoded(self.target), kind, name,
                        token, ref_kind, expected, value, enabled)
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            plan = native_manifest(core.cas_admin_open, snapshot, kind, name, token,
                                   ref_kind, expected, value, enabled)
        def attempt():
            callback = getattr(self, "_driver_attempt", None)
            if callback is not None:
                callback()
        def metadata_cas(guard, metadata):
            return self._driver_publish(metadata, guard)
        try:
            try:
                native_manifest(core.cas_admin_apply, plan, attempt, metadata_cas)
            except BaseException as error:
                info = core.cas_admin_info(plan)
                try:
                    native_manifest(core.cas_admin_finish, plan, True)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                if info["unknown"]:
                    if getattr(self.store, "session", None) is not None:
                        raise
                    raise SyncError("outcome_unknown", "CAS administration write") from error
                if (info["attempted"] and isinstance(error, SyncError)
                        and error.status == "conflict" and kind in (0, 3)):
                    latest_etag, latest = self.store.get_metadata()
                    with self._native_snapshot(latest, latest_etag) as snapshot:
                        native_manifest(core.cas_admin_recheck, plan, snapshot)
                raise
            native_manifest(core.cas_admin_finish, plan, True)
            return core.cas_admin_info(plan)
        finally:
            core.cas_admin_close(plan)

    def set_receipt_ttl(self, seconds):
        from ._push_receipts import epoch
        require(seconds is None or epoch(seconds) > 0, "receipt TTL", "invalid_argument")
        self._admin(2, value=0 if seconds is None else seconds, enabled=seconds is not None)
        return seconds

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        return self._admin(1, value=epoch(cutoff))["removed"]

    def lookup(self, intent):
        return operation.scalar_result(intent, self.lookup_batch(intent))

    def _receipt_read(self, method, *args):
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            return json.loads(native_manifest(method, snapshot, *args))

    def list_receipts(self):
        return self._receipt_read(core.cas_receipt_list)

    def inspect_receipt(self, operation_id):
        from ._sync_files import checked_name
        return self._receipt_read(core.cas_receipt_inspect, checked_name(operation_id).encode("ascii"))

    def prune_receipt(self, operation_id, token):
        from ._sync_files import checked_name
        require(isinstance(token, str), "receipt token", "invalid_argument")
        try:
            raw = token.encode("ascii")
        except UnicodeError as error:
            raise SyncError("invalid_argument", "receipt token") from error
        self._admin(0, name=checked_name(operation_id).encode("ascii"), token=raw)

    def tip(self, ref):
        return self._tip(ref, "heads")

    def tip_tag(self, ref):
        return self._tip(ref, "tags")

    def _tip(self, ref, namespace):
        from ._sync_files import checked_name
        checked_name(ref)
        _, state = self._snapshot()
        identifier = state[namespace].get(ref)
        require(identifier is not None, "CAS source", "not_found")
        return identifier

    def list_heads(self):
        return self.list_refs()["heads"]

    def list_refs(self):
        _, state = self._snapshot()
        return {kind: dict(sorted(state[kind].items())) for kind in ("heads", "tags")}

    def delete_head(self, ref, expected):
        return self._delete_ref(ref, expected, "heads")

    def delete_tag(self, ref, expected):
        return self._delete_ref(ref, expected, "tags")

    def _delete_ref(self, ref, expected, namespace):
        from ._sync_files import checked_name
        self._admin(3, name=checked_name(ref).encode("ascii"),
                    ref_kind=0 if namespace == "heads" else 1, expected=checked_id(expected))

    def select_batch(self, updates):
        from ._atomic_sync import cas_select
        return cas_select(self, updates)

    def lookup_batch(self, intent):
        from ._atomic_sync import cas_lookup
        return cas_lookup(self, intent)

    def select(self, ref, root):
        return self._select(ref, root, "head")

    def select_tag(self, ref, root):
        return self._select(ref, root, "tag")

    def _select(self, ref, root, kind):
        checked_id(root)
        from ._sync_files import checked_name
        checked_name(ref)
        from ._sync_driver import select_scalar
        return select_scalar(self, kind, ref, root, self.target)

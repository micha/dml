"""Shared typed-inventory validation and publication for immutable CAS stores."""

from contextlib import contextmanager
import hashlib
import json
import shutil
from pathlib import Path
import time

from daggerml import core
from ._sync_files import (Files, SyncError, checked_digest, checked_id,
                         encoded, require)
from ._incremental_files import native_manifest
from . import _operation as operation
from ._incremental_sync import capabilities, native_capability, validate_target

METADATA_MAX = 1 << 20
METADATA_PROFILE = "dml-cas-typed-refs-v1"

class ObjectStoreEndpoint:
    # Shared metadata publication provides ref administration. CAS GC remains
    # independently gated by the low-level listing/deletion pair, never these.
    features = ("has_batch", "list_heads", "push_receipts", "atomic_batch",
                "force_push", "receipt_expiry", "head_delete", "tag_delete")
    per_root_fetch = True

    def __init__(self, store, target, map_size, cache=None, manifest_cache=None):
        self.store = store
        self.target = validate_target(target)
        self.map_size = map_size
        self.cache = cache
        self.manifest_cache = (manifest_cache if isinstance(manifest_cache, Files) else
                               Files(manifest_cache) if manifest_cache is not None else None)
        self.scope = None
        self._publication = None
        self._gc_report = None

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def _key(self, kind, digest):
        require(kind in ("pieces", "manifests"), "S3 kind", "invalid_argument")
        return f"{kind}/{checked_digest(digest)}"

    @contextmanager
    def _native_snapshot(self, data, etag):
        # Host conversion only: C owns schema, target/receipt identity and bounds.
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
        # Native already checked canonical JSON; this only materializes host values.
        return (None if info["etag"] is None else info["etag"].decode("ascii"),
                json.loads(info["metadata"]))

    def capabilities(self):
        native_capability()
        self._snapshot()  # Legacy or unsupported profiles fail before staging.
        return capabilities(self.store.identity, features=self.features)

    def _roots(self, state):
        # Projected in-memory state has no publication guard; this handle is only
        # a bounded native root plan. Publication retains its original ETag.
        with self._native_snapshot(encoded(state), '""') as snapshot:
            yield from core.cas_snapshot_info(snapshot)["pointers"]

    def _manifest(self, pointer, files):
        from ._incremental_sync import _manifest_from_remote
        digest = pointer["manifest_sha256"]
        if not files.has("manifests", digest) and self.manifest_cache is not None and self.manifest_cache.has("manifests", digest):
            path = self.manifest_cache.path("manifests", digest)
            with path.open("rb") as source:
                files.put("manifests", digest, path.stat().st_size, source)
        manifest = _manifest_from_remote(self, digest, files)
        require(len(manifest.roots) == 1, "S3 published pointer requires a single-root manifest")
        manifest.check_intent(pointer)
        if self.manifest_cache is not None and not self.manifest_cache.has("manifests", digest, manifest.size):
            with manifest.path.open("rb") as source:
                self.manifest_cache.put("manifests", digest, manifest.size, source)
        return manifest

    def _driver_capabilities(self):
        session = getattr(self.store, "session", None)
        if session is not None:
            return session.caps
        # In-process IO bridges declare their CAS interface explicitly. Remote
        # executable declarations above are never inferred or downgraded.
        from ._sync_files import MANIFEST_MAX
        return {"protocol": "dml-remote-adapter-v1", "mode": "cas-store",
                "identity": self.store.identity, "checksum": "sha256",
                "limits": {"object_max": MANIFEST_MAX, "metadata_max": METADATA_MAX,
                           "batch_max": 256}, "features": ["head_batch"]}

    def _close_publication(self):
        publication, self._publication = self._publication, None
        if publication is not None:
            core.cas_publication_close(publication[3])

    def _driver_snapshot(self):
        self._close_publication()
        # Snapshot bytes and guard remain untouched. Native publication owns TTL.
        return self.store.get_metadata()

    def _publication_io(self):
        """Byte/cache IO only; native code owns closure and publication policy."""
        def fetch(kind, digest, size, destination):
            other = self.manifest_cache if kind == "manifests" else None
            cache = next((cache for cache in (self.cache, other)
                          if cache is not None and cache.has(kind, digest, size or None)), None)
            if cache is not None:
                with cache.path(kind, digest).open("rb") as source, open(destination, "wb") as output:
                    shutil.copyfileobj(source, output, 64 << 10)
            else:
                with open(destination, "wb") as output:
                    self.get(kind, digest, output, size or None)
            actual = Path(destination).stat().st_size
            for cache in (self.cache, other):
                if cache is not None and not cache.has(kind, digest, actual):
                    with open(destination, "rb") as source:
                        cache.put(kind, digest, actual, source)

        def available(kind, rows):
            if kind == "manifests":
                return [self.has(kind, digest, size) for digest, size in rows]
            from ._incremental_sync import batches
            return [flag for group in batches(rows, self.batch_max) for flag in self.has_batch(kind, group)]

        def probe(kind, rows):
            require(all(available(kind, rows)), "missing published object", "integrity_error")

        return fetch, probe, available

    def _driver_preflight(self, intent, metadata, etag):
        self._close_publication()
        raw = encoded(operation.intent(intent))
        with self._native_snapshot(None if etag is None else metadata,
                                   None if etag is None else etag.decode("ascii")) as snapshot:
            original = core.cas_snapshot_info(snapshot)["metadata"]
            handle = native_manifest(core.cas_publication_open, snapshot, raw, int(time.time()), None, self.map_size)
        try:
            fetch, probe, _ = self._publication_io()
            native_manifest(core.cas_publication_prepare, handle, fetch, probe)
        except BaseException:
            core.cas_publication_close(handle)
            raise
        self._publication = raw, etag, original, handle

    def _driver_validate_retained(self):
        require(self._publication is not None and core.cas_publication_info(self._publication[3])["prepared"],
                "native CAS preflight missing", "invalid_state")

    def _driver_stage(self, action, files, attempt):
        require(self._publication is not None, "native CAS preflight missing", "invalid_state")
        _, _, available = self._publication_io()
        def put(kind, digest, size, path):
            with open(path, "rb") as source:
                self.put(kind, digest, size, source)
        manifest = files.path("manifests", json.loads(self._publication[0])["manifest_sha256"])
        native_manifest(core.cas_publication_stage, self._publication[3], action["object"], action["rows"][0],
                        action["path"], manifest, available, attempt, put)

    def _driver_publish(self, intent, metadata, etag, *, scalar=False):
        publication = self._publication
        require(publication is not None and publication[:3] == (encoded(intent), etag, metadata),
                "CAS driver original preflight snapshot", "invalid_state")
        return (self.publish if scalar else self.publish_batch)(intent)

    def preflight(self, intent):
        etag, metadata = self._driver_snapshot()
        self._driver_preflight(intent, metadata, None if etag is None else etag.encode("ascii"))

    def _publish_native(self, intent):
        intent = operation.intent(intent)
        raw = encoded(intent)
        if self._publication is None or self._publication[0] != raw:
            self.preflight(intent)
        handle = self._publication[3]
        fetch, probe, _ = self._publication_io()
        def attempt():
            callback = getattr(self, "_driver_attempt", None)
            if callback is not None:
                callback()
        def metadata_cas(etag, metadata):
            return self.store.cas_metadata(None if etag is None else etag.decode("ascii"), metadata)
        try:
            native_manifest(core.cas_publication_publish, handle, fetch, probe, attempt, metadata_cas, int(time.time()))
        finally:
            self._close_publication()
        from ._atomic_sync import result_for
        return result_for(intent["updates"])

    @contextmanager
    def _gc_plan(self):
        # Optional administration is never negotiated or invoked by routine sync.
        require(getattr(self.store, "gc_supported", False), "CAS GC capability", "unsupported_profile")
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            plan = native_manifest(core.cas_gc_open, snapshot, None, self.map_size)
        try:
            yield plan
        finally:
            core.cas_gc_close(plan)

    def _gc_io(self):
        # No cache: every retained immutable object must come from this store.
        def fetch(kind, digest, size, destination):
            with open(destination, "wb") as output:
                self.get(kind, digest, output, size or None)

        def listing(continuation, limit):
            return encoded(self.store.list_page(continuation, limit), 1 << 20)

        def metadata():
            etag, data = self.store.get_metadata()
            return data, None if etag is None else etag.encode("ascii")

        return listing, fetch, metadata

    def gc_inspect(self):
        with self._gc_plan() as plan:
            return json.loads(native_manifest(core.cas_gc_inspect, plan, *self._gc_io()))

    def gc_collect(self, expected, quiescent):
        self._gc_report = None
        checked_digest(expected)
        native_manifest(core.cas_gc_validate, expected.encode("ascii"), quiescent)
        with self._gc_plan() as plan:
            def attempt():
                callback = getattr(self, "_driver_attempt", None)
                if callback is not None:
                    callback()

            def metadata_cas(etag, metadata):
                return self.store.cas_metadata(None if etag is None else etag.decode("ascii"), metadata)

            try:
                result = native_manifest(core.cas_gc_collect, plan, expected.encode("ascii"),
                                         quiescent, int(time.time()), *self._gc_io(), attempt,
                                         metadata_cas, self.store.delete_object)
            except BaseException as error:
                # Preserve the primary exception. Native counters describe only
                # acknowledged deletes, never the uncertain last request.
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

    def inventory(self, digest):
        # S3 has no native receiver process. Its global immutable objects are
        # queried with service-validated full-object checksum/length HEAD below.
        checked_digest(digest)

    @property
    def batch_max(self):
        return min(getattr(self.store, "batch_max", 256), 256)

    @staticmethod
    def _head(value, kind, digest, size):
        if value is None:
            return False
        require(isinstance(value, dict) and value.keys() == {"size", "sha256"}
                and type(value["size"]) is int and 0 < value["size"] <= Files.limit(kind)
                and (size is None or value["size"] == size) and value["sha256"] == digest,
                "immutable object checksum")
        return True

    def has(self, kind, digest, size=None):
        return self._head(self.store.head(self._key(kind, digest)), kind, digest, size)

    def has_batch(self, kind, items):
        require(0 < len(items) <= self.batch_max, "HEAD batch bound", "invalid_bounds")
        keys = [self._key(kind, digest) for digest, _ in items]
        method = getattr(self.store, "head_batch", None)
        require(callable(method), "CAS HEAD batching", "unsupported_profile")
        results = method(keys)
        require(isinstance(results, list) and len(results) == len(items), "HEAD batch shape", "protocol_error")
        return [self._head(value, kind, digest, size) for value, (digest, size) in zip(results, items)]

    def get(self, kind, digest, stream, size=None):
        actual = hashlib.sha256()
        class Sink:
            def write(self, data):
                actual.update(data)
                if stream is not None:
                    stream.write(data)
        result = self.store.get(self._key(kind, digest), Sink(), Files.limit(kind))
        self._head(result, kind, digest, size)
        require(actual.hexdigest() == digest, "immutable object digest")
        return result["size"]

    def put(self, kind, digest, size, stream):
        require(type(size) is int and 0 < size <= Files.limit(kind), "PUT size", "invalid_bounds")
        self.store.put_immutable(self._key(kind, digest), size, digest, stream)
        self.get(kind, digest, None, size)  # Independent full readback, even after create conflict.

    def _admin(self, kind, *, name=None, token=None, ref_kind=0, expected=None,
               value=0, enabled=False):
        """Transport-only bridge for one original-ETag native administration plan."""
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
            return self.store.cas_metadata(None if guard is None else guard.decode("ascii"), metadata)
        try:
            try:
                native_manifest(core.cas_admin_apply, plan, attempt, metadata_cas)
            except BaseException as error:
                info = core.cas_admin_info(plan)
                # The native one-shot clean rejection may be classified with a
                # second metadata read, never another CAS or a refreshed guard.
                try:
                    # Callback-scope completion cannot erase native uncertainty;
                    # actual subprocess closure is finalized by its M21 reducer.
                    native_manifest(core.cas_admin_finish, plan, True)
                except BaseException as cleanup_error:
                    error.cleanup_error = cleanup_error
                if info["unknown"]:
                    # The callback ABI has no framed-reply evidence. A subprocess
                    # session has that richer M21 evidence and must finalize its
                    # provisional rejection after clean close/EOF/exit itself.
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
        pointer = state[namespace].get(ref)
        require(pointer is not None, "S3 source", "not_found")
        return pointer["root"]

    def list_heads(self):
        _, state = self._snapshot()
        return {name: pointer["root"] for name, pointer in sorted(state["heads"].items())}

    def list_refs(self):
        _, state = self._snapshot()
        return {kind: {name: pointer["root"] for name, pointer in sorted(state[kind].items())}
                for kind in ("heads", "tags")}

    def delete_head(self, ref, expected):
        return self._delete_ref(ref, expected, "heads")

    def delete_tag(self, ref, expected):
        return self._delete_ref(ref, expected, "tags")

    def _delete_ref(self, ref, expected, namespace):
        from ._sync_files import checked_name
        self._admin(3, name=checked_name(ref).encode("ascii"),
                    ref_kind=0 if namespace == "heads" else 1,
                    expected=checked_id(expected))

    def select_batch(self, updates):
        from ._atomic_sync import cas_select
        return cas_select(self, updates)

    def preflight_batch(self, intent):
        return self.preflight(intent)

    def lookup_batch(self, intent):
        from ._atomic_sync import cas_lookup
        return cas_lookup(self, intent)

    def publish_batch(self, intent):
        from ._atomic_sync import cas_publish
        return cas_publish(self, intent)

    def select(self, ref, root):
        return self._select(ref, root, "heads")

    def select_tag(self, ref, root):
        return self._select(ref, root, "tags")

    def _select(self, ref, root, namespace):
        checked_id(root)
        from ._sync_files import checked_name
        checked_name(ref)
        from ._sync_driver import select_scalar
        return select_scalar(self, "tag" if namespace == "tags" else "head", ref, root, self.target)

    def publish(self, intent):
        return operation.scalar_result(intent, self.publish_batch(intent))

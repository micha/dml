"""Shared typed-inventory validation and publication for immutable CAS stores."""

from contextlib import closing, contextmanager
import hashlib
import json
import shutil
from pathlib import Path
import re
import sqlite3
import time
from tempfile import TemporaryDirectory

from daggerml import core
from ._sync_files import (Files, SyncError, checked_digest, checked_id,
                         decoded, encoded, repository, require)
from ._incremental_files import Manifest, native_manifest
from . import _operation as operation
from ._incremental_sync import capabilities, native_capability, validate_intent, validate_target

METADATA_MAX = 1 << 20
METADATA_PROFILE = "dml-cas-typed-refs-v1"
GC_PROFILE = "dml-cas-gc-v1"
GC_LIST_MAX = 128
GC_FOREIGN_MAX = 128
GC_KEY = re.compile(r"(pieces|manifests)/([0-9a-f]{64})")


def _assemble_published(manifest, files, path):
    """Published closure damage stays integrity failure at the earlier C boundary."""
    try:
        manifest.assemble(files, path)
    except SyncError as error:
        if error.status == "invalid_payload":
            raise SyncError("integrity_error", "published native closure") from error
        raise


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

    def _driver_snapshot(self):
        self._publication = None
        etag, data = self.store.get_metadata()
        with self._native_snapshot(data, etag) as snapshot:
            metadata = core.cas_snapshot_info(snapshot)["metadata"]
        state = json.loads(metadata)
        self._driver_expired = self._expire(state, int(time.time()))
        return etag, None if data is None else encoded(state)

    def _driver_preflight(self, intent, metadata, etag):
        # The driver already validated every retained closure from these exact
        # bytes. Preserve its original guard; never take a second snapshot here.
        self._publication = None
        intent = validate_intent(intent)
        require(intent["target"] == self.target and intent["action"] == "push",
                "CAS intent target", "invalid_argument")
        state = json.loads(metadata)
        if self._receipt(state, intent) is None:
            self._guard(state, intent)
        self._publication = (encoded(intent), None if etag is None else etag.decode("ascii"),
                             state, self._driver_expired)

    def _cas_metadata(self, etag, data):
        callback = getattr(self, "_driver_attempt", None)
        if callback is not None and getattr(self.store, "session", None) is None:
            callback()
        return self.store.cas_metadata(etag, data)

    def _driver_publish(self, intent, metadata, etag, *, scalar=False):
        expected = None if etag is None else etag.decode("ascii")
        publication = self._publication
        require(publication is not None and publication[0] == encoded(intent)
                and publication[1] == expected and encoded(publication[2]) == metadata,
                "CAS driver original preflight snapshot", "invalid_state")
        return (self.publish if scalar else self.publish_batch)(intent)

    def preflight(self, intent):
        self._publication = None
        etag, state, expired = self._preflight(intent)
        self._publication = (encoded(validate_intent(intent)), etag, state, expired)

    def _preflight(self, intent):
        # Global keys MUST NOT let staging repair ANY published history,
        # including another head/tag or any retained historical receipt.
        # Explicit pruning releases that receipt's pin, never a live ref's.
        # Check all remaining pointers BEFORE any PUT, independently of cache.
        intent = validate_intent(intent)
        require(intent["target"] == self.target and intent["action"] == "push", "S3 intent target", "invalid_argument")
        etag, state = self._snapshot()
        expired = self._expire(state, int(time.time()))
        if self._receipt(state, intent) is None:
            self._guard(state, intent)
        # Explicit preflight always validates ALL retained publication roots:
        # callers may stage afterward even if this operation is historical.
        with TemporaryDirectory(prefix="dml-incremental-preflight-") as tmp:
            files = self.cache if self.cache is not None else Files(Path(tmp) / "data")

            def fetch(kind, digest, size, destination):
                cache = files
                if (not cache.has(kind, digest, size or None) and kind == "manifests"
                        and self.manifest_cache is not None
                        and self.manifest_cache.has(kind, digest, size or None)):
                    cache = self.manifest_cache
                if cache.has(kind, digest, size or None):
                    with cache.path(kind, digest).open("rb") as source, open(destination, "wb") as output:
                        shutil.copyfileobj(source, output, 64 << 10)
                else:
                    with open(destination, "wb") as output:
                        self.get(kind, digest, output, size or None)
                actual_size = Path(destination).stat().st_size
                for output_cache in (files, self.manifest_cache if kind == "manifests" else None):
                    if output_cache is not None and not output_cache.has(kind, digest, actual_size):
                        with open(destination, "rb") as source:
                            output_cache.put(kind, digest, actual_size, source)

            def probe(kind, rows):
                if kind == "manifests":
                    for digest, size in rows:
                        require(self.has(kind, digest, size), "missing published manifest")
                    return
                from ._incremental_sync import batches
                for group in batches(rows, self.batch_max):
                    require(all(self.has_batch(kind, group)), "missing published object")

            # C owns disk-backed dedup, typed identity, all-parent closure and
            # complete scratch import. No repository transaction spans host IO.
            with self._native_snapshot(encoded(state), etag if etag is not None else '""') as snapshot:
                core.cas_snapshot_validate(snapshot, fetch, probe, tmp, self.map_size)
        return etag, state, expired

    def _gc_stable(self, etag, state):
        current_etag, current = self._snapshot()
        require(current_etag == etag and current_etag is not None and current == state,
                "GC metadata changed/disappeared; inspect again", "invalid_state")

    @contextmanager
    def _gc_plan(self):
        # Optional administration is never negotiated or invoked by routine sync.
        require(getattr(self.store, "gc_supported", False), "CAS GC capability", "unsupported_profile")
        etag, state = self._snapshot()
        require(etag is not None, "GC requires initialized metadata", "not_found")
        try:
            with TemporaryDirectory(prefix="dml-cas-gc-") as tmp:
                with closing(sqlite3.connect(Path(tmp) / "inventory.sqlite")) as index:
                    index.execute("PRAGMA cache_size=-1024")
                    index.execute("PRAGMA temp_store=FILE")
                    index.execute("PRAGMA journal_mode=OFF")
                    index.execute("CREATE TABLE objects (key TEXT PRIMARY KEY, size INTEGER, kind TEXT, live INTEGER DEFAULT 0)")
                    index.execute("CREATE TABLE continuations (token TEXT PRIMARY KEY)")
                    index.execute("CREATE TABLE manifests (digest TEXT PRIMARY KEY, root TEXT, stream TEXT)")
                    index.execute("CREATE TABLE pieces (digest TEXT PRIMARY KEY, size INTEGER, kind INTEGER, id BLOB)")
                    token = hashlib.sha256(encoded({"profile": GC_PROFILE, "target": self.target,
                                                   "metadata_etag": etag, "metadata": state}))
                    continuation, previous = None, None
                    while True:
                        page = self.store.list_page(continuation, GC_LIST_MAX)
                        require(isinstance(page, dict) and page.keys() == {"objects", "continuation"}
                                and isinstance(page["objects"], list) and len(page["objects"]) <= GC_LIST_MAX,
                                "GC list page", "protocol_error")
                        following = page["continuation"]
                        require(following is None or isinstance(following, str) and 0 < len(following) <= 2048
                                and all(0x21 <= ord(char) <= 0x7e for char in following),
                                "GC continuation", "protocol_error")
                        require(following is None or bool(page["objects"]), "GC empty truncated page", "protocol_error")
                        for row in page["objects"]:
                            require(isinstance(row, dict) and row.keys() == {"key", "size"}
                                    and isinstance(row["key"], str) and row["key"] and "\x00" not in row["key"]
                                    and type(row["size"]) is int and 0 <= row["size"] <= (1 << 63) - 1,
                                    "GC object entry", "protocol_error")
                            key, size = row["key"], row["size"]
                            try:
                                ordered = key.encode("utf-8")
                            except UnicodeError as error:
                                raise SyncError("protocol_error", "GC object key") from error
                            require(len(ordered) <= 1024 and (previous is None or previous < ordered),
                                    "GC duplicate/unordered/oversize key", "protocol_error")
                            previous = ordered
                            match = GC_KEY.fullmatch(key)
                            kind = match[1] if match else "metadata" if key == "metadata.json" else "foreign"
                            index.execute("INSERT INTO objects (key,size,kind) VALUES (?,?,?)", (key, size, kind))
                            token.update(encoded(row) + b"\n")
                        if following is None:
                            break
                        require(index.execute("SELECT 1 FROM continuations WHERE token=?", (following,)).fetchone() is None,
                                "GC repeated continuation", "protocol_error")
                        index.execute("INSERT INTO continuations VALUES (?)", (following,))
                        continuation = following
                    metadata = index.execute("SELECT size FROM objects WHERE key='metadata.json'").fetchone()
                    require(metadata is not None and 0 < metadata[0] <= METADATA_MAX, "GC metadata absent from listing")
                    # Never use a caller/durable cache to hide missing or damaged
                    # live remote data. Manifests and the dedup index are on disk;
                    # distinct pieces are GET/hash checked in 64-KiB blocks.
                    files = Files(Path(tmp) / "data")
                    from ._incremental_sync import _manifest_from_remote
                    for pointer in self._roots(state):
                        digest = pointer["manifest_sha256"]
                        identity = (pointer["root"], pointer["stream_sha256"])
                        added = index.execute("INSERT OR IGNORE INTO manifests VALUES (?,?,?)", (digest, *identity)).rowcount
                        if not added:
                            require(index.execute("SELECT root,stream FROM manifests WHERE digest=?", (digest,)).fetchone() == identity,
                                    "GC published manifest identity")
                            continue
                        manifest = _manifest_from_remote(self, digest, files)
                        manifest.check_intent(pointer)
                        require(index.execute("SELECT size FROM objects WHERE key=?", (self._key("manifests", digest),)).fetchone()
                                == (manifest.size,), "GC missing/mis-sized live manifest")
                        index.execute("UPDATE objects SET live=1 WHERE key=?", (self._key("manifests", digest),))
                        for kind, identifier, piece, size in manifest.records():
                            typed = (size, kind, identifier)
                            added = index.execute("INSERT OR IGNORE INTO pieces VALUES (?,?,?,?)", (piece, *typed)).rowcount
                            if not added:
                                require(index.execute("SELECT size,kind,id FROM pieces WHERE digest=?", (piece,)).fetchone() == typed,
                                        "GC published typed piece identity")
                    with closing(index.execute("SELECT digest,size,kind,id FROM pieces")) as rows:
                        for digest, size, kind, identifier in rows:
                            key = self._key("pieces", digest)
                            require(index.execute("SELECT size FROM objects WHERE key=?", (key,)).fetchone() == (size,),
                                    "GC missing/mis-sized live piece")
                            path = files.path("pieces", digest)
                            path.parent.mkdir(parents=True, exist_ok=True)
                            with path.open("xb") as out:
                                self.get("pieces", digest, out, size)
                            native_manifest(core.manifest_check_piece, path, kind, identifier,
                                            bytes.fromhex(digest), size)
                            index.execute("UPDATE objects SET live=1 WHERE key=?", (key,))
                    # Hashing individual objects is not a closure verdict: also
                    # reconstruct the declared ordered stream and independently
                    # validate its complete all-parent closure with the core.
                    with closing(index.execute("SELECT digest,root FROM manifests")) as rows:
                        for digest, root in rows:
                            manifest = Manifest(files.path("manifests", digest), digest)
                            with TemporaryDirectory(prefix="closure-", dir=tmp) as closure:
                                stream = Path(closure) / "live.dmll"
                                _assemble_published(manifest, files, stream)
                                with repository(Path(closure) / "repo", self.map_size, create=True) as repo:
                                    try:
                                        actual = core.repo_import_file_expected(repo, stream, Path(closure) / "index", b"gc", None)
                                    except core.Error as error:
                                        if error.args[0] in ("map_full", "out_of_memory", "storage_error"):
                                            raise
                                        raise SyncError("integrity_error", "GC live native closure") from error
                                    require(actual.hex() == root, "GC native root")
                    self._gc_stable(etag, state)
                    def summary(live):
                        count, size = index.execute("SELECT count(*),coalesce(sum(size),0) FROM objects WHERE kind IN ('pieces','manifests') AND live=?",
                                                    (live,)).fetchone()
                        return {"count": count, "bytes": size}
                    foreign_count = index.execute("SELECT count(*) FROM objects WHERE kind='foreign'").fetchone()[0]
                    foreign = [row[0] for row in index.execute("SELECT key FROM objects WHERE kind='foreign' ORDER BY key LIMIT ?", (GC_FOREIGN_MAX,))]
                    report = {"profile": GC_PROFILE, "metadata_etag": etag,
                              "heads": len(state["heads"]), "tags": len(state["tags"]),
                              "receipts": len(state["receipts"]),
                              "live": summary(1), "unreachable": summary(0),
                              "foreign_count": foreign_count, "foreign_keys": foreign,
                              "foreign_keys_truncated": foreign_count > GC_FOREIGN_MAX,
                              "collectible": foreign_count == 0,
                              "token": token.hexdigest() if foreign_count == 0 else None}
                    yield report, index, etag, state
        except sqlite3.Error as error:
            raise SyncError("storage_error", "GC inventory index") from error

    def gc_inspect(self):
        with self._gc_plan() as (report, _, _etag, _state):
            return report

    def gc_collect(self, expected, quiescent):
        checked_digest(expected)
        require(quiescent is True, "GC requires quiescence", "invalid_argument")
        with self._gc_plan() as (report, index, etag, state):
            require(report["collectible"] and report["token"] == expected,
                    "GC inspection differs; inspect again", "invalid_state")
            projected = decoded(encoded(state))
            expired = self._expire(projected, int(time.time()))
            if not expired:
                return self._gc_sweep(index, etag, state)
            # Release expired pins in ONE original-ETag metadata transaction,
            # then independently validate/replan the newly unpinned closure.
            require(self.store.cas_metadata(etag, encoded(projected)), "GC receipt expiry conflict", "conflict")
        with self._gc_plan() as (report, index, etag, state):
            require(report["collectible"] and state == projected, "GC changed after expiry; inspect again", "invalid_state")
            return self._gc_sweep(index, etag, state)

    def _gc_sweep(self, index, etag, state):
        removed, size = 0, 0
        with closing(index.execute("SELECT key,size FROM objects WHERE kind IN ('pieces','manifests') AND live=0 ORDER BY key")) as rows:
            for key, length in rows:
                # Quiescence is still required for the check/delete gap.
                self._gc_stable(etag, state)
                self.store.delete_object(key)
                removed += 1
                size += length
        self._gc_stable(etag, state)
        return {"metadata_etag": etag, "removed": removed, "removed_bytes": size}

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

    @staticmethod
    def _expire(state, now, exclude=None):
        ttl = state.get("receipt_ttl_seconds")
        if ttl is None or now <= ttl:
            return 0
        dead = [name for name, receipt in state["receipts"].items()
                if name != exclude and receipt["created_at"] < now - ttl]
        for name in dead:
            del state["receipts"][name]
        return len(dead)

    def set_receipt_ttl(self, seconds):
        from ._push_receipts import epoch
        require(seconds is None or epoch(seconds) > 0, "receipt TTL", "invalid_argument")
        etag, state = self._snapshot()
        if seconds is None:
            state.pop("receipt_ttl_seconds", None)
        else:
            state["receipt_ttl_seconds"] = seconds
        require(len(encoded(state)) <= METADATA_MAX, "S3 metadata capacity", "invalid_bounds")
        require(self.store.cas_metadata(etag, encoded(state)), "receipt TTL metadata conflict", "conflict")
        return seconds

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        cutoff = epoch(cutoff)
        etag, state = self._snapshot()
        dead = [name for name, receipt in state["receipts"].items() if receipt["created_at"] <= cutoff]
        for name in dead:
            del state["receipts"][name]
        if dead:
            require(self.store.cas_metadata(etag, encoded(state)), "receipt age pruning conflict", "conflict")
        return len(dead)

    @staticmethod
    def _receipt(state, intent):
        from ._atomic_sync import cas_receipt
        return cas_receipt(state, intent)

    def lookup(self, intent):
        return operation.scalar_result(intent, self.lookup_batch(intent))

    def list_receipts(self):
        from ._push_receipts import listing
        _, state = self._snapshot()
        return listing((name, encoded(intent)) for name, intent in sorted(state["receipts"].items()))

    def inspect_receipt(self, operation_id):
        from ._push_receipts import inspection
        from ._sync_files import checked_name
        checked_name(operation_id)
        _, state = self._snapshot()
        intent = state["receipts"].get(operation_id)
        require(intent is not None, "receipt as of metadata read", "not_found")
        return inspection(operation_id, encoded(intent))

    def prune_receipt(self, operation_id, token):
        from ._push_receipts import inspection, token_bytes
        # Guard identity is the complete canonical stored intent, not a root,
        # operation ID alone, or an ETag adopted after a conflicting write.
        value = token_bytes(token)
        require(value.startswith(b"{"), "CAS receipt token format", "invalid_argument")
        inspection(operation_id, value)
        from ._push_receipts import receipt_intent
        expected = receipt_intent(decoded(value))
        require(expected["action"] == "push" and expected["target"] == self.target
                and expected["operation_id"] == operation_id,
                "receipt prune target/identity", "invalid_argument")
        etag, state = self._snapshot()
        actual = state["receipts"].get(operation_id)
        require(actual is not None, "receipt as of metadata read", "not_found")
        require(encoded(actual) == value, "receipt differs from expected", "invalid_state")
        del state["receipts"][operation_id]
        # No graph read, PUT, head motion or immutable deletion. This metadata
        # CAS reclaims capacity and removes only this receipt's preflight pin.
        if self.store.cas_metadata(etag, encoded(state)):
            return
        latest_etag, latest = self._snapshot()
        require(etag is None or latest_etag is not None, "disappeared metadata")
        actual = latest["receipts"].get(operation_id)
        require(actual is not None, "receipt as of conflicting metadata read", "not_found")
        require(encoded(actual) == value, "receipt differs from expected", "invalid_state")
        raise SyncError("conflict", "receipt metadata pruning")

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
        checked_name(ref)
        checked_id(expected)
        # Metadata-only: exact damaged/dangling refs remain removable, while
        # other kinds, retained receipts and immutable objects stay untouched.
        etag, state = self._snapshot()
        pointer = state[namespace].get(ref)
        require(pointer is not None, "ref as of metadata read", "not_found")
        require(pointer["root"] == expected, "ref differs from expected", "invalid_state")
        del state[namespace][ref]
        # Keep the empty namespace even for the last ref. Use the ORIGINAL ETag
        # once; unrelated publication/pruning must not be overwritten or retried.
        if self.store.cas_metadata(etag, encoded(state)):
            return
        latest_etag, latest = self._snapshot()
        require(etag is None or latest_etag is not None, "disappeared metadata")
        pointer = latest[namespace].get(ref)
        require(pointer is not None, "ref as of conflicting metadata read", "not_found")
        require(pointer["root"] == expected, "ref differs from expected", "invalid_state")
        raise SyncError("conflict", "ref metadata deletion")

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

    @staticmethod
    def _guard(state, intent):
        from ._atomic_sync import cas_guard
        return cas_guard(state, intent)

    def _load(self, pointer, files, work, label, *, published=False):
        from ._incremental_sync import _copy_fetch
        manifest = self._manifest(pointer, files)
        _copy_fetch(self, files, manifest)
        path = Path(work) / f"{label}.dmll"
        if published:
            _assemble_published(manifest, files, path)
        else:
            manifest.assemble(files, path)
        return path

    def publish(self, intent):
        return operation.scalar_result(intent, self.publish_batch(intent))

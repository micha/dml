"""Direct S3 typed-inventory immutable pieces and guarded metadata publication."""

from base64 import b64encode
from contextlib import closing
import hashlib
from pathlib import Path
import sqlite3
from tempfile import TemporaryDirectory

from daggerml import core
from . import s3_transfer as legacy
from ._sync_files import (Files, SyncError, checked_digest, checked_id,
                         copy_bytes, decoded, encoded, file_hash, repository, require)
from ._incremental_files import PROFILE, Manifest
from .incremental_sync import capabilities, native_capability, validate_intent, validate_target

METADATA_MAX = 1 << 20


def _field(response, section, key):
    return legacy._field(response, section, key)


def _error(error, stage, publication=False):
    response = getattr(error, "response", {})
    retry = _field(response, "ResponseMetadata", "RetryAttempts")
    status = _field(response, "ResponseMetadata", "HTTPStatusCode")
    uncertain = "outcome_unknown" if publication else "transport_error"
    if retry not in (None, 0):
        return SyncError(uncertain, stage)
    if status in (400, 401, 403, 404, 405, 411, 413, 422):
        return SyncError("write_rejected" if publication else "transport_error", stage)
    return SyncError(uncertain, stage)


class S3Endpoint:
    def __init__(self, bucket, prefix, region, map_size, cache=None, _client=None, manifest_cache=None):
        self.target = validate_target({"backend": "s3", "bucket": bucket, "prefix": prefix, "region": region})
        self.bucket, self.prefix = bucket, prefix
        self.client = legacy._aws_client(region) if _client is None else _client
        self.map_size = map_size
        self.cache = cache
        self.manifest_cache = (manifest_cache if isinstance(manifest_cache, Files) else
                               Files(manifest_cache) if manifest_cache is not None else None)
        self.scope = None
        self.metadata_key = prefix + "/metadata.json"
        if hasattr(self.client, "meta"):
            head = self.client.meta.service_model.operation_model("HeadObject")
            require("ChecksumMode" in head.input_shape.members, "S3 checksum capability", "unsupported_profile")

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def _key(self, kind, digest):
        require(kind in ("pieces", "manifests"), "S3 kind", "invalid_argument")
        return f"{self.prefix}/{kind}/{checked_digest(digest)}"

    def _snapshot(self):
        # Only bounded metadata is read into memory. All manifests/payloads use
        # 64-KiB streaming reads, including native scratch validation.
        helper = legacy.S3Remote(self.bucket, self.prefix, region=self.target["region"], _client=self.client)
        try:
            result = helper._get(self.metadata_key, METADATA_MAX, "metadata read")
        except legacy.S3Error as error:
            raise SyncError(error.status, "S3 metadata") from error
        if result is None:
            return None, {"profile": PROFILE, "inventory_scope": "typed-sha256", "version": 1,
                          "heads": {}, "receipts": {}}
        data, etag = result
        require(legacy._matches(legacy._ETAG, etag) and len(etag) <= 256, "S3 metadata ETag")
        state = decoded(data)
        require(isinstance(state, dict) and state.keys() == {"profile", "inventory_scope", "version", "heads", "receipts"}
                and state["profile"] == PROFILE and state["inventory_scope"] == "typed-sha256"
                and type(state["version"]) is int and state["version"] == 1,
                "S3 metadata profile", "unsupported_profile")
        require(isinstance(state["heads"], dict) and isinstance(state["receipts"], dict), "S3 metadata")
        from ._sync_files import checked_name
        for name, pointer in state["heads"].items():
            checked_name(name)
            self._pointer(pointer)
        for operation_id, intent in state["receipts"].items():
            checked_name(operation_id)
            validate_intent(intent)
            require(intent["action"] == "push" and intent["operation_id"] == operation_id
                    and intent["target"] == self.target, "S3 receipt metadata")
        return etag, state

    @staticmethod
    def _pointer(value):
        require(isinstance(value, dict) and value.keys() == {"root", "manifest_sha256", "stream_sha256"},
                "S3 head pointer")
        checked_id(value["root"])
        checked_digest(value["manifest_sha256"])
        checked_digest(value["stream_sha256"])
        return value

    def capabilities(self):
        native_capability()
        self._snapshot()  # Legacy or unsupported profiles fail before staging.
        return capabilities(hashlib.sha256(encoded(self.target)).hexdigest())

    def _manifest(self, pointer, files):
        from .incremental_sync import _manifest_from_remote
        digest = pointer["manifest_sha256"]
        if not files.has("manifests", digest) and self.manifest_cache is not None and self.manifest_cache.has("manifests", digest):
            path = self.manifest_cache.path("manifests", digest)
            with path.open("rb") as source:
                files.put("manifests", digest, path.stat().st_size, source)
        manifest = _manifest_from_remote(self, digest, files)
        manifest.check_intent(pointer)
        if self.manifest_cache is not None and not self.manifest_cache.has("manifests", digest, manifest.size):
            with manifest.path.open("rb") as source:
                self.manifest_cache.put("manifests", digest, manifest.size, source)
        return manifest

    def preflight(self, intent):
        try:
            return self._preflight(intent)
        except sqlite3.Error as error:
            raise SyncError("storage_error", "S3 inventory index") from error

    def _preflight(self, intent):
        # Global keys MUST NOT let staging repair ANY published history,
        # including another head or a historical receipt's manifest. Check all
        # of them BEFORE any PUT, independently of incoming/cache bytes.
        validate_intent(intent)
        require(intent["target"] == self.target and intent["action"] == "push", "S3 intent target", "invalid_argument")
        _, state = self._snapshot()
        self._guard(state, intent)
        with TemporaryDirectory(prefix="dml-incremental-preflight-") as tmp:
            files = self.cache if self.cache is not None else Files(Path(tmp) / "data")
            # Disk dedup bounds memory and avoids receipt-count * closure HEADs.
            # This disposable index is not an availability or validation cache.
            with closing(sqlite3.connect(Path(tmp) / "inventory.sqlite")) as index:
                index.execute("PRAGMA cache_size=-1024")
                index.execute("PRAGMA temp_store=FILE")
                index.execute("PRAGMA journal_mode=OFF")
                index.execute("CREATE TABLE manifests (digest TEXT PRIMARY KEY, root TEXT, stream TEXT)")
                index.execute("CREATE TABLE pieces (digest TEXT PRIMARY KEY, size INTEGER, kind INTEGER, id BLOB)")
                from itertools import chain
                for pointer in chain(state["heads"].values(), state["receipts"].values()):
                    digest = pointer["manifest_sha256"]
                    row = (digest, pointer["root"], pointer["stream_sha256"])
                    added = index.execute("INSERT OR IGNORE INTO manifests VALUES (?, ?, ?)", row).rowcount
                    if not added:
                        require(index.execute("SELECT root, stream FROM manifests WHERE digest=?", (digest,)).fetchone() == row[1:],
                                "S3 published manifest identity")
                        continue
                    manifest = self._manifest(pointer, files)
                    require(self.has("manifests", digest, manifest.size), "S3 missing published manifest")
                    for kind, identifier, piece, size in manifest.records():
                        identity = (size, kind, identifier)
                        added = index.execute("INSERT OR IGNORE INTO pieces VALUES (?, ?, ?, ?)", (piece, *identity)).rowcount
                        if not added:
                            require(index.execute("SELECT size, kind, id FROM pieces WHERE digest=?", (piece,)).fetchone() == identity,
                                    "S3 published typed piece identity")
                            continue
                        require(self.has("pieces", piece, size), "S3 missing published piece")

    def inventory(self, digest):
        # S3 has no native receiver process. Its global immutable objects are
        # queried with service-validated full-object checksum/length HEAD below.
        checked_digest(digest)

    def has(self, kind, digest, size=None):
        key = self._key(kind, digest)
        try:
            response = self.client.head_object(Bucket=self.bucket, Key=key, ChecksumMode="ENABLED")
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") in ("NoSuchKey", "404")):
                return False
            raise SyncError("transport_error", "S3 piece HEAD") from error
        length = response.get("ContentLength")
        require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200 and type(length) is int
                and 0 < length <= Files.limit(kind) and (size is None or length == size)
                and response.get("ChecksumType") in (None, "FULL_OBJECT")
                and response.get("ChecksumSHA256") == b64encode(bytes.fromhex(digest)).decode("ascii"),
                "S3 immutable object checksum")
        # A full-object SHA256 from a trusted S3 HEAD plus immutable conditional
        # writes revalidates a completed piece without retransferring its body.
        return True

    def get(self, kind, digest, stream, size=None):
        key = self._key(kind, digest)
        try:
            response = self.client.get_object(Bucket=self.bucket, Key=key)
        except Exception as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") == 404
                    and _field(failure, "Error", "Code") == "NoSuchKey"):
                raise SyncError("integrity_error", "S3 missing piece") from error
            raise SyncError("transport_error", "S3 GET") from error
        body = response.get("Body")
        require(body is not None, "S3 body")
        try:
            with closing(body):
                length = response.get("ContentLength")
                require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                        and "ContentRange" not in response and type(length) is int
                        and 0 < length <= Files.limit(kind) and (size is None or length == size), "S3 length")
                actual = hashlib.sha256()
                copy_bytes(body, stream, length, actual)
                require(not body.read(1) and actual.hexdigest() == digest, "S3 digest")
                return length
        except SyncError:
            raise
        except Exception as error:
            raise SyncError("read_error", "S3 streaming body") from error

    def put(self, kind, digest, size, stream):
        require(type(size) is int and 0 < size <= Files.limit(kind), "S3 PUT size", "invalid_bounds")
        key = self._key(kind, digest)
        try:
            response = self.client.put_object(
                Bucket=self.bucket, Key=key, Body=stream, ContentLength=size,
                ChecksumSHA256=b64encode(bytes.fromhex(digest)).decode("ascii"), IfNoneMatch="*")
        except (Exception, KeyboardInterrupt) as error:
            failure = getattr(error, "response", {})
            if (_field(failure, "ResponseMetadata", "HTTPStatusCode") in (409, 412)
                    and _field(failure, "ResponseMetadata", "RetryAttempts") in (None, 0)):
                response = None  # Must still independently read back exact bytes.
            else:
                raise _error(error, "S3 staging upload") from error
        if response is not None:
            require(_field(response, "ResponseMetadata", "HTTPStatusCode") == 200
                    and _field(response, "ResponseMetadata", "RetryAttempts") in (None, 0),
                    "S3 staging upload", "transport_error")
        self.get(kind, digest, None, size)  # Bounded independent full readback.

    @staticmethod
    def _receipt(state, intent):
        actual = state["receipts"].get(intent["operation_id"])
        if actual is None:
            return None
        require(actual == intent, "S3 operation ID collision", "invalid_state")
        return intent["root"]

    def lookup(self, intent):
        validate_intent(intent)
        require(intent["target"] == self.target and intent["action"] == "push", "S3 intent target", "invalid_argument")
        _, state = self._snapshot()
        result = self._receipt(state, intent)
        require(result is not None, "S3 receipt as of metadata read", "not_found")
        return result

    def tip(self, ref):
        from ._sync_files import checked_name
        checked_name(ref)
        _, state = self._snapshot()
        pointer = state["heads"].get(ref)
        require(pointer is not None, "S3 source", "not_found")
        return pointer["root"]

    def select(self, ref, root):
        checked_id(root)
        from ._sync_files import checked_name
        checked_name(ref)
        _, state = self._snapshot()
        pointer = state["heads"].get(ref)
        require(pointer is not None, "S3 source", "not_found")
        require(pointer["root"] == root, "source", "invalid_state")
        return dict(pointer)  # Immutable manifest/pieces survive subsequent head motion.

    @staticmethod
    def _guard(state, intent):
        old = state["heads"].get(intent["ref"])
        require((old["root"] if old else None) == intent["expected"], "S3 head guard", "invalid_state")
        return old

    def _load(self, pointer, files, work, label):
        from .incremental_sync import _copy_fetch
        manifest = self._manifest(pointer, files)
        _copy_fetch(self, files, manifest)
        path = Path(work) / f"{label}.dmll"
        manifest.assemble(files, path)
        return path

    def publish(self, intent):
        validate_intent(intent)
        require(intent["target"] == self.target and intent["action"] == "push", "S3 intent target", "invalid_argument")
        etag, state = self._snapshot()
        receipt = self._receipt(state, intent)
        if receipt is not None:
            return receipt
        old = self._guard(state, intent)
        with TemporaryDirectory(prefix="dml-full-s3-") as tmp:
            files = self.cache if self.cache is not None else Files(Path(tmp) / "data")
            files.directory.mkdir(parents=True, exist_ok=True)
            old_path = self._load(old, files, tmp, "old") if old is not None else None
            path = self._load(intent, files, tmp, "new")
            # Ensure that every referenced REMOTE immutable file still exists
            # with its full-object checksum, even if its payload was cached.
            manifest = Manifest(files.path("manifests", intent["manifest_sha256"]), intent["manifest_sha256"])
            self.set_scope(intent["stream_sha256"])
            require(self.has("manifests", manifest.digest, manifest.size), "S3 missing manifest")
            for digest, size in manifest.rows():
                require(self.has("pieces", digest, size), "S3 missing candidate piece")
            if old is not None:
                old_manifest = Manifest(files.path("manifests", old["manifest_sha256"]), old["manifest_sha256"])
                self.set_scope(old["stream_sha256"])
                require(self.has("manifests", old_manifest.digest, old_manifest.size), "S3 missing old manifest")
                for digest, size in old_manifest.rows():
                    require(self.has("pieces", digest, size), "S3 missing old piece")
            self.set_scope(intent["stream_sha256"])
            with repository(Path(tmp) / "repo", self.map_size, create=True) as repo:
                name = intent["ref"].encode("ascii")
                if old_path is not None:
                    try:
                        core.repo_import_file_expected(repo, old_path, Path(tmp) / "old-index", name, None)
                    except core.Error as error:
                        if error.args[0] in ("map_full", "out_of_memory", "storage_error"):
                            raise
                        raise SyncError("integrity_error", "S3 old committed closure") from error
                root = core.repo_import_file_expected(repo, path, Path(tmp) / "new-index", name,
                                                     checked_id(intent["expected"], absent=True))
                require(root.hex() == intent["root"], "S3 native root")
        if intent["root"] != intent["expected"]:
            state["heads"][intent["ref"]] = {key: intent[key] for key in ("root", "manifest_sha256", "stream_sha256")}
        state["receipts"][intent["operation_id"]] = intent
        data = encoded(state)
        require(len(data) <= METADATA_MAX, "S3 metadata capacity", "invalid_bounds")
        helper = legacy.S3Remote(self.bucket, self.prefix, region=self.target["region"], _client=self.client)
        try:
            success = helper._put(self.metadata_key, data, etag, "metadata publication", publication=True)
        except legacy.S3Error as error:
            raise SyncError(error.status, "S3 metadata publication") from error
        if success:
            return intent["root"]
        # One definite lost CAS: read once, never automatically resubmit.
        latest_etag, latest = self._snapshot()
        require(etag is None or latest_etag is not None, "S3 disappeared metadata")
        result = self._receipt(latest, intent)
        if result is not None:
            return result
        self._guard(latest, intent)
        raise SyncError("conflict", "S3 metadata publication")

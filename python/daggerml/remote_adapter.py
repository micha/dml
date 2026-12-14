"""Stdlib executable remote adapters (dml-remote-adapter-v1).

One bounded, deadline-controlled binary subprocess per session. Repository
invariants for dumb CAS stores remain in the shared ObjectStoreEndpoint.
"""

from contextlib import contextmanager
import hashlib
import shutil
import subprocess
from threading import Event, Timer

from . import core
from ._sync_outcome import SessionOutcome
from ._sync_files import (MANIFEST_MAX, Files,
                         SyncError, checked_digest, checked_id, checked_name,
                         copy_bytes, decoded, encoded, require)

PROTOCOL = "dml-remote-adapter-v1"
JSON_MAX = 4096
BATCH_JSON_MAX = 64 << 10
BATCH_MAX = 256
METADATA_MAX = 1 << 20
HEADS_JSON_MAX = 10 << 20
LIST_MAX = 128
LIST_JSON_MAX = 1 << 20
CONTINUATION_MAX = 2048
from ._sync_files import CORE_FAILURES as _CORE_FAILURES
_ERRORS = {value.decode("ascii") for value in _CORE_FAILURES} | {
    "unsupported_profile", "protocol_error", "transport_error", "outcome_unknown",
    "write_rejected", "conflict", "read_error"}


class _RemoteError(SyncError):
    """A framed rejection, authoritative only after a clean close and exit."""


def _fields(value, names):
    require(isinstance(value, dict) and value.keys() == set(names), "adapter fields", "protocol_error")


def _integer(value, lower, upper):
    require(type(value) is int and lower <= value <= upper, "adapter bound", "protocol_error")
    return value


class AdapterSession:
    """Raw framed session. Construction performs and validates the handshake."""
    def __init__(self, backend, target, runtime_options=None, timeout=120.0):
        checked_name(backend)  # Never permit a path or a shell token.
        require(isinstance(target, dict) and (runtime_options is None or isinstance(runtime_options, dict)),
                "adapter handshake operands", "invalid_argument")
        require(isinstance(timeout, (int, float)) and not isinstance(timeout, bool)
                and 0 < timeout < float("inf"), "adapter deadline", "invalid_argument")
        executable = shutil.which("dml-remote-" + backend)
        require(executable is not None, "adapter executable", "transport_error")
        self.outcome = SessionOutcome()
        self.closed = False
        self.expired = Event()
        # Allocate the timer before spawning, so even timer construction failure
        # cannot leave an unowned child. Starting it is cleanup-protected below.
        self.deadline = Timer(timeout, self._expire)
        self.deadline.daemon = True
        try:
            self.process = subprocess.Popen([executable], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        except OSError as error:
            raise SyncError("transport_error", "adapter spawn") from error
        try:
            with self.guard():
                self.deadline.start()
                self.caps = self.request("capabilities", protocol=PROTOCOL, backend=backend,
                                         target=target, runtime_options=runtime_options or {})
            self._capabilities(self.caps)
        except BaseException as error:
            if not self.closed:
                cleanup_error = self._cleanup()
                if cleanup_error is not None:
                    error.cleanup_error = cleanup_error
            raise

    def _expire(self):
        self.expired.set()
        try:
            self.process.kill()
        except ProcessLookupError:
            pass

    def _cleanup(self):
        if self.closed:
            return
        self.deadline.cancel()
        if self.process.poll() is None:
            try:
                self.process.kill()
            except ProcessLookupError:
                pass
        cleanup_error = None
        try:
            self.process.wait()
        except (InterruptedError, KeyboardInterrupt) as error:
            cleanup_error = error
            self.outcome.event("cancel" if isinstance(error, KeyboardInterrupt) else "transport")
            self.process.wait()
        if self.deadline.ident is not None:
            self.deadline.join()
        self.closed = True
        for stream in (self.process.stdout, self.process.stdin):
            try:
                stream.close()
            except OSError as error:
                cleanup_error = cleanup_error or error
                self.outcome.event("close_failed")
        self.outcome.finish()
        return cleanup_error

    def _failure(self, error=None):
        return self.outcome.failure("adapter", error, expired=self.expired.is_set())

    @contextmanager
    def guard(self):
        try:
            require(not self.closed and not self.expired.is_set(), "adapter session", "transport_error")
            yield
        except _RemoteError:
            raise
        except (OSError, ValueError, TypeError, UnicodeError, RuntimeError, SyncError, MemoryError, KeyboardInterrupt) as error:
            failure = self._failure(error)
            cleanup_error = self._cleanup()
            if cleanup_error is not None:
                failure.cleanup_error = cleanup_error
            raise failure from error

    @staticmethod
    def _capabilities(caps):
        require(isinstance(caps, dict) and caps.get("mode") in ("repository", "cas-store"),
                "adapter capabilities", "unsupported_profile")
        try:
            core.endpoint_validate_capabilities(caps["mode"], encoded(caps))
        except (core.Error, SyncError) as error:
            raise SyncError("unsupported_profile", "adapter capabilities") from error

    def _write(self, operation, fields):
        limit = (1 << 20) if operation == "prune_receipt" else (256 << 10) if operation in ("select_batch", "publish_batch", "lookup_batch", "recover_select", "publish", "lookup") else BATCH_JSON_MAX if operation in ("has_batch", "head_batch") else JSON_MAX
        data = encoded({"op": operation, **fields}, limit)
        try:
            # Capability request fields are shared by both executable modes;
            # the peer's mode is unknown until its validated first reply.
            kind = "repository" if operation == "capabilities" else self.caps["mode"]
            if kind == "cas-store" and operation == "get" and "range" in fields:
                require("get_range" in self.caps["features"], "adapter ranged GET", "unsupported_profile")
            core.endpoint_validate_request(kind, data)
        except core.Error as error:
            raise SyncError("protocol_error", "adapter request") from error
        frame = data + b"\n"
        self._request_bytes = data
        self.outcome.request(operation)
        self.process.stdin.write(frame)
        self.process.stdin.flush()

    def _reply(self, operation):
        limit = ((1 << 20) if operation in ("inspect_receipt", "staging_inspect") else
                 (256 << 10) if operation in ("select_batch", "publish_batch", "lookup_batch", "recover_select") else
                 LIST_JSON_MAX if operation == "list_page" else
                 HEADS_JSON_MAX if operation in ("list_heads", "list_refs", "list_receipts") else
                 BATCH_JSON_MAX if operation in ("has_batch", "head_batch") else JSON_MAX)
        line = self.process.stdout.readline(limit + 2)
        require(line.endswith(b"\n") and len(line) <= limit + 1, "adapter frame", "protocol_error")
        value = decoded(line[:-1], maximum=limit)
        require(isinstance(value, dict), "adapter canonical JSON", "protocol_error")
        if operation != "capabilities":
            try:
                core.endpoint_validate_reply(self.caps["mode"], self._request_bytes, line[:-1])
            except core.Error as error:
                raise SyncError("protocol_error", "adapter reply") from error
        if value.keys() == {"error"}:
            require(isinstance(value["error"], str) and value["error"] in _ERRORS,
                    "adapter error status", "protocol_error")
            if self.outcome.rejection(value["error"]):
                raise self._failure()
            raise _RemoteError(value["error"], "remote adapter")
        _fields(value, {"ok"})
        self.outcome.reply(value["ok"])
        return value["ok"]

    def request(self, operation, **fields):
        with self.guard():
            self._write(operation, fields)
            return self._reply(operation)

    def upload(self, operation, stream, size, **fields):
        with self.guard():
            self._write(operation, {**fields, "size": size})
            copy_bytes(stream, self.process.stdin, size)
            self.process.stdin.flush()
            return self._reply(operation)

    def download(self, operation, stream, limit, expected_size=None, expected_digest=None, **fields):
        with self.guard():
            result = self.request(operation, **fields)
            _fields(result, {"size", "sha256"} if operation == "get" and "key" in fields else {"size"})
            length = _integer(result["size"], 1, limit)
            require(expected_size is None or length == expected_size, "adapter payload size", "protocol_error")
            if "sha256" in result:
                checked_digest(result["sha256"])
            actual = hashlib.sha256()
            copy_bytes(self.process.stdout, stream, length, actual)
            require((expected_digest is None or actual.hexdigest() == expected_digest)
                    and ("sha256" not in result or actual.hexdigest() == result["sha256"]),
                    "adapter payload checksum", "protocol_error")
            return result

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, traceback):
        if self.closed:
            return False
        failure = cause = None
        cleanup_error = None
        prior_failure = self.outcome.info()["failure"] != "ok"
        try:
            if isinstance(exc, (KeyboardInterrupt, SystemExit, MemoryError)):
                raise self._failure(exc) from exc
            else:
                # A local definite conflict/rejection is authoritative only if
                # the still-live adapter also completes its clean exit. In
                # particular CAS false + nonzero close is outcome_unknown.
                with self.guard():
                    require(self.request("close") is None, "adapter close", "protocol_error")
                    self.process.stdin.close()
                    if self.process.stdout.read(1):
                        self.outcome.event("noise")
                        raise SyncError("protocol_error", "adapter trailing output")
                    self.outcome.event("eof")
                    self.outcome.event("exit_ok" if self.process.wait() == 0 else "exit_failed")
                    if self.expired.is_set():
                        self.outcome.event("timeout")
                    require(self.outcome.info()["failure"] == "ok", "adapter clean exit", "transport_error")
        except (OSError, ValueError, SyncError, MemoryError, KeyboardInterrupt) as error:
            failure, cause = self._failure(error), error
        finally:
            if not self.closed:
                cleanup_error = self._cleanup()
        if failure is not None:
            if cleanup_error is not None:
                failure.cleanup_error = cleanup_error
            raise failure from cause
        if cleanup_error is not None:
            if exc is not None and (prior_failure or not self.outcome.info()["attempted"]):
                exc.cleanup_error = cleanup_error
            else:
                failure = self._failure(cleanup_error)
                failure.cleanup_error = cleanup_error
                raise failure from (exc if exc is not None else cleanup_error)
        return False


class SubprocessRepoEndpoint:
    def __init__(self, session):
        require(session.caps["mode"] == "repository", "adapter mode", "unsupported_profile")
        self.session = session
        self.batch_max = session.caps["limits"]["batch_max"]
        self.features = session.caps["features"]

    def capabilities(self):
        from ._incremental_sync import capabilities
        return capabilities(self.session.caps["identity"], features=self.features)

    def recover_fetch(self, intent):
        from ._incremental_sync import recover_remote_fetch
        return recover_remote_fetch(self, intent)

    def recover_select(self, ref_kind, ref, root, stream_sha256, manifest_sha256, updates=None):
        require("reachable_recovery" in self.features, "adapter reachable recovery", "unsupported_profile")
        checked_digest(stream_sha256)
        checked_digest(manifest_sha256)
        with self.session.guard():
            return self.session.request("recover_select", ref_kind=ref_kind, ref=ref, root=root,
                stream_sha256=stream_sha256, manifest_sha256=manifest_sha256, updates=updates)

    def _maintenance(self, operation, feature, **fields):
        from ._remote_admin import validate_result
        require(feature in self.features, "adapter maintenance privilege", "unsupported_profile")
        with self.session.guard():
            return validate_result(operation, self.session.request(operation, **fields))

    def gc_inspect(self):
        return self._maintenance("gc_inspect", "native_gc")

    def gc_collect(self):
        return self._maintenance("gc_collect", "native_gc")

    def staging_inspect(self):
        return self._maintenance("staging_inspect", "staging_admin")

    def staging_cleanup(self, expected, quiescent=True):
        checked_digest(expected)
        require(quiescent is True, "staging requires quiescence", "invalid_argument")
        return self._maintenance("staging_cleanup", "staging_admin", expected=expected, quiescent=quiescent)

    def select_batch(self, updates):
        from ._atomic_sync import validate_updates
        validate_updates(updates, tracking=True)
        require("atomic_batch" in self.features, "adapter atomic batch", "unsupported_profile")
        with self.session.guard():
            return self.session.request("select_batch", updates=updates)

    def preflight_batch(self, intent):
        from ._atomic_sync import validate_intent
        validate_intent(intent)
        self._typed()
        require("atomic_batch" in self.features, "adapter atomic batch", "unsupported_profile")
        require(not any(row["op"] == "force_put" for row in intent["updates"]) or "force_push" in self.features,
                "adapter force push", "unsupported_profile")
        require(all(row["op"] != "delete" or row["kind"] + "_delete" in self.features
                    for row in intent["updates"]), "adapter typed deletion", "unsupported_profile")

    def _batch(self, operation, intent):
        from ._atomic_sync import result_for
        self.preflight_batch(intent)
        from ._incremental_sync import validate_intent
        intent = validate_intent(intent)
        with self.session.guard():
            result = self.session.request(operation, intent={**intent, "local": None})
            require(result == result_for(intent["updates"]), "adapter batch result", "protocol_error")
            return result

    def lookup_batch(self, intent):
        return self._batch("lookup_batch", intent)

    def publish_batch(self, intent):
        return self._batch("publish_batch", intent)

    def _typed(self):
        require(self.session.caps.get("ref_kinds") == ["head", "tag"],
                "adapter typed refs", "unsupported_profile")

    def _intent(self, intent):
        from ._incremental_sync import validate_intent
        validate_intent(intent)
        if any(row["kind"] == "tag" for row in intent["updates"]):
            self._typed()
        require(not any(row["op"] == "force_put" for row in intent["updates"]) or "force_push" in self.features,
                "adapter force push", "unsupported_profile")

    def set_scope(self, digest):
        checked_digest(digest)

    def preflight(self, intent):
        self._intent(intent)

    def inventory(self, digest):
        with self.session.guard():
            require(self.session.request("inventory", manifest_sha256=checked_digest(digest)) is None,
                    "adapter inventory", "protocol_error")

    def has(self, kind, digest, size=None):
        with self.session.guard():
            result = self.session.request("has", kind=kind, digest=checked_digest(digest), size=size)
            require(type(result) is bool, "adapter has", "protocol_error")
            return result

    def has_batch(self, kind, items):
        require(0 < len(items) <= self.batch_max, "adapter batch bound", "invalid_bounds")
        require("has_batch" in self.features, "adapter batching", "unsupported_profile")
        with self.session.guard():
            result = self.session.request("has_batch", kind=kind,
                                          items=[{"digest": checked_digest(digest), "size": size} for digest, size in items])
            require(isinstance(result, list) and len(result) == len(items)
                    and all(type(value) is bool for value in result), "adapter has_batch", "protocol_error")
            return result

    def put(self, kind, digest, size, stream):
        with self.session.guard():
            _integer(size, 1, Files.limit(kind))
            require(self.session.upload("put", stream, size, kind=kind, digest=checked_digest(digest)) is None,
                    "adapter put", "protocol_error")

    def get(self, kind, digest, stream, size=None):
        return self.session.download("get", stream, Files.limit(kind), size, checked_digest(digest),
                                     kind=kind, digest=digest, size=size)["size"]

    def select(self, ref, root):
        return self._select("select", ref, root)

    def select_tag(self, ref, root):
        self._typed()
        return self._select("select_tag", ref, root)

    def _select(self, operation, ref, root):
        checked_id(root)
        with self.session.guard():
            result = self.session.request(operation, ref=checked_name(ref), root=root)
            _fields(result, {"root", "manifest_sha256", "stream_sha256"})
            require(result["root"] == root, "adapter selection", "protocol_error")
            checked_id(result["root"])
            checked_digest(result["manifest_sha256"])
            checked_digest(result["stream_sha256"])
            return result

    def tip(self, ref):
        return self._tip("tip", ref)

    def tip_tag(self, ref):
        self._typed()
        return self._tip("tip_tag", ref)

    def _tip(self, operation, ref):
        with self.session.guard():
            result = self.session.request(operation, ref=checked_name(ref))
            checked_id(result)
            return result

    def list_heads(self):
        require("list_heads" in self.session.caps["features"], "adapter list_heads", "unsupported_profile")
        with self.session.guard():
            result = self.session.request("list_heads")
            require(isinstance(result, dict), "adapter list_heads", "protocol_error")
            for name, tip in result.items():
                checked_name(name)
                checked_id(tip)
            return dict(sorted(result.items()))

    def list_refs(self):
        self._typed()
        with self.session.guard():
            result = self.session.request("list_refs")
            _fields(result, {"heads", "tags"})
            for group in result.values():
                require(isinstance(group, dict), "adapter typed listing", "protocol_error")
                for name, tip in group.items():
                    checked_name(name)
                    checked_id(tip)
            return {kind: dict(sorted(group.items())) for kind, group in result.items()}

    def delete_head(self, ref, expected):
        return self._delete_ref("head", ref, expected)

    def delete_tag(self, ref, expected):
        self._typed()
        return self._delete_ref("tag", ref, expected)

    def _delete_ref(self, kind, ref, expected):
        checked_name(ref)
        checked_id(expected)
        require(kind + "_delete" in self.session.caps["features"], "adapter ref deletion", "unsupported_profile")
        with self.session.guard():
            require(self.session.request("delete_" + kind, ref=ref, expected=expected) is None,
                    "adapter ref deletion", "protocol_error")

    def list_receipts(self):
        from ._push_receipts import validate_listing
        require("push_receipts" in self.session.caps["features"], "adapter receipts", "unsupported_profile")
        with self.session.guard():
            return validate_listing(self.session.request("list_receipts"))

    def inspect_receipt(self, operation_id):
        from ._push_receipts import validate_inspection
        require("push_receipts" in self.session.caps["features"], "adapter receipts", "unsupported_profile")
        with self.session.guard():
            result = validate_inspection(self.session.request("inspect_receipt", operation_id=checked_name(operation_id)))
            require(result["operation_id"] == operation_id, "adapter receipt ID", "protocol_error")
            return result

    def prune_receipt(self, operation_id, token):
        from ._push_receipts import token_bytes
        token_bytes(token)
        require("push_receipts" in self.session.caps["features"], "adapter receipts", "unsupported_profile")
        with self.session.guard():
            require(self.session.request("prune_receipt", operation_id=checked_name(operation_id), token=token) is None,
                    "adapter receipt prune", "protocol_error")

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        cutoff = epoch(cutoff)
        require("receipt_expiry" in self.features, "adapter receipt expiry", "unsupported_profile")
        with self.session.guard():
            result = self.session.request("prune_receipts_older_than", cutoff=cutoff)
            require(type(result) is int and result >= 0, "adapter receipt prune count", "protocol_error")
            return result

    def _publication(self, operation, intent):
        self._intent(intent)
        from ._incremental_sync import validate_intent
        intent = validate_intent(intent)
        with self.session.guard():
            result = self.session.request(operation, intent={**intent, "local": None})
            require(len(intent["updates"]) == 1 and result == intent["updates"][0]["target"],
                    "adapter publication root", "protocol_error")
            return result

    def publish(self, intent):
        return self._publication("publish", intent)

    def lookup(self, intent):
        return self._publication("lookup", intent)


class SubprocessBlobStore:
    def __init__(self, session):
        require(session.caps["mode"] == "cas-store", "adapter mode", "unsupported_profile")
        self.session = session
        self.identity = session.caps["identity"]
        self.batch_max = session.caps["limits"]["batch_max"]
        self.gc_supported = {"list_page", "delete_object"} <= set(session.caps["features"])

    @staticmethod
    def _continuation(value):
        require(value is None or (isinstance(value, str) and 0 < len(value) <= CONTINUATION_MAX
                and all(0x21 <= ord(ch) <= 0x7e for ch in value)),
                "adapter listing continuation", "protocol_error")
        return value

    def list_page(self, continuation=None, limit=LIST_MAX):
        require("list_page" in self.session.caps["features"], "adapter listing", "unsupported_profile")
        self._continuation(continuation)
        _integer(limit, 1, LIST_MAX)
        with self.session.guard():
            result = self.session.request("list_page", continuation=continuation, limit=limit)
            _fields(result, {"objects", "continuation"})
            rows = result["objects"]
            require(isinstance(rows, list) and len(rows) <= limit, "adapter listing bound", "protocol_error")
            previous = None
            for row in rows:
                _fields(row, {"key", "size"})
                key = row["key"]
                require(isinstance(key, str) and 0 < len(key.encode("utf-8")) <= 1024 and "\0" not in key,
                        "adapter listed key", "protocol_error")
                binary = key.encode("utf-8")
                require(previous is None or previous < binary, "adapter listing order", "protocol_error")
                previous = binary
                _integer(row["size"], 0, (1 << 63) - 1)
            cursor = self._continuation(result["continuation"])
            require(cursor is None or (rows and cursor != continuation), "adapter listing progress", "protocol_error")
            return result

    def delete_object(self, key):
        require("delete_object" in self.session.caps["features"], "adapter deletion", "unsupported_profile")
        require(isinstance(key, str) and key.count("/") == 1 and key.split("/")[0] in ("pieces", "manifests"),
                "adapter deletion key", "invalid_argument")
        checked_digest(key.split("/")[1])
        with self.session.guard():
            require(self.session.request("delete_object", key=key) is None,
                    "adapter deletion acknowledgement", "protocol_error")

    @staticmethod
    def _head(result):
        require(isinstance(result, dict) and type(result.get("exists")) is bool, "adapter HEAD", "protocol_error")
        _fields(result, {"exists", "size", "sha256"} if result["exists"] else {"exists"})
        if not result["exists"]:
            return None
        _integer(result["size"], 1, MANIFEST_MAX)
        checked_digest(result["sha256"])
        return {key: result[key] for key in ("size", "sha256")}

    def head(self, key):
        with self.session.guard():
            return self._head(self.session.request("head", key=key))

    def head_batch(self, keys):
        require(0 < len(keys) <= self.batch_max, "adapter HEAD batch bound", "invalid_bounds")
        require("head_batch" in self.session.caps["features"], "adapter HEAD batching", "unsupported_profile")
        with self.session.guard():
            result = self.session.request("head_batch", keys=keys)
            require(isinstance(result, list) and len(result) == len(keys), "adapter HEAD batch shape", "protocol_error")
            return [self._head(value) for value in result]

    def get(self, key, stream, limit, *, range=None):
        fields = {"key": key}
        length = None
        if range is not None:
            require("get_range" in self.session.caps["features"], "adapter ranged GET", "unsupported_profile")
            require(isinstance(range, (list, tuple)) and len(range) == 2
                    and all(type(value) is int and 0 <= value < (1 << 64) for value in range)
                    and range[0] <= range[1] and range[1] - range[0] < MANIFEST_MAX,
                    "adapter byte range", "invalid_bounds")
            fields["range"] = list(range)
            length = range[1] - range[0] + 1
        return self.session.download("get", stream, limit, expected_size=length, **fields)

    def put_immutable(self, key, size, digest, stream):
        with self.session.guard():
            result = self.session.upload("put_immutable", stream, size, key=key, sha256=digest)
            _fields(result, {"created"})
            require(type(result["created"]) is bool, "adapter immutable put", "protocol_error")
            return result["created"]

    def get_metadata(self):
        from io import BytesIO
        with self.session.guard():
            result = self.session.request("get_metadata")
            require(isinstance(result, dict) and type(result.get("exists")) is bool,
                    "adapter metadata", "protocol_error")
            _fields(result, {"exists", "etag", "size"} if result["exists"] else {"exists"})
            if not result["exists"]:
                return None, None
            length = _integer(result["size"], 1, METADATA_MAX)
            require(isinstance(result["etag"], str), "adapter ETag", "protocol_error")
            body = BytesIO()
            copy_bytes(self.session.process.stdout, body, length)
            return result["etag"], body.getvalue()

    def cas_metadata(self, etag, data):
        from io import BytesIO
        with self.session.guard():
            _integer(len(data), 1, METADATA_MAX)
            result = self.session.upload("cas_metadata", BytesIO(data), len(data), expected_etag=etag)
            _fields(result, {"published"})
            require(type(result["published"]) is bool, "adapter metadata CAS", "protocol_error")
            return result["published"]


@contextmanager
def open_adapter(backend, target, runtime_options=None, timeout=120.0, map_size=None,
                 cache=None, manifest_cache=None):
    from ._object_store import ObjectStoreEndpoint
    from ._sync_files import MAP_SIZE
    with AdapterSession(backend, target, runtime_options, timeout) as session:
        if session.caps["mode"] == "repository":
            require(manifest_cache is None, "manifest cache requires CAS store", "invalid_argument")
            yield SubprocessRepoEndpoint(session)
        else:
            yield ObjectStoreEndpoint(SubprocessBlobStore(session), {"backend": backend, **target},
                                      MAP_SIZE if map_size is None else map_size, cache, manifest_cache)

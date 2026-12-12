"""Additive typed-inventory framing over the restricted incremental SSH token."""

import os
import sys

from daggerml import core
from ._sync_files import JSON_MAX, Files, SyncError, checked_digest, checked_name, checked_id, encoded, require
from ._sync_ssh import SSHEndpoint as FullEndpoint, read_message, write_message, _fields
from ._incremental_sync import COMMAND, PROFILE, LocalEndpoint, validate_intent, check_capabilities

BATCH_JSON_MAX = 64 << 10
HEADS_JSON_MAX = 10 << 20
ATOMIC_JSON_MAX = 256 << 10
ADMIN_JSON_MAX = 1 << 20


def serve(path, map_size, *, receipt_ttl_seconds=0, allow_gc=False, allow_staging_cleanup=False):
    require(os.environ.get("SSH_ORIGINAL_COMMAND") == COMMAND, "server restricted command", "invalid_argument")
    remote = LocalEndpoint(path, map_size, receipt_ttl_seconds=receipt_ttl_seconds)
    source, output = sys.stdin.buffer, sys.stdout.buffer
    features = ["has_batch", "list_heads", "push_receipts", "head_delete", "tag_delete",
                "force_push", "receipt_expiry", "atomic_batch", "reachable_recovery"]
    if allow_gc:
        features.append("native_gc")
    if allow_staging_cleanup:
        features.append("staging_admin")
    negotiated = False
    while True:
        try:
            request = read_message(source, ADMIN_JSON_MAX,
                                   limit_for=lambda value: ADMIN_JSON_MAX if value.get("op") == "prune_receipt" else
                                   ATOMIC_JSON_MAX if value.get("op") in ("select_batch", "publish_batch", "lookup_batch", "recover_select", "publish", "lookup") else
                                   BATCH_JSON_MAX if value.get("op") == "has_batch" else JSON_MAX)
            operation = request.get("op")
            if operation == "capabilities":
                _fields(request, "profile")
                require(request["profile"] == PROFILE, "SSH profile", "unsupported_profile")
                result = {**remote.capabilities(), "features": features, "batch_max": 256}
                negotiated = True
            else:
                require(negotiated, "SSH negotiation", "unsupported_profile")
                if operation == "close":
                    _fields(request)
                    write_message(output, {"ok": None})
                    return
                if operation in ("has", "put", "get"):
                    _fields(request, "kind", "digest", "size", "scope")
                    require(request["scope"] is None, "SSH global inventory scope", "protocol_error")
                    kind, digest, size = request["kind"], request["digest"], request["size"]
                    remote.scoped_files(kind).path(kind, digest)
                    require(size is None or (type(size) is int and 0 < size <= Files.limit(kind)),
                            "SSH payload length", "invalid_bounds")
                    if operation == "has":
                        result = remote.has(kind, digest, size)
                    elif operation == "put":
                        require(size is not None, "SSH put length", "invalid_bounds")
                        remote.put(kind, digest, size, source)
                        result = None
                    else:
                        require(remote.has(kind, digest, size), "SSH missing file")
                        length = remote.scoped_files(kind).path(kind, digest).stat().st_size
                        write_message(output, {"ok": {"size": length}})
                        remote.get(kind, digest, output, size)
                        output.flush()
                        continue
                elif operation == "has_batch":
                    _fields(request, "kind", "items")
                    items = request["items"]
                    require(isinstance(items, list) and 0 < len(items) <= 256, "SSH batch", "protocol_error")
                    for item in items:
                        require(isinstance(item, dict) and item.keys() == {"digest", "size"},
                                "SSH batch item", "protocol_error")
                    result = remote.has_batch(request["kind"], [(item["digest"], item["size"]) for item in items])
                elif operation in ("list_heads", "list_refs"):
                    _fields(request)
                    result = getattr(remote, operation)()
                elif operation in ("delete_head", "delete_tag"):
                    _fields(request, "ref", "expected")
                    result = getattr(remote, operation)(request["ref"], request["expected"])
                elif operation == "list_receipts":
                    _fields(request)
                    result = remote.list_receipts()
                elif operation == "inspect_receipt":
                    _fields(request, "operation_id")
                    result = remote.inspect_receipt(request["operation_id"])
                elif operation == "prune_receipt":
                    _fields(request, "operation_id", "token")
                    result = remote.prune_receipt(request["operation_id"], request["token"])
                elif operation == "prune_receipts_older_than":
                    _fields(request, "cutoff")
                    result = remote.prune_receipts_older_than(request["cutoff"])
                elif operation == "inventory":
                    _fields(request, "manifest_sha256")
                    remote.inventory(checked_digest(request["manifest_sha256"]))
                    result = None
                elif operation == "recover_select":
                    _fields(request, "ref_kind", "ref", "root", "stream_sha256", "manifest_sha256", "updates")
                    result = remote.recover_select(request["ref_kind"], request["ref"], request["root"],
                        request["stream_sha256"], request["manifest_sha256"], updates=request["updates"])
                elif operation in ("gc_inspect", "gc_collect"):
                    _fields(request)
                    require(allow_gc, "SSH native GC privilege", "unsupported_profile")
                    result = getattr(remote, operation)()
                elif operation == "staging_inspect":
                    _fields(request)
                    require(allow_staging_cleanup, "SSH staging privilege", "unsupported_profile")
                    result = remote.staging_inspect()
                elif operation == "staging_cleanup":
                    _fields(request, "expected", "quiescent")
                    require(allow_staging_cleanup, "SSH staging privilege", "unsupported_profile")
                    require(type(request["quiescent"]) is bool, "SSH quiescence", "invalid_argument")
                    result = remote.staging_cleanup(request["expected"], request["quiescent"])
                elif operation == "select_batch":
                    _fields(request, "updates")
                    result = remote.select_batch(request["updates"])
                elif operation in ("publish_batch", "lookup_batch"):
                    _fields(request, "intent")
                    result = getattr(remote, operation)(request["intent"])
                elif operation in ("publish", "lookup"):
                    _fields(request, "intent")
                    validate_intent(request["intent"])
                    result = getattr(remote, operation)(request["intent"])
                elif operation in ("select", "select_tag"):
                    _fields(request, "ref", "root")
                    result = getattr(remote, operation)(request["ref"], request["root"])
                elif operation in ("tip", "tip_tag"):
                    _fields(request, "ref")
                    result = getattr(remote, operation)(request["ref"])
                else:
                    raise SyncError("protocol_error", "SSH operation")
            maximum = ADMIN_JSON_MAX if operation in ("inspect_receipt", "staging_inspect") else ATOMIC_JSON_MAX if operation in ("select_batch", "publish_batch", "lookup_batch", "recover_select") else BATCH_JSON_MAX if operation == "has_batch" else JSON_MAX
            if operation in ("list_heads", "list_refs", "list_receipts"):
                maximum = HEADS_JSON_MAX
            require(len(encoded({"ok": result})) <= maximum, "SSH result bound", "invalid_bounds")
            write_message(output, {"ok": result}, maximum)
        except core.Error as error:
            write_message(output, {"error": error.args[0], "terminal": False})
        except SyncError as error:
            write_message(output, {"error": error.status, "terminal": True})
            return
        except (OSError, ValueError, UnicodeError):
            write_message(output, {"error": "storage_error", "terminal": True})
            return


class SSHEndpoint(FullEndpoint):
    def __init__(self, host, config, timeout, ssh_command=("ssh",)):
        super().__init__(host, config, timeout, ssh_command, command=COMMAND)

    def capabilities(self):
        result = self.request("capabilities", profile=PROFILE)
        self.features, self.batch_max = [], 256
        if isinstance(result, dict) and "features" in result:
            result = dict(result)
            self.features = result.pop("features")
            self.batch_max = result.pop("batch_max", None)
            require(isinstance(self.features, list) and all(isinstance(item, str) for item in self.features)
                    and len(set(self.features)) == len(self.features)
                    and set(self.features) <= {"has_batch", "list_heads", "push_receipts", "head_delete", "tag_delete", "force_push", "receipt_expiry", "atomic_batch", "reachable_recovery", "native_gc", "staging_admin"}
                    and type(self.batch_max) is int and 0 < self.batch_max <= 256,
                    "SSH optional capabilities", "unsupported_profile")
        self.typed_refs = isinstance(result, dict) and result.get("ref_kinds") == ["head", "tag"]
        return check_capabilities(result)

    def recover_fetch(self, intent):
        from ._incremental_sync import recover_remote_fetch
        return recover_remote_fetch(self, intent)

    def recover_select(self, ref_kind, ref, root, stream_sha256, manifest_sha256, updates=None):
        require("reachable_recovery" in getattr(self, "features", ()),
                "SSH reachable recovery", "unsupported_profile")
        checked_digest(stream_sha256)
        checked_digest(manifest_sha256)
        try:
            write_message(self.process.stdin, {"op": "recover_select", "ref_kind": ref_kind,
                "ref": ref, "root": root, "stream_sha256": stream_sha256,
                "manifest_sha256": manifest_sha256, "updates": updates}, ATOMIC_JSON_MAX)
            return self._reply(ATOMIC_JSON_MAX)
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def _maintenance(self, operation, feature, **fields):
        from ._remote_admin import validate_result
        require(feature in getattr(self, "features", ()), "SSH maintenance privilege", "unsupported_profile")
        if operation in ("gc_collect", "staging_cleanup"):
            self.publication_attempted = True
        try:
            result = self.request(operation, reply_max=ADMIN_JSON_MAX if operation == "staging_inspect" else JSON_MAX,
                                  **fields)
            return validate_result(operation, result)
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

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

    def _batch_request(self, operation, **fields):
        require("atomic_batch" in getattr(self, "features", ()), "SSH atomic batch", "unsupported_profile")
        if "intent" in fields:
            fields = {**fields, "intent": {**validate_intent(fields["intent"]), "local": None}}
        if operation == "publish_batch":
            self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": operation, **fields}, ATOMIC_JSON_MAX)
            result = self._reply(ATOMIC_JSON_MAX)
            if operation != "select_batch":
                from ._atomic_sync import result_for
                require(result == result_for(fields["intent"]["updates"]), "SSH batch result", "protocol_error")
            return result
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def select_batch(self, updates):
        from ._atomic_sync import validate_updates
        validate_updates(updates, tracking=True)
        return self._batch_request("select_batch", updates=updates)

    def preflight_batch(self, intent):
        validate_intent(intent)
        require("atomic_batch" in getattr(self, "features", ()), "SSH atomic batch", "unsupported_profile")
        require(not any(row["op"] == "force_put" for row in intent["updates"]) or "force_push" in self.features,
                "SSH force push", "unsupported_profile")

    def lookup_batch(self, intent):
        self.preflight_batch(intent)
        return self._batch_request("lookup_batch", intent=intent)

    def publish_batch(self, intent):
        self.preflight_batch(intent)
        return self._batch_request("publish_batch", intent=intent)

    def tip_tag(self, ref):
        require(getattr(self, "typed_refs", False), "SSH tag support", "unsupported_profile")
        result = self.request("tip_tag", ref=checked_name(ref))
        try:
            checked_id(result)
        except SyncError as error:
            raise self._unknown(error) from error
        return result

    def select_tag(self, ref, root):
        require(getattr(self, "typed_refs", False), "SSH tag support", "unsupported_profile")
        checked_id(root)
        result = self.request("select_tag", ref=checked_name(ref), root=root)
        try:
            require(isinstance(result, dict) and result.keys() == {"manifest_sha256", "root", "stream_sha256"}
                    and result["root"] == root, "SSH tag selection", "protocol_error")
            checked_digest(result["manifest_sha256"])
            checked_digest(result["stream_sha256"])
            checked_id(result["root"])
        except SyncError as error:
            raise self._unknown(error) from error
        return result

    def list_refs(self):
        require(getattr(self, "typed_refs", False), "SSH typed refs", "unsupported_profile")
        result = self.request("list_refs", reply_max=HEADS_JSON_MAX)
        require(isinstance(result, dict) and result.keys() == {"heads", "tags"}, "SSH typed refs", "protocol_error")
        for kind, refs in result.items():
            require(isinstance(refs, dict), "SSH typed refs", "protocol_error")
            for name, tip in refs.items():
                checked_name(name)
                checked_id(tip)
            result[kind] = dict(sorted(refs.items()))
        return result

    def has_batch(self, kind, items):
        require(0 < len(items) <= getattr(self, "batch_max", 256), "SSH batch bound", "invalid_bounds")
        if "has_batch" not in getattr(self, "features", []):
            return [self.has(kind, digest, size) for digest, size in items]
        try:
            write_message(self.process.stdin, {"op": "has_batch", "kind": kind,
                          "items": [{"digest": digest, "size": size} for digest, size in items]}, BATCH_JSON_MAX)
            result = self._reply(BATCH_JSON_MAX)
            require(isinstance(result, list) and len(result) == len(items)
                    and all(type(value) is bool for value in result), "SSH batch reply", "protocol_error")
            return result
        except (OSError, ValueError, SyncError) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def list_heads(self):
        require("list_heads" in getattr(self, "features", []), "SSH list_heads", "unsupported_profile")
        result = self.request("list_heads", reply_max=HEADS_JSON_MAX)
        require(isinstance(result, dict), "SSH heads", "protocol_error")
        for name, tip in result.items():
            checked_name(name)
            checked_id(tip)
        return dict(sorted(result.items()))

    def delete_head(self, ref, expected):
        return self._delete_ref("head", ref, expected)

    def delete_tag(self, ref, expected):
        require(getattr(self, "typed_refs", False), "SSH tag support", "unsupported_profile")
        return self._delete_ref("tag", ref, expected)

    def _delete_ref(self, kind, ref, expected):
        checked_name(ref)
        checked_id(expected)
        require(kind + "_delete" in getattr(self, "features", []), "SSH ref deletion", "unsupported_profile")
        # Sticky before the first write, including partial headers and close.
        self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": "delete_" + kind, "ref": ref, "expected": expected})
            require(self._reply() is None, "SSH ref deletion", "protocol_error")
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError) and error.status != "protocol_error":
                raise
            raise self._unknown(error) from error

    def list_receipts(self):
        from ._push_receipts import validate_listing
        require("push_receipts" in getattr(self, "features", []), "SSH receipts", "unsupported_profile")
        try:
            return validate_listing(self.request("list_receipts", reply_max=HEADS_JSON_MAX))
        except SyncError as error:
            if error.status in ("protocol_error", "invalid_argument", "integrity_error"):
                raise self._unknown(error) from error
            raise

    def inspect_receipt(self, operation_id):
        from ._push_receipts import validate_inspection
        require("push_receipts" in getattr(self, "features", []), "SSH receipts", "unsupported_profile")
        result = self.request("inspect_receipt", reply_max=ADMIN_JSON_MAX, operation_id=checked_name(operation_id))
        try:
            validate_inspection(result)
            require(result["operation_id"] == operation_id, "SSH receipt ID", "protocol_error")
            return result
        except SyncError as error:
            raise self._unknown(error) from error

    def prune_receipt(self, operation_id, token):
        from ._push_receipts import token_bytes
        token_bytes(token)
        checked_name(operation_id)
        require("push_receipts" in getattr(self, "features", []), "SSH receipts", "unsupported_profile")
        # Sticky before the first byte: EOF, malformed reply, or failed close
        # after a possibly committed delete is outcome_unknown, never retried.
        self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": "prune_receipt", "operation_id": operation_id,
                                              "token": token}, ADMIN_JSON_MAX)
            require(self._reply() is None, "SSH receipt prune", "protocol_error")
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def prune_receipts_older_than(self, cutoff):
        from ._push_receipts import epoch
        cutoff = epoch(cutoff)
        require("receipt_expiry" in getattr(self, "features", []), "SSH receipt expiry", "unsupported_profile")
        self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": "prune_receipts_older_than", "cutoff": cutoff})
            removed = self._reply()
            require(type(removed) is int and removed >= 0, "SSH receipt prune count", "protocol_error")
            return removed
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def set_scope(self, stream_hash):
        checked_digest(stream_hash)
        self.scope = None

    def preflight(self, intent):
        validate_intent(intent)
        require(not any(row["kind"] == "tag" for row in intent["updates"]) or getattr(self, "typed_refs", False),
                "SSH tag support", "unsupported_profile")
        require(not any(row["op"] == "force_put" for row in intent["updates"]) or "force_push" in getattr(self, "features", []),
                "SSH force push", "unsupported_profile")

    def _publication(self, verb, intent):
        intent = validate_intent(intent)
        self.preflight(intent)
        require(len(intent["updates"]) == 1, "scalar publication", "invalid_argument")
        if verb == "publish":
            self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": verb, "intent": {**intent, "local": None}}, ATOMIC_JSON_MAX)
            result = self._reply()
            if result != intent["updates"][0]["target"]:
                raise self._unknown(None)
            return result
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            from ._sync_ssh import _RemoteError
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def lookup(self, intent):
        return self._publication("lookup", intent)

    def publish(self, intent):
        return self._publication("publish", intent)

    def inventory(self, digest):
        require(self.request("inventory", manifest_sha256=checked_digest(digest)) is None,
                "SSH inventory reply", "protocol_error")

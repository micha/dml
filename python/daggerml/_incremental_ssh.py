"""Additive typed-inventory framing over the restricted incremental SSH token."""

import os
import sys

from daggerml import core
from ._sync_files import JSON_MAX, SyncError, checked_digest, checked_name, checked_id, encoded, require
from ._sync_ssh import SSHEndpoint as FullEndpoint, read_message, write_message, _ERRORS
from ._incremental_sync import COMMAND, PROFILE, validate_intent, check_capabilities

BATCH_JSON_MAX = 64 << 10
HEADS_JSON_MAX = 10 << 20
ATOMIC_JSON_MAX = 256 << 10
ADMIN_JSON_MAX = 1 << 20


def serve(path, map_size, *, receipt_ttl_seconds=0, allow_gc=False, allow_staging_cleanup=False):
    """Restricted framing/process/grants shell; C owns every endpoint operation."""
    require(os.environ.get("SSH_ORIGINAL_COMMAND") == COMMAND, "server restricted command", "invalid_argument")
    grants = 31 | (32 if allow_gc else 0) | (64 if allow_staging_cleanup else 0)
    handle = core.endpoint_open(path, map_size, grants, receipt_ttl_seconds)
    source, output = sys.stdin.buffer, sys.stdout.buffer
    try:
        while True:
            try:
                request = read_message(source, ADMIN_JSON_MAX,
                    limit_for=lambda value: ADMIN_JSON_MAX if value.get("op") == "prune_receipt" else
                    ATOMIC_JSON_MAX if value.get("op") in ("select_batch", "publish_batch", "lookup_batch", "recover_select", "publish", "lookup") else
                    BATCH_JSON_MAX if value.get("op") == "has_batch" else JSON_MAX)
                action, data, size = core.endpoint_request(handle, encoded(request))
                while action not in ("done", "close"):
                    if action == "read":
                        event = source.read(size)
                    else:
                        output.write(data + b"\n" if action == "reply" else data)
                        output.flush()
                        event = b""
                    action, data, size = core.endpoint_advance(handle, event)
                if action == "close":
                    return
            except core.Error as error:
                cause = getattr(error, "cause", "ok")
                status = cause if cause != "ok" else {"conflict": "invalid_state", "permission_denied": "storage_error"}.get(error.args[0], error.args[0])
                if status not in _ERRORS:
                    status = "storage_error"
                terminal = error.args[0] in ("invalid_argument", "invalid_bounds", "unsupported_profile", "protocol_error") or getattr(error, "stage", "") == "export.selection"
                write_message(output, {"error": status, "terminal": terminal})
                if terminal:
                    return
            except SyncError as error:
                write_message(output, {"error": error.status, "terminal": True})
                return
            except (OSError, ValueError, UnicodeError):
                write_message(output, {"error": "storage_error", "terminal": True})
                return
    finally:
        core.endpoint_close(handle)


class SSHEndpoint(FullEndpoint):
    def __init__(self, host, config, timeout, ssh_command=("ssh",)):
        super().__init__(host, config, timeout, ssh_command, command=COMMAND)

    def capabilities(self):
        result = self.request("capabilities", profile=PROFILE)
        check_capabilities(result)
        self.features, self.batch_max = result["features"], result["batch_max"]
        self.typed_refs = True
        return result

    def recover_fetch(self, intent):
        from ._incremental_sync import recover_remote_fetch
        return recover_remote_fetch(self, intent)

    def recover_select(self, ref_kind, ref, root, stream_sha256, manifest_sha256, updates=None):
        require("reachable_recovery" in getattr(self, "features", ()),
                "SSH reachable recovery", "unsupported_profile")
        checked_digest(stream_sha256)
        checked_digest(manifest_sha256)
        try:
            self._write_message({"op": "recover_select", "ref_kind": ref_kind,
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
            self._write_message({"op": operation, **fields}, ATOMIC_JSON_MAX)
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
        require(all(row["op"] != "delete" or row["kind"] + "_delete" in self.features for row in intent["updates"]),
                "SSH deletion privilege", "unsupported_profile")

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
        require("has_batch" in getattr(self, "features", ()), "SSH mandatory batching", "unsupported_profile")
        try:
            self._write_message({"op": "has_batch", "kind": kind,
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
            self._write_message({"op": "delete_" + kind, "ref": ref, "expected": expected})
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
            self._write_message({"op": "prune_receipt", "operation_id": operation_id,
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
            self._write_message({"op": "prune_receipts_older_than", "cutoff": cutoff})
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
            self._write_message({"op": verb, "intent": {**intent, "local": None}}, ATOMIC_JSON_MAX)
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

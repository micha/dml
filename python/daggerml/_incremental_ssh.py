"""Additive typed-inventory framing over the restricted incremental SSH token."""

import os
import sys

from daggerml import core
from ._sync_files import JSON_MAX, Files, SyncError, checked_digest, checked_name, checked_id, encoded, require
from ._sync_ssh import SSHEndpoint as FullEndpoint, read_message, write_message, _fields
from ._incremental_sync import COMMAND, PROFILE, LocalEndpoint, validate_intent, check_capabilities

BATCH_JSON_MAX = 64 << 10
HEADS_JSON_MAX = 10 << 20


def serve(path, map_size):
    require(os.environ.get("SSH_ORIGINAL_COMMAND") == COMMAND, "server restricted command", "invalid_argument")
    remote = LocalEndpoint(path, map_size)
    source, output = sys.stdin.buffer, sys.stdout.buffer
    negotiated = False
    while True:
        try:
            request = read_message(source, BATCH_JSON_MAX,
                                   limit_for=lambda value: BATCH_JSON_MAX if value.get("op") == "has_batch" else JSON_MAX)
            operation = request.get("op")
            if operation == "capabilities":
                _fields(request, "profile")
                require(request["profile"] == PROFILE, "SSH profile", "unsupported_profile")
                result = {**remote.capabilities(), "features": ["has_batch", "list_heads"], "batch_max": 256}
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
                elif operation == "list_heads":
                    _fields(request)
                    result = remote.list_heads()
                elif operation == "inventory":
                    _fields(request, "manifest_sha256")
                    remote.inventory(checked_digest(request["manifest_sha256"]))
                    result = None
                elif operation in ("publish", "lookup"):
                    _fields(request, "intent")
                    validate_intent(request["intent"])
                    result = getattr(remote, operation)(request["intent"])
                elif operation == "select":
                    _fields(request, "ref", "root")
                    result = remote.select(request["ref"], request["root"])
                elif operation == "tip":
                    _fields(request, "ref")
                    result = remote.tip(request["ref"])
                else:
                    raise SyncError("protocol_error", "SSH operation")
            maximum = BATCH_JSON_MAX if operation == "has_batch" else JSON_MAX
            if operation == "list_heads":
                maximum = HEADS_JSON_MAX
                require(len(encoded({"ok": result})) <= maximum, "SSH head list", "invalid_bounds")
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
                    and set(self.features) <= {"has_batch", "list_heads"}
                    and type(self.batch_max) is int and 0 < self.batch_max <= 256,
                    "SSH optional capabilities", "unsupported_profile")
        return check_capabilities(result)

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
            raise self._unknown(error) from error

    def list_heads(self):
        require("list_heads" in getattr(self, "features", []), "SSH list_heads", "unsupported_profile")
        result = self.request("list_heads", reply_max=HEADS_JSON_MAX)
        require(isinstance(result, dict), "SSH heads", "protocol_error")
        for name, tip in result.items():
            checked_name(name)
            checked_id(tip)
        return dict(sorted(result.items()))

    def set_scope(self, stream_hash):
        checked_digest(stream_hash)
        self.scope = None

    def preflight(self, intent):
        validate_intent(intent)

    def inventory(self, digest):
        require(self.request("inventory", manifest_sha256=checked_digest(digest)) is None,
                "SSH inventory reply", "protocol_error")

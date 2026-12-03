"""Additive typed-inventory framing over the restricted incremental SSH token."""

import os
import sys

from daggerml import core
from ._sync_files import Files, SyncError, checked_digest, require
from ._sync_ssh import SSHEndpoint as FullEndpoint, read_message, write_message, _fields
from .incremental_sync import COMMAND, PROFILE, LocalEndpoint, validate_intent


def serve(path, map_size):
    require(os.environ.get("SSH_ORIGINAL_COMMAND") == COMMAND, "server restricted command", "invalid_argument")
    remote = LocalEndpoint(path, map_size)
    source, output = sys.stdin.buffer, sys.stdout.buffer
    negotiated = False
    while True:
        try:
            request = read_message(source)
            operation = request.get("op")
            if operation == "capabilities":
                _fields(request, "profile")
                require(request["profile"] == PROFILE, "SSH profile", "unsupported_profile")
                result = remote.capabilities()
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
            write_message(output, {"ok": result})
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
        return self.request("capabilities", profile=PROFILE)

    def set_scope(self, stream_hash):
        checked_digest(stream_hash)
        self.scope = None

    def preflight(self, intent):
        validate_intent(intent)

    def inventory(self, digest):
        require(self.request("inventory", manifest_sha256=checked_digest(digest)) is None,
                "SSH inventory reply", "protocol_error")

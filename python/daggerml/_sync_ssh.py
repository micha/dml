"""Interactive, bounded full-sync-v1 framing over a restricted OpenSSH session."""

import os
import subprocess
import sys
from threading import Event, Timer

from daggerml import core
from ._sync_files import (JSON_MAX, Files, SyncError, checked_digest, copy_bytes, decoded, encoded,
                         file_hash, require, checked_id)
from .full_sync import COMMAND, LocalEndpoint, validate_intent


from .ssh_transfer import _CORE_FAILURES
_ERRORS = {value.decode("ascii") for value in _CORE_FAILURES} | {"unsupported_profile", "protocol_error"}


class _RemoteError(SyncError):
    pass


def read_message(stream, maximum=JSON_MAX, *, limit_for=None):
    line = stream.readline(maximum + 2)
    require(line.endswith(b"\n") and len(line) <= maximum + 1, "SSH frame", "protocol_error")
    value = decoded(line[:-1])
    require(isinstance(value, dict), "SSH frame", "protocol_error")
    if limit_for is not None:
        require(len(line) <= limit_for(value) + 1, "SSH operation frame", "protocol_error")
    return value


def write_message(stream, value, maximum=JSON_MAX):
    data = encoded(value)
    require(len(data) <= maximum, "SSH frame", "protocol_error")
    stream.write(data + b"\n")
    stream.flush()


def _fields(message, *keys):
    require(message.keys() == {"op", *keys}, "SSH request fields", "protocol_error")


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
                from ._sync_files import PROFILE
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
                    kind, digest, size = request["kind"], request["digest"], request["size"]
                    if kind == "pieces":
                        remote.set_scope(request["scope"])
                    else:
                        require(request["scope"] is None, "SSH manifest scope", "protocol_error")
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
                        path = remote.scoped_files(kind).path(kind, digest)
                        length = path.stat().st_size
                        write_message(output, {"ok": {"size": length}})
                        remote.get(kind, digest, output, size)
                        output.flush()
                        continue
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
            # A native rejection is authoritative only after clean SSH exit.
            write_message(output, {"error": error.args[0], "terminal": False})
        except SyncError as error:
            write_message(output, {"error": error.status, "terminal": True})
            return
        except (OSError, ValueError, UnicodeError):
            write_message(output, {"error": "storage_error", "terminal": True})
            return


class SSHEndpoint:
    def __init__(self, host, config, timeout, ssh_command=("ssh",), command=COMMAND):
        ssh = [*ssh_command, "-T", "-S", "none", "-a", "-x", "-e", "none",
               "-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oClearAllForwardings=yes",
               "-oPermitLocalCommand=no", "-oSessionType=default", "-oRemoteCommand=none",
               "-oStdinNull=no", "-oForkAfterAuthentication=no", "-oTunnel=no", "-oConnectionAttempts=1"]
        if config is not None:
            ssh.extend(("-F", config))
        ssh.extend(("--", host, command))
        try:
            self.process = subprocess.Popen(ssh, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        except OSError as error:
            raise SyncError("transport_error", "SSH") from error
        self.expired = Event()
        self.deadline = Timer(timeout, self._expire)
        self.deadline.start()
        self.publication_attempted = False
        self.terminal = False
        self.scope = None

    def _expire(self):
        self.expired.set()
        self.process.kill()

    def __enter__(self):
        return self

    def _unknown(self, error):
        status = "outcome_unknown" if self.publication_attempted else "transport_error"
        return SyncError(status, "SSH")

    def _reply(self, maximum=JSON_MAX):
        reply = read_message(self.process.stdout, maximum)
        if (reply.keys() == {"error", "terminal"} and isinstance(reply["error"], str)
                and reply["error"] in _ERRORS and type(reply["terminal"]) is bool):
            if reply["terminal"]:
                require(not self.process.stdout.read(1) and self.process.wait() == 0 and not self.expired.is_set(),
                        "SSH rejection exit", "transport_error")
                self.terminal = True
            raise _RemoteError(reply["error"], "remote")
        require(reply.keys() == {"ok"}, "SSH reply", "protocol_error")
        return reply["ok"]

    def request(self, operation, *, reply_max=JSON_MAX, **fields):
        if operation == "publish":
            self.publication_attempted = True
        try:
            write_message(self.process.stdin, {"op": operation, **fields})
            return self._reply(reply_max)
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def __exit__(self, exc_type, exc, traceback):
        try:
            if not self.terminal and (exc_type is None or isinstance(exc, _RemoteError)):
                require(self.request("close") is None, "SSH close reply", "protocol_error")
                self.process.stdin.close()
                require(not self.process.stdout.read(1) and self.process.wait() == 0 and not self.expired.is_set(),
                        "SSH clean exit", "transport_error")
        except (OSError, SyncError, KeyboardInterrupt) as error:
            raise self._unknown(error) from error
        finally:
            self.deadline.cancel()
            if self.process.poll() is None:
                self.process.kill()
            self.process.wait()
            self.process.stdout.close()
            if not self.process.stdin.closed:
                self.process.stdin.close()
        return False

    def capabilities(self):
        from ._sync_files import PROFILE
        return self.request("capabilities", profile=PROFILE)

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def has(self, kind, digest, size=None):
        result = self.request("has", kind=kind, digest=digest, size=size,
                              scope=self.scope if kind == "pieces" else None)
        require(type(result) is bool, "SSH has reply", "protocol_error")
        return result

    def put(self, kind, digest, size, stream):
        try:
            write_message(self.process.stdin, {"op": "put", "kind": kind, "digest": digest, "size": size,
                                               "scope": self.scope if kind == "pieces" else None})
            copy_bytes(stream, self.process.stdin, size)
            self.process.stdin.flush()
            require(self._reply() is None, "SSH put reply", "protocol_error")
        except (OSError, ValueError, SyncError, KeyboardInterrupt) as error:
            if isinstance(error, _RemoteError):
                raise
            raise self._unknown(error) from error

    def get(self, kind, digest, stream, size=None):
        checked_digest(digest)
        reply = self.request("get", kind=kind, digest=digest, size=size,
                             scope=self.scope if kind == "pieces" else None)
        require(isinstance(reply, dict) and reply.keys() == {"size"} and type(reply["size"]) is int
                and 0 < reply["size"] <= Files.limit(kind) and (size is None or reply["size"] == size),
                "SSH file length", "protocol_error")
        try:
            import hashlib
            actual = hashlib.sha256()
            copy_bytes(self.process.stdout, stream, reply["size"], actual)
            require(actual.hexdigest() == digest, "SSH file digest")
        except (OSError, ValueError, SyncError) as error:
            raise self._unknown(error) from error
        return reply["size"]

    def select(self, ref, root):
        result = self.request("select", ref=ref, root=root)
        try:
            require(isinstance(result, dict) and result.keys() == {"root", "manifest_sha256", "stream_sha256"}
                    and result["root"] == root, "SSH selected root", "protocol_error")
            checked_id(result["root"])
            checked_digest(result["manifest_sha256"])
            checked_digest(result["stream_sha256"])
        except SyncError as error:
            raise self._unknown(error) from error
        return result

    def tip(self, ref):
        result = self.request("tip", ref=ref)
        try:
            checked_id(result)
        except SyncError as error:
            raise self._unknown(error) from error
        return result

    def lookup(self, intent):
        result = self.request("lookup", intent=intent)
        if result != intent["root"]:
            raise self._unknown(None)
        return result

    def publish(self, intent):
        result = self.request("publish", intent=intent)
        if result != intent["root"]:
            raise self._unknown(None)
        return result

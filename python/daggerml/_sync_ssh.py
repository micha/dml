"""Shared bounded framing and client lifetime for restricted incremental SSH."""

import subprocess
from threading import Event, Timer

from daggerml import core
from ._sync_files import (JSON_MAX, Files, SyncError, checked_digest, copy_bytes, decoded, encoded,
                         file_hash, require, checked_id)
from ._sync_files import CORE_FAILURES as _CORE_FAILURES
_ERRORS = {value.decode("ascii") for value in _CORE_FAILURES} | {"unsupported_profile", "protocol_error"}


class _RemoteError(SyncError):
    pass


def read_message(stream, maximum=JSON_MAX, *, limit_for=None):
    line = stream.readline(maximum + 2)
    require(line.endswith(b"\n") and len(line) <= maximum + 1, "SSH frame", "protocol_error")
    try:
        value = decoded(line[:-1], maximum=maximum)
    except SyncError as error:
        if error.status not in ("invalid_argument", "invalid_bounds"):
            raise
        raise SyncError("protocol_error", "SSH frame") from error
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


class SSHEndpoint:
    def __init__(self, host, config, timeout, ssh_command=("ssh",), *, command):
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

    def _write_message(self, request, maximum=JSON_MAX):
        data = encoded(request)
        try:
            core.endpoint_validate_request("ssh", data)
        except core.Error as error:
            raise SyncError("protocol_error", "SSH request") from error
        self._request_bytes = data
        self._request_operation = request["op"]
        write_message(self.process.stdin, request, maximum)

    def _reply(self, maximum=JSON_MAX):
        reply = read_message(self.process.stdout, maximum)
        if self._request_operation != "capabilities":
            try:
                core.endpoint_validate_reply("ssh", self._request_bytes, encoded(reply))
            except core.Error as error:
                raise SyncError("protocol_error", "SSH reply") from error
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
            self._write_message({"op": operation, **fields})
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

    def set_scope(self, stream_hash):
        self.scope = checked_digest(stream_hash)

    def has(self, kind, digest, size=None):
        result = self.request("has", kind=kind, digest=digest, size=size,
                              scope=self.scope if kind == "pieces" else None)
        require(type(result) is bool, "SSH has reply", "protocol_error")
        return result

    def put(self, kind, digest, size, stream):
        try:
            self._write_message({"op": "put", "kind": kind, "digest": digest, "size": size,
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

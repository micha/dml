"""Push, fetch, read a head, or look up a receipt over authenticated OpenSSH."""

import argparse
import math
import os
import re
import struct
import subprocess
import sys
from threading import Event, Timer

from daggerml import core
from ._push_receipt import DIGEST_SIZE, NAME as _NAME, LookupFileError, load_lookup, save_lookup


_COMMAND = "dml-transfer-v1"
_MAGIC = b"DMLS"
_VERSION = 1
_REQUEST = struct.Struct("!4sBBHI")
_REPLY = struct.Struct("!4sBBI")
_PUSH, _FETCH, _TIP, _PUSH_RECEIPT, _LOOKUP_RECEIPT = 1, 2, 3, 4, 5
_PUSH_OPS = (_PUSH, _PUSH_RECEIPT)
_GUARDED_OPS = (*_PUSH_OPS, _LOOKUP_RECEIPT)
_RECEIPT_OPS = (_PUSH_RECEIPT, _LOOKUP_RECEIPT)
_OK, _REJECTED, _BAD_REQUEST = 0, 1, 2
_ID_SIZE = 16
_BUNDLE_V1_PREFIX = b"DMLB\x01\x00\x00\x00"
_BUNDLE_ROOT = slice(8, 8 + _ID_SIZE)
_BUNDLE_HEADER_SIZE = 28
_BUNDLE_MAX_SIZE = 64 * 1024 * 1024
_HOST = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,252}")
_CORE_FAILURES = frozenset({
    b"invalid_header", b"invalid_bounds", b"invalid_kind", b"invalid_payload", b"invalid_utf8",
    b"invalid_argument", b"invalid_state", b"not_found", b"unsupported_schema", b"out_of_memory",
    b"map_full", b"storage_error", b"integrity_error",
})


class _ProtocolError(Exception):
    pass


class _Failure(Exception):
    pass


def _commit_id(text):
    if re.fullmatch(r"[0-9a-fA-F]{32}", text):
        return bytes.fromhex(text)
    raise argparse.ArgumentTypeError("expected a 32-digit hexadecimal commit ID")


def _expected_tip(text):
    if text == "absent":
        return None
    try:
        return _commit_id(text)
    except argparse.ArgumentTypeError:
        raise argparse.ArgumentTypeError("expected 'absent' or a 32-digit hexadecimal commit ID") from None


def _name(text):
    if text.isascii() and _NAME.fullmatch(name := text.encode("ascii")):
        return name
    raise argparse.ArgumentTypeError("expected a DML name (1..128 ASCII bytes)")


def _host(text):
    if _HOST.fullmatch(text):
        return text
    raise argparse.ArgumentTypeError("expected an SSH host name or alias (configure User and Port in SSH config)")


def _timeout(text):
    seconds = float(text)
    if not math.isfinite(seconds) or not 0 < seconds <= 86400:
        raise argparse.ArgumentTypeError("timeout must be positive and at most 86400 seconds")
    return seconds


def _bundle_size_valid(length):
    return _BUNDLE_HEADER_SIZE <= length <= _BUNDLE_MAX_SIZE


def _read_exact(stream, length):
    data = stream.read(length)
    if len(data) != length:
        raise _ProtocolError
    return data


def _require_eof(stream):
    if stream.read(1):
        raise _ProtocolError


def _read_request(stream):
    magic, version, op, name_size, bundle_size = _REQUEST.unpack(_read_exact(stream, _REQUEST.size))
    if magic != _MAGIC or version != _VERSION or not 1 <= name_size <= 128:
        raise _ProtocolError
    if op in _PUSH_OPS:
        if not _bundle_size_valid(bundle_size):
            raise _ProtocolError
    elif op not in (_FETCH, _TIP, _LOOKUP_RECEIPT) or bundle_size != 0:
        raise _ProtocolError

    name = _read_exact(stream, name_size)
    if not _NAME.fullmatch(name):
        raise _ProtocolError
    expected = None
    operation_id = None
    bundle = b""
    selected = digest = None
    if op in _GUARDED_OPS:
        marker = _read_exact(stream, 1)
        if marker == b"\x01":
            expected = _read_exact(stream, _ID_SIZE)
        elif marker != b"\x00":
            raise _ProtocolError
    if op in _RECEIPT_OPS:
        size = _read_exact(stream, 1)[0]
        if not 1 <= size <= 128:
            raise _ProtocolError
        operation_id = _read_exact(stream, size)
        if not _NAME.fullmatch(operation_id):
            raise _ProtocolError
    if op == _LOOKUP_RECEIPT:
        selected = _read_exact(stream, _ID_SIZE)
        digest = _read_exact(stream, DIGEST_SIZE)
    elif op in _PUSH_OPS:
        bundle = _read_exact(stream, bundle_size)
    _require_eof(stream)
    return op, name, expected, bundle, operation_id, selected, digest


def _read_reply(stream, op):
    magic, version, kind, size = _REPLY.unpack(_read_exact(stream, _REPLY.size))
    if magic != _MAGIC or version != _VERSION:
        raise _ProtocolError
    if kind == _OK:
        if op == _FETCH:
            if not _bundle_size_valid(size):
                raise _ProtocolError
        elif size != _ID_SIZE:
            raise _ProtocolError
    elif kind == _REJECTED:
        if not 1 <= size <= 32:
            raise _ProtocolError
    elif kind != _BAD_REQUEST or size != 0:
        raise _ProtocolError
    payload = _read_exact(stream, size)
    if kind == _REJECTED and payload not in _CORE_FAILURES:
        raise _ProtocolError
    _require_eof(stream)
    return kind, payload


def _write_reply(stream, kind, payload=b""):
    stream.write(_REPLY.pack(_MAGIC, _VERSION, kind, len(payload)))
    stream.write(payload)
    stream.flush()


def _export(path, selection, *, by_commit=False):
    repo = core.repo_open(path, False)
    try:
        if by_commit:
            return core.repo_export_commit(repo, selection)
        return core.repo_export_ref(repo, selection)
    finally:
        core.repo_close(repo)


def _receive(path, remote, name, bundle, expected):
    repo = core.repo_open(path, False)
    try:
        return core.repo_import_commit_tracking(repo, bundle, remote, name, expected)
    finally:
        core.repo_close(repo)


def _serve_request(path, op, name, expected, bundle, operation_id, selected, digest):
    # No request reads or reply writes with a repository transaction open.
    repo = core.repo_open(path, False)
    try:
        if op == _LOOKUP_RECEIPT:
            return core.repo_lookup_push_receipt(repo, operation_id, name, expected, selected, digest)
        if op == _PUSH_RECEIPT:
            return core.repo_import_commit_expected_receipt(repo, bundle, name, expected, operation_id)
        if op == _PUSH:
            return core.repo_import_commit_expected(repo, bundle, name, expected)
        if op == _FETCH:
            return core.repo_export_ref(repo, name)
        txn = core.txn_begin(repo, core.TXN_READ)
        try:
            return core.txn_ref_get(txn, name)
        finally:
            core.txn_abort(txn)
    finally:
        try:
            core.repo_close(repo)
        except core.Error as error:
            # Cleanup can follow a successful publication. Never turn a failed
            # cleanup into a definitive rejection of that publication.
            raise _Failure("server: repository close failed") from error


def _serve(path):
    if os.environ.get("SSH_ORIGINAL_COMMAND") != _COMMAND:
        raise _Failure("server: restricted command required")
    try:
        request = _read_request(sys.stdin.buffer)
    except _ProtocolError:
        _write_reply(sys.stdout.buffer, _BAD_REQUEST)
        return
    try:
        payload = _serve_request(path, *request)
    except core.Error as error:
        payload = error.args[0].encode("ascii")
        if payload not in _CORE_FAILURES:
            raise _Failure("server: unexpected core status") from error
        _write_reply(sys.stdout.buffer, _REJECTED, payload)
    else:
        _write_reply(sys.stdout.buffer, _OK, payload)


def _exchange(args, ssh_command, op, name, bundle=b"", expected=None, *, operation_id=None,
              selected=None, digest=None):
    ssh = [*ssh_command, "-T", "-S", "none", "-a", "-x", "-e", "none",
           "-oBatchMode=yes", "-oStrictHostKeyChecking=yes", "-oClearAllForwardings=yes",
           "-oPermitLocalCommand=no", "-oSessionType=default", "-oRemoteCommand=none",
           "-oStdinNull=no", "-oForkAfterAuthentication=no", "-oTunnel=no", "-oConnectionAttempts=1"]
    if args.ssh_config is not None:
        ssh.extend(("-F", args.ssh_config))
    ssh.extend(("--", args.host, _COMMAND))
    if op in _PUSH_OPS and not _bundle_size_valid(len(bundle)):
        raise _Failure("source: invalid_bounds")
    if op in _RECEIPT_OPS and (operation_id is None or not _NAME.fullmatch(operation_id)):
        raise _Failure("source: invalid_argument")
    try:
        process = subprocess.Popen(ssh, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    except OSError as error:
        raise _Failure("transport: transport_error") from error

    timed_out = Event()

    def expire():
        timed_out.set()
        process.kill()

    # A stalled peer may stop reading a request or never finish a reply. Kill
    # ssh on the deadline so neither pipe can block indefinitely. Do not buffer
    # unbounded stdout or stderr via communicate().
    deadline = Timer(args.timeout, expire)
    incomplete_write = False
    try:
        deadline.start()
        try:
            with process.stdin as stream:
                stream.write(_REQUEST.pack(_MAGIC, _VERSION, op, len(name), len(bundle)))
                stream.write(name)
                if op in _GUARDED_OPS:
                    stream.write(b"\x00" if expected is None else b"\x01" + expected)
                if op in _RECEIPT_OPS:
                    stream.write(bytes([len(operation_id)]) + operation_id)
                if op == _LOOKUP_RECEIPT:
                    stream.write(selected + digest)
                elif op in _PUSH_OPS:
                    stream.write(bundle)
        except BrokenPipeError:
            # The server may have rejected malformed framing before reading the tail.
            incomplete_write = True
        kind, payload = _read_reply(process.stdout, op)
        if process.wait() != 0 or timed_out.is_set() or (incomplete_write and kind != _BAD_REQUEST):
            raise _ProtocolError
        if kind == _OK and ((op in _PUSH_OPS and payload != bundle[_BUNDLE_ROOT])
                            or (op == _LOOKUP_RECEIPT and payload != selected)):
            raise _ProtocolError
    except (OSError, _ProtocolError, KeyboardInterrupt) as error:
        status = "outcome_unknown" if op in _PUSH_OPS else "transport_error"
        raise _Failure(f"transport: {status}") from error
    finally:
        deadline.cancel()
        if process.poll() is None:
            process.kill()
            process.wait()
        process.stdout.close()
        if not process.stdin.closed:
            process.stdin.close()

    if kind == _BAD_REQUEST:
        raise _Failure("remote: protocol_error")
    if kind == _REJECTED:
        raise _Failure(f"remote: {payload.decode('ascii')}")
    return payload


def _client(args, ssh_command):
    stage = "source"
    try:
        if args.command == "push":
            by_id = args.source_id is not None
            bundle = _export(args.repository, args.source_id if by_id else args.local_ref, by_commit=by_id)
            return _exchange(args, ssh_command, _PUSH, args.remote_ref, bundle, args.expected)
        if args.command == "push-receipt":
            bundle = _export(args.repository, args.source_id, by_commit=True)
            if args.save_lookup is not None:
                save_lookup(args.save_lookup, args.operation_id, args.remote_ref, args.expected, args.source_id, bundle)
            return _exchange(args, ssh_command, _PUSH_RECEIPT, args.remote_ref, bundle,
                             args.expected, operation_id=args.operation_id)
        if args.command == "lookup-receipt":
            operands = load_lookup(args.operands)
            return _exchange(args, ssh_command, _LOOKUP_RECEIPT, operands.destination_ref, expected=operands.expected,
                             operation_id=operands.operation_id, selected=operands.selected, digest=operands.bundle_sha256)
        if args.command == "tip":
            return _exchange(args, ssh_command, _TIP, args.remote_ref)
        bundle = _exchange(args, ssh_command, _FETCH, args.remote_ref)
        if args.source_id is not None:
            # The existing fetch reply carries the exact source snapshot. Check
            # its root before opening the destination; the core validates DMLB.
            if not bundle.startswith(_BUNDLE_V1_PREFIX):
                raise _Failure("transport: transport_error")
            if bundle[_BUNDLE_ROOT] != args.source_id:
                raise _Failure("source: invalid_state")
        stage = "destination"
        return _receive(args.repository, args.remote, args.remote_ref, bundle, args.expected)
    except core.Error as error:
        raise _Failure(f"{stage}: {error.args[0]}") from error


def main(argv=None, *, ssh_command=("ssh",)):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ssh-config", help="use this trusted OpenSSH client configuration file")
    parser.add_argument("--timeout", type=_timeout, default=120.0, help="SSH subprocess deadline in seconds (default: 120)")
    commands = parser.add_subparsers(dest="command", required=True)
    for verb, help_text in (
        ("push", "publish a local snapshot to a remote head"),
        ("push-receipt", "guarded push by immutable ID with a durable receiver receipt"),
    ):
        push = commands.add_parser(verb, help=help_text)
        push.add_argument("repository")
        if verb == "push":
            selection = push.add_mutually_exclusive_group(required=True)
            selection.add_argument("local_ref", nargs="?", type=_name, help="source head to export")
            selection.add_argument("--source-id", type=_commit_id, help="export this immutable commit")
        else:
            push.add_argument("source_id", type=_commit_id)
        push.add_argument("host", type=_host)
        push.add_argument("remote_ref", type=_name)
        push.add_argument("expected", type=_expected_tip)
        if verb == "push-receipt":
            push.add_argument("operation_id", type=_name)
            push.add_argument("--save-lookup", metavar="FILE", help="save lookup operands to a new file before pushing")
    lookup = commands.add_parser("lookup-receipt", help="query a historical receiver receipt without publishing")
    lookup.add_argument("host", type=_host)
    lookup.add_argument("operands", metavar="FILE", help="lookup operands saved before pushing")
    fetch = commands.add_parser("fetch", help="record a remote snapshot in a local tracking ref")
    fetch.add_argument("host", type=_host)
    fetch.add_argument("remote_ref", type=_name)
    fetch.add_argument("repository")
    fetch.add_argument("remote", metavar="remote_label", type=_name)
    fetch.add_argument("expected", type=_expected_tip)
    fetch.add_argument("--source-id", type=_commit_id, help="require this source head tip")
    tip = commands.add_parser("tip", help="read the current remote tip without changing any ref")
    tip.add_argument("host", type=_host)
    tip.add_argument("remote_ref", type=_name)
    serve = commands.add_parser("serve", help="serve one request from a restricted sshd command")
    serve.add_argument("repository")
    args = parser.parse_args(argv)
    try:
        if args.command == "serve":
            _serve(args.repository)
        else:
            print(_client(args, ssh_command).hex())
    except LookupFileError as error:
        print(f"operands: {error}", file=sys.stderr)
        return 1
    except _Failure as error:
        print(error, file=sys.stderr)
        return 1
    except BrokenPipeError:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

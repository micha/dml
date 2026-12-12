"""Shared bounded disk representation and validation for incremental sync."""

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import struct
from tempfile import NamedTemporaryFile, TemporaryDirectory

from daggerml import core

COUNT_MAX = 16_777_216
TOTAL_MAX = 1 << 40
RECORD_MAX = 16 << 20
PIECE_MAX = RECORD_MAX + 24
MANIFEST_MAX = 2 << 30
JSON_MAX = 4096
BLOCK = 64 << 10
MAP_SIZE = (256 << 20) if os.name == "nt" or struct.calcsize("P") < 8 else (4 << 30)
HEADER = struct.Struct("<4sIIIQ")
FRAME = struct.Struct("<HHI16s")
HEX = re.compile(r"[0-9a-f]{64}")
ID = re.compile(r"[0-9a-f]{32}")
DECIMAL = re.compile(rb"(?:0|[1-9][0-9]*)")


CORE_FAILURES = frozenset({
    b"invalid_header", b"invalid_bounds", b"invalid_kind", b"invalid_payload", b"invalid_utf8",
    b"invalid_argument", b"invalid_state", b"not_found", b"unsupported_schema", b"out_of_memory",
    b"map_full", b"storage_error", b"integrity_error",
})


def timeout(text):
    import argparse
    import math
    seconds = float(text)
    if not math.isfinite(seconds) or not 0 < seconds <= 86400:
        raise argparse.ArgumentTypeError("timeout must be positive and at most 86400 seconds")
    return seconds


class SyncError(Exception):
    def __init__(self, status, stage="sync"):
        self.status = status
        super().__init__(f"{stage}: {status}")


def require(condition, stage="input", status="integrity_error"):
    if not condition:
        raise SyncError(status, stage)


def encoded(value, maximum=core.STRUCTURED_MAX_SIZE):
    """Freeze host values; the native structured service owns canonical bytes."""
    try:
        return core.structured_encode(value, maximum)
    except core.Error as error:
        raise SyncError(error.args[0], "JSON") from error
    except OverflowError as error:
        raise SyncError("invalid_bounds", "JSON") from error
    except (ValueError, TypeError, UnicodeError, RecursionError) as error:
        raise SyncError("invalid_argument", "JSON") from error


def _integer(text):
    # Host-value conversion only, without CPython's process-global digit limit.
    negative = text.startswith("-")
    digits = text[1:] if negative else text
    value = 0
    for start in range(0, len(digits), 9):
        chunk = digits[start:start + 9]
        value = value * 10 ** len(chunk) + int(chunk)
    return -value if negative else value


def decoded(data, *, require_canonical=True, maximum=core.STRUCTURED_MAX_SIZE):
    try:
        canonical = core.structured_canonicalize(data, require_canonical, maximum)
        return json.loads(canonical, parse_int=_integer)
    except core.Error as error:
        raise SyncError(error.args[0], "JSON") from error
    except (ValueError, TypeError, UnicodeError, RecursionError) as error:
        raise SyncError("invalid_argument", "JSON") from error


def read_json(path, maximum=JSON_MAX, *, require_canonical=True):
    with open(path, "rb") as stream:
        data = stream.read(maximum + 1)
    require(len(data) <= maximum, "intent", "invalid_bounds")
    try:
        return decoded(data, require_canonical=require_canonical, maximum=maximum)
    except SyncError as error:
        if require_canonical and error.status == "invalid_argument":
            raise SyncError("integrity_error", "stored JSON") from error
        raise


def sync_directory(path):
    # Directory fsync is unavailable on some supported platforms. Completed file
    # contents are always fsynced; a power loss can still lose directory names.
    if os.name != "nt":
        fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def save_json(path, value, maximum=JSON_MAX):
    data = encoded(value)
    require(len(data) <= maximum, "intent", "invalid_bounds")
    with open(path, "xb") as stream:
        stream.write(data)
        stream.flush()
        os.fsync(stream.fileno())
    sync_directory(Path(path).parent)


def read_exact(stream, size):
    # Only headers use this helper; payloads always pass through copy_bytes.
    result = bytearray()
    while len(result) < size:
        data = stream.read(size - len(result))
        require(isinstance(data, bytes) and bool(data), "truncated input")
        result.extend(data)
    return bytes(result)


def copy_bytes(source, destination, size, *hashes):
    remaining = size
    while remaining:
        data = source.read(min(BLOCK, remaining))
        require(isinstance(data, bytes) and 0 < len(data) <= remaining, "truncated payload")
        if destination is not None:
            destination.write(data)
        for digest in hashes:
            digest.update(data)
        remaining -= len(data)


def file_hash(path, limit, size=None):
    digest = hashlib.sha256()
    with open(path, "rb") as stream:
        actual = os.fstat(stream.fileno()).st_size
        require(actual <= limit and (size is None or actual == size), "file length")
        copy_bytes(stream, None, actual, digest)
        require(not stream.read(1), "file changed")
    return digest.hexdigest(), actual


def checked_name(value):
    require(isinstance(value, str), "name", "invalid_argument")
    try:
        core.name_validate(value.encode("ascii"))
    except (UnicodeError, core.Error) as error:
        raise SyncError("invalid_argument", "name") from error
    return value


def checked_id(value, absent=False):
    require((absent and value is None) or (isinstance(value, str) and ID.fullmatch(value)),
            "commit ID", "invalid_argument")
    return None if value is None else bytes.fromhex(value)


def checked_digest(value):
    require(isinstance(value, str) and HEX.fullmatch(value), "digest", "invalid_argument")
    return value


@contextmanager
def repository(path, map_size=MAP_SIZE, create=False, *, repo_handle=None):
    # An explicit borrowed handle is never reopened or closed. Its caller owns
    # path/physical-identity validation and the one-active-transaction lifetime.
    if repo_handle is not None:
        yield repo_handle
        return
    repo = core.repo_open(path, create, map_size)
    try:
        yield repo
    finally:
        core.repo_close(repo)


class Files:
    """Immutable external staging, not LMDB graph objects or retention refs."""
    def __init__(self, directory):
        self.directory = Path(directory)

    def path(self, kind, digest):
        require(kind in ("pieces", "manifests"), "file kind", "invalid_argument")
        checked_digest(digest)
        return self.directory / kind / digest

    @staticmethod
    def limit(kind):
        return PIECE_MAX if kind == "pieces" else MANIFEST_MAX

    def has(self, kind, digest, size=None):
        path = self.path(kind, digest)
        try:
            actual, _ = file_hash(path, self.limit(kind), size)
        except FileNotFoundError:
            return False
        require(actual == digest, "staged digest")
        return True

    def put(self, kind, digest, size, stream):
        require(type(size) is int and 0 < size <= self.limit(kind), "file size", "invalid_bounds")
        path = self.path(kind, digest)
        path.parent.mkdir(parents=True, exist_ok=True)
        # Never replace an existing digest, including a corrupt one. A failed
        # attempt may leave only its own temporary file, never a completed name.
        temporary = None
        try:
            with NamedTemporaryFile(dir=path.parent, prefix=".incoming-", delete=False) as out:
                temporary = Path(out.name)
                actual = hashlib.sha256()
                copy_bytes(stream, out, size, actual)
                require(actual.hexdigest() == digest, "incoming digest")
                out.flush()
                os.fsync(out.fileno())
            try:
                os.link(temporary, path)
            except FileExistsError:
                require(self.has(kind, digest, size), "immutable staging")
            sync_directory(path.parent)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)

    def get(self, kind, digest, stream, size=None):
        require(self.has(kind, digest, size), "missing staged file")
        path = self.path(kind, digest)
        length = path.stat().st_size
        with path.open("rb") as source:
            actual = hashlib.sha256()
            copy_bytes(source, stream, length, actual)
            require(not source.read(1) and actual.hexdigest() == digest, "staged file changed")
        return length


class StreamManifest:
    """Shared complete-stream verification for typed incremental manifests."""

    def check_intent(self, intent):
        roots = intent.get("roots") if "roots" in intent else [intent.get("root")]
        if not self.roots:
            updates = intent.get("updates", [])
            require(intent.get("action") == "push" and bool(updates)
                    and all(row.get("op") == "delete" for row in updates), "empty delete-only manifest")
        require(self.roots == roots and self.stream_hash == intent.get("stream_sha256")
                and self.digest == intent.get("manifest_sha256"), "manifest intent")

    def assemble(self, files, path):
        digest = hashlib.sha256()
        with open(path, "xb") as out:
            header = (HEADER.pack(b"DMLL", 1, len(self.roots), 0, self.count)
                      + b"".join(bytes.fromhex(root) for root in self.roots))
            out.write(header)
            digest.update(header)
            for piece, size in self.rows():
                require(files.has("pieces", piece, size), "missing piece")
                with files.path("pieces", piece).open("rb") as source:
                    piece_hash = hashlib.sha256()
                    copy_bytes(source, out, size, digest, piece_hash)
                    require(not source.read(1) and piece_hash.hexdigest() == piece, "piece changed")
            require(digest.hexdigest() == self.stream_hash, "stream digest")
            out.flush()
            os.fsync(out.fileno())

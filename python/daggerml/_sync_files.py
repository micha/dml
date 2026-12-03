"""Bounded disk representation for the opt-in full-sync-v1 application."""

from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import struct
from tempfile import NamedTemporaryFile, TemporaryDirectory

from daggerml import core

PROFILE = "dml-full-sync-v1"
COUNT_MAX = 16_777_216
TOTAL_MAX = 1 << 40
RECORD_MAX = 16 << 20
PIECE_MAX = RECORD_MAX + 24
MANIFEST_MAX = 2 << 30
JSON_MAX = 4096
BLOCK = 64 << 10
MAP_SIZE = (256 << 20) if os.name == "nt" or struct.calcsize("P") < 8 else (4 << 30)
HEADER = struct.Struct("<4sI16sQ")
FRAME = struct.Struct("<HHI16s")
HEX = re.compile(r"[0-9a-f]{64}")
ID = re.compile(r"[0-9a-f]{32}")
NAME = re.compile(r"[a-zA-Z0-9][a-zA-Z0-9._-]{0,127}")
DECIMAL = re.compile(rb"[1-9][0-9]{0,12}")


class SyncError(Exception):
    def __init__(self, status, stage="sync"):
        self.status = status
        super().__init__(f"{stage}: {status}")


def require(condition, stage="input", status="integrity_error"):
    if not condition:
        raise SyncError(status, stage)


def encoded(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True).encode("ascii")


def _object(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("duplicate member")
    return result


def decoded(data):
    try:
        return json.loads(data.decode("ascii"), object_pairs_hook=_object)
    except (ValueError, UnicodeError, RecursionError) as error:
        raise SyncError("invalid_argument", "JSON") from error


def read_json(path):
    with open(path, "rb") as stream:
        data = stream.read(JSON_MAX + 1)
    require(len(data) <= JSON_MAX, "intent", "invalid_bounds")
    return decoded(data)


def sync_directory(path):
    # Directory fsync is unavailable on some supported platforms. Completed file
    # contents are always fsynced; a power loss can still lose directory names.
    if os.name != "nt":
        fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
        try:
            os.fsync(fd)
        finally:
            os.close(fd)


def save_json(path, value):
    data = encoded(value)
    require(len(data) <= JSON_MAX, "intent", "invalid_bounds")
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
    require(isinstance(value, str) and NAME.fullmatch(value), "name", "invalid_argument")
    return value


def checked_id(value, absent=False):
    require((absent and value is None) or (isinstance(value, str) and ID.fullmatch(value)),
            "commit ID", "invalid_argument")
    return None if value is None else bytes.fromhex(value)


def checked_digest(value):
    require(isinstance(value, str) and HEX.fullmatch(value), "digest", "invalid_argument")
    return value


@contextmanager
def repository(path, map_size=MAP_SIZE, create=False):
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


class Manifest:
    def __init__(self, path, digest=None):
        self.path = Path(path)
        self.digest, self.size = file_hash(path, MANIFEST_MAX)
        require(digest is None or self.digest == digest, "manifest digest")
        with self.path.open("rb") as source:
            line = source.readline(257)
        parts = line.removesuffix(b"\n").split(b" ")
        require(line.endswith(b"\n") and len(line) <= 256 and len(parts) == 7
                and parts[:2] == [b"DMLM", b"1"], "manifest header")
        try:
            self.root = parts[2].decode("ascii")
            self.stream_hash = parts[6].decode("ascii")
        except UnicodeError as error:
            raise SyncError("integrity_error", "manifest header") from error
        checked_id(self.root)
        checked_digest(self.stream_hash)
        require(all(DECIMAL.fullmatch(parts[i]) for i in (3, 4, 5)), "manifest counts")
        self.count, self.total, self.frames_size = (int(parts[i]) for i in (3, 4, 5))
        require(0 < self.count <= COUNT_MAX and 32 < self.total <= TOTAL_MAX
                and self.frames_size == self.total - HEADER.size, "manifest limits")

    def rows(self):
        total = HEADER.size
        with self.path.open("rb") as source:
            source.readline(257)
            for _ in range(self.count):
                line = source.readline(257)
                parts = line.removesuffix(b"\n").split(b" ")
                require(line.endswith(b"\n") and len(parts) == 2 and HEX.fullmatch(parts[0].decode("ascii"))
                        and DECIMAL.fullmatch(parts[1]), "manifest row")
                size = int(parts[1])
                require(24 < size <= PIECE_MAX and total + size <= TOTAL_MAX, "manifest frame size")
                total += size
                yield parts[0].decode("ascii"), size
            require(not source.read(1) and total == self.total, "manifest count/total")

    def check_intent(self, intent):
        require(self.root == intent["root"] and self.stream_hash == intent["stream_sha256"]
                and self.digest == intent["manifest_sha256"], "manifest intent")

    def assemble(self, files, path):
        digest = hashlib.sha256()
        with open(path, "xb") as out:
            header = HEADER.pack(b"DMLL", 1, bytes.fromhex(self.root), self.count)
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


def split_stream(path, files, manifest_path):
    """One stable complete typed frame per piece; no arbitrary byte offsets."""
    with open(path, "rb") as source:
        header = read_exact(source, HEADER.size)
        magic, version, root, count = HEADER.unpack(header)
        require(magic == b"DMLL" and version == 1 and 0 < count <= COUNT_MAX, "stream header")
        total = HEADER.size
        stream_hash = hashlib.sha256(header)
        with TemporaryDirectory(prefix="dml-manifest-", dir=Path(manifest_path).parent) as tmp:
            rows = Path(tmp) / "rows"
            with rows.open("wb") as index:
                for _ in range(count):
                    frame = read_exact(source, FRAME.size)
                    kind, reserved, length, _ = FRAME.unpack(frame)
                    require(2 <= kind <= 6 and reserved == 0 and 0 < length <= RECORD_MAX, "stream frame")
                    total += FRAME.size + length
                    require(total <= TOTAL_MAX, "stream total", "invalid_bounds")
                    piece_hash = hashlib.sha256(frame)
                    stream_hash.update(frame)
                    piece_path = Path(tmp) / "piece"
                    with piece_path.open("wb") as piece:
                        piece.write(frame)
                        copy_bytes(source, piece, length, piece_hash, stream_hash)
                    digest = piece_hash.hexdigest()
                    with piece_path.open("rb") as piece:
                        files.put("pieces", digest, FRAME.size + length, piece)
                    piece_path.unlink()
                    index.write(f"{digest} {FRAME.size + length}\n".encode("ascii"))
            require(not source.read(1), "stream trailing bytes")
            with open(manifest_path, "xb") as out, rows.open("rb") as index:
                out.write(f"DMLM 1 {root.hex()} {count} {total} {total - HEADER.size} {stream_hash.hexdigest()}\n".encode("ascii"))
                copy_bytes(index, out, rows.stat().st_size)
                out.flush()
                os.fsync(out.fileno())
    result = Manifest(manifest_path)
    with open(manifest_path, "rb") as manifest:
        files.put("manifests", result.digest, result.size, manifest)
    return result


def capture(path, root, files, map_size=MAP_SIZE, ref=None):
    files.directory.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".capture-", dir=files.directory) as tmp:
        stream = Path(tmp) / "capture.dmll"
        with repository(path, map_size) as repo:
            if ref is None:
                selected = core.repo_export_commit_file(repo, root, stream, Path(tmp) / "scratch")
            else:
                selected = core.repo_export_ref_file(repo, ref.encode("ascii"), stream, Path(tmp) / "scratch")
        require(selected == root, "source", "invalid_state")
        manifest = split_stream(stream, files, Path(tmp) / "manifest")
        return Manifest(files.path("manifests", manifest.digest), manifest.digest)

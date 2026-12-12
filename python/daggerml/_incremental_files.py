"""Versioned typed inventory; complete DMLL remains the validation authority."""

import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core
from ._sync_files import (COUNT_MAX, TOTAL_MAX, RECORD_MAX, PIECE_MAX, MANIFEST_MAX,
                         HEADER, FRAME, HEX, ID, DECIMAL, Files, StreamManifest,
                         checked_id, checked_digest, copy_bytes, file_hash, read_exact,
                         repository, require)

PROFILE = "dml-incremental-sync-v1"
TAG_PROFILE = "dml-incremental-tags-v1"


class CanonicalManifest(StreamManifest):
    """Sole DMLM v1 grammar; ref kind is explicit in operations and pointers."""

    def __init__(self, path, digest=None):
        self.path = Path(path)
        self.digest, self.size = file_hash(path, MANIFEST_MAX)
        require(digest is None or self.digest == digest, "manifest digest")
        with self.path.open("rb") as source:
            line = source.readline(257)
            parts = line.removesuffix(b"\n").split(b" ")
            require(line.endswith(b"\n") and len(line) <= 256 and len(parts) == 6
                    and parts[:2] == [b"DMLM", b"1"], "incremental manifest header")
            require(all(DECIMAL.fullmatch(part) for part in parts[2:5]), "manifest counts")
            root_count, self.count, self.total = map(int, parts[2:5])
            self.stream_hash = checked_digest(parts[5].decode("ascii"))
            require(root_count <= 256 and self.count <= COUNT_MAX
                    and HEADER.size + 16 * root_count <= self.total <= TOTAL_MAX
                    and ((root_count == 0) == (self.count == 0)), "manifest limits")
            self.roots = []
            for _ in range(root_count):
                line = source.readline(257)
                require(len(line) == 38 and line.startswith(b"root ") and line.endswith(b"\n"),
                        "manifest root")
                root = line[5:-1].decode("ascii")
                checked_id(root)
                self.roots.append(root)
            require(self.roots == sorted(set(self.roots)), "canonical manifest roots")
            self._rows_offset = source.tell()
        # Parsing must reject trailing/invalid rows even when no consumer iterates.
        for _ in self.records():
            pass

    @property
    def root(self):
        require(len(self.roots) == 1, "single-root manifest")
        return self.roots[0]

    def records(self):
        total = HEADER.size + 16 * len(self.roots)
        with self.path.open("rb") as source:
            source.seek(self._rows_offset)
            for _ in range(self.count):
                line = source.readline(257)
                parts = line.removesuffix(b"\n").split(b" ")
                require(line.endswith(b"\n") and len(line) <= 256 and len(parts) == 4
                        and parts[0] in (b"2", b"3", b"4", b"5", b"6")
                        and ID.fullmatch(parts[1].decode("ascii"))
                        and HEX.fullmatch(parts[2].decode("ascii"))
                        and DECIMAL.fullmatch(parts[3]), "typed manifest row")
                size = int(parts[3])
                require(24 < size <= PIECE_MAX and total + size <= TOTAL_MAX, "manifest frame size")
                total += size
                yield int(parts[0]), bytes.fromhex(parts[1].decode("ascii")), parts[2].decode("ascii"), size
            require(not source.read(1) and total == self.total, "manifest count/total")

    def rows(self):
        for _, _, digest, size in self.records():
            yield digest, size

    def assemble(self, files, path):
        # Check the typed manifest identity against each actual frame, not only
        # its claimed digest. The native importer independently checks records.
        for kind, identifier, digest, size in self.records():
            require(files.has("pieces", digest, size), "missing piece")
            with files.path("pieces", digest).open("rb") as source:
                actual_kind, reserved, length, actual_id = FRAME.unpack(read_exact(source, FRAME.size))
            require((actual_kind, reserved, length, actual_id) == (kind, 0, size - FRAME.size, identifier),
                    "typed piece identity")
        super().assemble(files, path)


class Manifest(CanonicalManifest):
    """Scalar/pointer boundary: exactly one root of the canonical grammar."""

    def __init__(self, path, digest=None):
        super().__init__(path, digest)
        require(len(self.roots) == 1, "single-root manifest")


def split_stream(path, files, manifest_path, ref_kind="head", *, scalar=True):
    require(ref_kind in ("head", "tag"), "manifest ref kind", "invalid_argument")
    with open(path, "rb") as source:
        header = read_exact(source, HEADER.size)
        magic, version, root_count, reserved, count = HEADER.unpack(header)
        require(magic == b"DMLL" and version == 1 and reserved == 0 and root_count <= 256
                and count <= COUNT_MAX and ((root_count == 0) == (count == 0))
                and (not scalar or root_count == 1), "stream header")
        roots = read_exact(source, 16 * root_count)
        names = [roots[index:index + 16].hex() for index in range(0, len(roots), 16)]
        require(names == sorted(set(names)), "canonical stream roots")
        total, stream_hash = HEADER.size + len(roots), hashlib.sha256(header + roots)
        with TemporaryDirectory(prefix="dml-inventory-", dir=Path(manifest_path).parent) as tmp:
            rows = Path(tmp) / "rows"
            with rows.open("wb") as index:
                for _ in range(count):
                    frame = read_exact(source, FRAME.size)
                    kind, reserved, length, identifier = FRAME.unpack(frame)
                    require(2 <= kind <= 6 and reserved == 0 and 0 < length <= RECORD_MAX, "stream frame")
                    total += FRAME.size + length
                    require(total <= TOTAL_MAX, "stream total", "invalid_bounds")
                    piece_hash = hashlib.sha256(frame)
                    stream_hash.update(frame)
                    piece_path = Path(tmp) / "piece"
                    with piece_path.open("wb") as out:
                        out.write(frame)
                        copy_bytes(source, out, length, piece_hash, stream_hash)
                    digest = piece_hash.hexdigest()
                    with piece_path.open("rb") as piece:
                        files.put("pieces", digest, FRAME.size + length, piece)
                    piece_path.unlink()
                    index.write(f"{kind} {identifier.hex()} {digest} {FRAME.size + length}\n".encode("ascii"))
            require(not source.read(1), "stream trailing bytes")
            with open(manifest_path, "xb") as out, rows.open("rb") as index:
                out.write(f"DMLM 1 {root_count} {count} {total} {stream_hash.hexdigest()}\n".encode("ascii"))
                for root in names:
                    out.write(f"root {root}\n".encode("ascii"))
                copy_bytes(index, out, rows.stat().st_size)
            result = Manifest(manifest_path) if scalar else CanonicalManifest(manifest_path)
            with open(manifest_path, "rb") as manifest:
                files.put("manifests", result.digest, result.size, manifest)
    return result


def capture(path, root, files, map_size, ref=None, ref_kind="head", *, repo_handle=None,
            reachable_only=False):
    require(ref_kind in ("head", "tag"), "capture ref kind", "invalid_argument")
    files.directory.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".capture-", dir=files.directory) as tmp:
        stream = Path(tmp) / "capture.dmll"
        with repository(path, map_size, repo_handle=repo_handle) as repo:
            from ._record_stream import export_stream
            selected = export_stream(repo, root, stream, ref.encode("ascii") if ref is not None else None,
                                     ref_kind=ref_kind, reachable_only=reachable_only)
        require(selected == root, "source", "invalid_state")
        manifest = split_stream(stream, files, Path(tmp) / "manifest", ref_kind)
        return Manifest(files.path("manifests", manifest.digest), manifest.digest)


def materialize(path, files, manifest, map_size, *, repo_handle=None):
    """Copy native records in one local snapshot before advertising availability.

    Missing records are hints to transfer, not permission for a thin import.
    No native transaction exists when the caller subsequently uses the network.
    """
    files.directory.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".inventory-", dir=files.directory) as tmp:
        with repository(path, map_size, repo_handle=repo_handle) as repo:
            txn = core.txn_begin(repo, core.TXN_READ)
            try:
                for kind, identifier, digest, size in manifest.records():
                    if files.has("pieces", digest, size):
                        continue
                    frame = Path(tmp) / "frame"
                    try:
                        core.txn_export_record_file(txn, kind, identifier, frame)
                    except core.Error as error:
                        if error.args[0] != "not_found":
                            raise
                        continue
                    try:
                        actual, length = file_hash(frame, PIECE_MAX, size)
                        require(actual == digest and length == size, "native inventory identity")
                        with frame.open("rb") as source:
                            files.put("pieces", digest, size, source)
                    finally:
                        frame.unlink(missing_ok=True)
            finally:
                core.txn_abort(txn)

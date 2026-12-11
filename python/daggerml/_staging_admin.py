"""Local, no-LMDB inspection and explicitly quiescent external staging cleanup.

Not a lock or a hostile-filesystem security boundary. The operator must stop all
staging users and keep path entries stable throughout cleanup. Never recurse
through an unrecognized directory, follow a link/reparse point, or use rmtree.
"""

from functools import lru_cache
import hashlib
import os
from pathlib import Path
import re
import stat

from ._sync_files import (BLOCK, COUNT_MAX, DECIMAL, FRAME, HEADER, HEX, ID,
                         MANIFEST_MAX, PIECE_MAX, TOTAL_MAX, SyncError, encoded,
                         require)

PROFILE = "dml-external-staging-admin-v1"
SIDECAR = ".dml-incremental-sync-v1"
_SUFFIX = r"[a-z0-9_]{8}"
_ROOT_TEMP = re.compile(r"\.(capture|inventory|publish|receive|manifest)-" + _SUFFIX)
_INCOMING = re.compile(r"\.incoming-" + _SUFFIX)
_NESTED = ((re.compile(r"dml-inventory-" + _SUFFIX), "split"),
           (re.compile(r"\.dml-records-" + _SUFFIX), "records"))
_CHILDREN = {"capture": {"capture.dmll", "manifest"}, "inventory": {"frame"},
             "publish": {"input.dmll", "scratch"}, "receive": {"piece"},
             "manifest": {"manifest"}, "split": {"rows", "piece"},
             "records": {"frame", "index.sqlite", "index.sqlite-journal"}}


def _identity(info):
    # atime is intentionally excluded: reading/listing may update it.
    return (info.st_dev, info.st_ino, info.st_mode, info.st_nlink,
            info.st_size, info.st_mtime_ns, info.st_ctime_ns)


def _node(info):
    return info.st_dev, info.st_ino, info.st_mode


def _link(info):
    if stat.S_ISLNK(info.st_mode):
        return "symlink"
    if getattr(info, "st_file_attributes", 0) & 0x400:
        return "reparse"
    return None


def _changed():
    raise SyncError("invalid_state", "staging changed")


@lru_cache(maxsize=1)
def _win_api():
    import ctypes
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD,
                                  wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CloseHandle.restype = wintypes.BOOL
    kernel.GetFileAttributesW.argtypes = [wintypes.LPCWSTR]
    kernel.GetFileAttributesW.restype = wintypes.DWORD
    class Information(ctypes.Structure):
        _fields_ = [("attributes", wintypes.DWORD), ("creation", wintypes.FILETIME),
                    ("access", wintypes.FILETIME), ("write", wintypes.FILETIME),
                    ("volume", wintypes.DWORD), ("size_high", wintypes.DWORD),
                    ("size_low", wintypes.DWORD), ("links", wintypes.DWORD),
                    ("index_high", wintypes.DWORD), ("index_low", wintypes.DWORD)]
    kernel.GetFileInformationByHandle.argtypes = [wintypes.HANDLE, ctypes.POINTER(Information)]
    kernel.GetFileInformationByHandle.restype = wintypes.BOOL
    return kernel, Information


def _win_info(handle):
    # Use the SAME Win32 identity/timestamp representation for entry probes and
    # open file descriptors. MSYS2 CRT fstat and Python lstat need not agree on
    # inode/device numbers or timestamp precision; mixing them falsely reports
    # stable files as changed. Never weaken the comparison to accommodate that.
    import ctypes
    from types import SimpleNamespace
    kernel, Information = _win_api()
    info = Information()
    if not kernel.GetFileInformationByHandle(handle, ctypes.byref(info)):
        raise ctypes.WinError(ctypes.get_last_error())
    ticks = lambda value: ((value.dwHighDateTime << 32) | value.dwLowDateTime) * 100
    mode = stat.S_IFDIR if info.attributes & 0x10 else stat.S_IFREG
    return SimpleNamespace(st_dev=info.volume, st_ino=(info.index_high << 32) | info.index_low,
                           st_mode=mode | (0o444 if info.attributes & 1 else 0o666),
                           st_nlink=info.links, st_size=(info.size_high << 32) | info.size_low,
                           st_mtime_ns=ticks(info.write), st_ctime_ns=ticks(info.creation),
                           st_file_attributes=info.attributes)


def _win_open(path, access, sharing):
    # OPEN_REPARSE_POINT applies to the final component. Every ancestor is
    # separately checked and pinned before descending. Metadata probes use only
    # FILE_READ_ATTRIBUTES; payload handles alone request GENERIC_READ.
    import ctypes
    kernel, _ = _win_api()
    handle = kernel.CreateFileW(str(path), access, sharing, None, 3, 0x02200000, None)
    if handle == ctypes.c_void_p(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    return handle


def _lstat(path):
    if os.name != "nt":
        return os.lstat(path)
    import ctypes
    from types import SimpleNamespace
    kernel, _ = _win_api()
    # Python lstat can resolve non-name-surrogate reparse tags. Check attributes
    # first, and use OPEN_REPARSE_POINT even for the subsequent metadata probe.
    attributes = kernel.GetFileAttributesW(str(path))
    if attributes == 0xffffffff:
        raise ctypes.WinError(ctypes.get_last_error())
    if attributes & 0x400:
        return SimpleNamespace(st_mode=0, st_dev=0, st_ino=0, st_nlink=0,
                               st_size=0, st_mtime_ns=0, st_ctime_ns=0,
                               st_file_attributes=attributes)
    handle = _win_open(path, 0x80, 7)
    try:
        return _win_info(handle)
    finally:
        kernel.CloseHandle(handle)


def _file_info(fd):
    if os.name != "nt":
        return os.fstat(fd)
    import msvcrt
    return _win_info(msvcrt.get_osfhandle(fd))


def _win_handle(path, directory):
    kernel, _ = _win_api()
    handle = _win_open(path, 0x80 if directory else 0x80000000, 3 if directory else 7)
    try:
        info = _win_info(handle)
        require(not _link(info) and stat.S_ISDIR(info.st_mode) == directory,
                "staging reparse/type", "invalid_state")
        if directory:
            return handle, lambda: kernel.CloseHandle(handle), info
        import msvcrt
        return msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY | os.O_NOINHERIT)
    except BaseException:
        kernel.CloseHandle(handle)
        raise


class _Directory:
    def __init__(self, path, parent=None, name=None):
        self.path, self.parent, self.name = path, parent, name
        before = parent.stat(name) if parent else _lstat(path)
        require(not _link(before) and stat.S_ISDIR(before.st_mode), "staging directory", "invalid_state")
        self.info, self.closed = before, False
        if os.name == "nt":
            self.fd = None
            self.handle, self._close, opened = _win_handle(path, True)
        else:
            self.fd = os.open(name if parent else path,
                              os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW,
                              dir_fd=parent.fd if parent else None)
            self._close = lambda: os.close(self.fd)
        try:
            after = parent.stat(name) if parent else _lstat(path)
            if self.fd is not None:
                opened = os.fstat(self.fd)
            if _identity(before) != _identity(after) or _node(before) != _node(opened):
                _changed()
        except BaseException:
            self.close()
            raise

    def close(self):
        if not self.closed:
            self._close()
            self.closed = True

    def stat(self, name):
        return _lstat(self.path / name) if self.fd is None else os.stat(name, dir_fd=self.fd, follow_symlinks=False)

    def names(self):
        with os.scandir(self.path if self.fd is None else self.fd) as entries:
            return sorted(entry.name for entry in entries)

    def file(self, name):
        fd = (_win_handle(self.path / name, False) if self.fd is None else
              os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=self.fd))
        return os.fdopen(fd, "rb")

    def attached(self):
        if self.parent:
            self.parent.attached()
            if _node(self.parent.stat(self.name)) != _node(self.info):
                _changed()
        elif _node(_lstat(self.path)) != _node(self.info):
            _changed()

    def unlink(self, name):
        if self.fd is None:
            os.unlink(self.path / name)
        else:
            os.unlink(name, dir_fd=self.fd)

    def rmdir(self, name):
        if self.fd is None:
            os.rmdir(self.path / name)
        else:
            os.rmdir(name, dir_fd=self.fd)


class _Scan:
    def __init__(self, repository):
        self.repository = Path(os.path.abspath(repository))
        self.path = self.repository / SIDECAR
        self.directories, self.records, self.files, self.temporary_dirs = [], [], [], []
        self.issues, self.temporary_paths = [], []
        self.counts = {name: {"count": 0, "bytes": 0} for name in ("pieces", "manifests")}
        self.temporary = {"files": 0, "directories": 0, "bytes": 0}
        self.root = None

    def __enter__(self):
        try:
            path = Path(self.repository.anchor)
            directory = self.open_directory(path)
            for name in self.repository.parts[1:]:
                path = path / name
                directory = self.open_directory(path, directory, name)
            self.repo = directory
            # Selection is filesystem-only, not a schema/integrity audit. Never
            # open/read/hash data.mdb or even inspect lock.mdb.
            marker = self.repo.stat("data.mdb")
            require(stat.S_ISREG(marker.st_mode) and not _link(marker), "repository marker", "invalid_state")
            self.scan()
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def __exit__(self, *unused):
        for directory in reversed(self.directories):
            directory.close()

    def open_directory(self, path, parent=None, name=None):
        directory = _Directory(path, parent, name)
        self.directories.append(directory)
        return directory

    def issue(self, relative, reason):
        self.issues.append({"path": relative, "reason": reason})

    def record(self, relative, info, kind, digest=None):
        self.records.append({"path": relative, "identity": _identity(info), "kind": kind, "sha256": digest})

    @staticmethod
    def validate(stream, kind, size):
        if kind == "pieces":
            require(FRAME.size < size <= PIECE_MAX, "staged frame")
            tag, reserved, length, _ = FRAME.unpack(stream.read(FRAME.size))
            require(2 <= tag <= 6 and reserved == 0 and length == size - FRAME.size, "staged frame")
        else:
            require(0 < size <= MANIFEST_MAX, "staged manifest")
            line = stream.readline(257)
            fields = line.removesuffix(b"\n").split(b" ")
            if fields[:2] == [b"DMLM", b"4"]:
                require(line.endswith(b"\n") and len(line) <= 256 and len(fields) == 6
                        and HEX.fullmatch(fields[5].decode("ascii"))
                        and all(part == b"0" or DECIMAL.fullmatch(part) for part in fields[2:5]), "staged batch manifest")
                roots, count, total = map(int, fields[2:5])
                actual = 24 + 16 * roots
                require(0 <= roots <= 256 and 0 <= count <= COUNT_MAX and actual <= total <= TOTAL_MAX
                        and ((roots == 0) == (count == 0)), "staged batch manifest")
                previous = b""
                for _ in range(roots):
                    root = stream.readline(257)
                    require(len(root) == 38 and root.startswith(b"root ") and root.endswith(b"\n")
                            and ID.fullmatch(root[5:-1].decode("ascii")) and root > previous,
                            "staged batch root")
                    previous = root
            else:
                if fields[:3] == [b"DMLM", b"3", b"tag"]:
                    fields = [b"DMLM", b"2", *fields[3:]]
                require(line.endswith(b"\n") and len(line) <= 256 and len(fields) == 7
                        and fields[:2] == [b"DMLM", b"2"] and ID.fullmatch(fields[2].decode("ascii"))
                        and HEX.fullmatch(fields[6].decode("ascii"))
                        and all(DECIMAL.fullmatch(fields[i]) for i in (3, 4, 5)), "staged manifest")
                count, total, frames = (int(fields[i]) for i in (3, 4, 5))
                require(0 < count <= COUNT_MAX and HEADER.size < total <= TOTAL_MAX
                        and frames == total - HEADER.size, "staged manifest")
                actual = HEADER.size
            for _ in range(count):
                line = stream.readline(257)
                row = line.removesuffix(b"\n").split(b" ")
                require(line.endswith(b"\n") and len(line) <= 256 and len(row) == 4
                        and row[0] in (b"2", b"3", b"4", b"5", b"6")
                        and ID.fullmatch(row[1].decode("ascii")) and HEX.fullmatch(row[2].decode("ascii"))
                        and DECIMAL.fullmatch(row[3]), "staged manifest row")
                length = int(row[3])
                require(FRAME.size < length <= PIECE_MAX, "staged manifest row")
                actual += length
            require(not stream.read(1) and actual == total, "staged manifest total")

    def scan_file(self, directory, name, relative, info, kind):
        if info.st_nlink != 1:
            self.issue(relative, "hardlink")
            return
        limit = PIECE_MAX if kind == "pieces" else MANIFEST_MAX if kind == "manifests" else TOTAL_MAX
        if info.st_size > limit:
            self.issue(relative, "malformed")
            return
        try:
            with directory.file(name) as stream:
                if _identity(_file_info(stream.fileno())) != _identity(info):
                    _changed()
                digest, remaining = hashlib.sha256(), info.st_size
                while remaining:
                    block = stream.read(min(BLOCK, remaining))
                    if not block:
                        _changed()
                    digest.update(block)
                    remaining -= len(block)
                if stream.read(1):
                    _changed()
                actual = digest.hexdigest()
                if kind in self.counts:
                    if actual != name:
                        self.issue(relative, "malformed")
                        return
                    stream.seek(0)
                    try:
                        self.validate(stream, kind, info.st_size)
                    except (SyncError, UnicodeError, ValueError):
                        self.issue(relative, "malformed")
                        return
                if _identity(_file_info(stream.fileno())) != _identity(info):
                    _changed()
            if _identity(directory.stat(name)) != _identity(info):
                _changed()
        except OSError:
            self.issue(relative, "unreadable")
            return
        self.record(relative, info, kind, actual)
        self.files.append((directory, name, info))
        if kind in self.counts:
            self.counts[kind]["count"] += 1
            self.counts[kind]["bytes"] += info.st_size
        else:
            self.temporary["files"] += 1
            self.temporary["bytes"] += info.st_size

    def visit(self, directory, relative, context):
        before = directory.info
        self.record(relative, before, "directory")
        for name in directory.names():
            child = name if relative == "." else relative + "/" + name
            info = directory.stat(name)
            link = _link(info)
            if link:
                self.issue(child, link)
                continue
            kind, child_context = None, None
            if context == "root":
                if name in self.counts:
                    child_context = name
                elif match := _ROOT_TEMP.fullmatch(name):
                    child_context = match[1]
            elif context in self.counts:
                if HEX.fullmatch(name):
                    kind = context
                elif _INCOMING.fullmatch(name):
                    kind = "temporary"
            else:
                if name in _CHILDREN[context]:
                    kind = "temporary"
                elif context == "capture":
                    child_context = next((nested for pattern, nested in _NESTED if pattern.fullmatch(name)), None)
            if child_context and stat.S_ISDIR(info.st_mode):
                opened = self.open_directory(directory.path / name, directory, name)
                if child_context not in self.counts:
                    self.temporary_dirs.append(opened)
                    self.temporary["directories"] += 1
                    if context == "root":
                        self.temporary_paths.append(child)
                self.visit(opened, child, child_context)
            elif kind and stat.S_ISREG(info.st_mode):
                self.scan_file(directory, name, child, info, kind)
                if context in self.counts and kind == "temporary":
                    self.temporary_paths.append(child)
            else:
                # Unknown directories are opaque. Even known-looking temporary
                # names never authorize arbitrary recursive traversal.
                self.issue(child, "unexpected" if kind is None and child_context is None else "malformed")
        after = directory.parent.stat(directory.name)
        if _identity(before) != _identity(after):
            _changed()

    def scan(self):
        try:
            info = self.repo.stat(SIDECAR)
        except FileNotFoundError:
            self.present = False
            return
        self.present = True
        if reason := _link(info):
            self.issue(".", reason)
        elif not stat.S_ISDIR(info.st_mode):
            self.issue(".", "malformed")
        else:
            self.root = self.open_directory(self.path, self.repo, SIDECAR)
            self.visit(self.root, ".", "root")

    def report(self):
        issues = sorted(self.issues, key=lambda row: (row["path"], row["reason"]))
        token = None if issues else hashlib.sha256(encoded({"profile": PROFILE, "path": str(self.path),
            "repository": _node(self.repo.info), "present": self.present,
            "entries": sorted(self.records, key=lambda row: row["path"])})).hexdigest()
        return {"profile": PROFILE, "path": str(self.path), "present": self.present,
                **self.counts, "temporary": {**self.temporary, "paths": sorted(self.temporary_paths)},
                "issues": issues, "cleanup_allowed": not issues, "token": token}


def inspect(repository):
    with _Scan(repository) as scan:
        return scan.report()


def cleanup(repository, expected, quiescent):
    require(quiescent, "staging requires quiescence", "invalid_argument")
    with _Scan(repository) as scan:
        report = scan.report()
        require(report["cleanup_allowed"] and report["token"] == expected, "staging guard", "invalid_state")
        scan.repo.attached()
        if not scan.present:
            try:
                scan.repo.stat(SIDECAR)
            except FileNotFoundError:
                pass
            else:
                _changed()
        files, directories, size = 0, 0, 0
        for directory, name, info in scan.files:
            directory.attached()
            if _identity(directory.stat(name)) != _identity(info):
                _changed()
            directory.unlink(name)
            files += 1
            size += info.st_size
        for directory in reversed(scan.temporary_dirs):
            directory.attached()
            # Windows requires every directory handle closed before rmdir.
            directory.close()
            directory.parent.rmdir(directory.name)
            directories += 1
        if scan.root:
            # Detect newly introduced foreign entries; do not delete them.
            for directory in (item for item in scan.directories if not item.closed and
                              (item is scan.root or item.parent is scan.root)):
                directory.attached()
                names = directory.names()
                if directory is scan.root:
                    require(set(names) <= {"pieces", "manifests"}, "staging changed", "invalid_state")
                else:
                    require(not names, "staging changed", "invalid_state")
                if directory.fd is not None:
                    os.fsync(directory.fd)
        return {"path": str(scan.path), "removed_files": files,
                "removed_directories": directories, "removed_bytes": size}

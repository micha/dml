"""Observe low-level no-follow staging boundaries; Quint owns the verdicts."""
import argparse
from contextlib import redirect_stdout, redirect_stderr
import ctypes
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
from tempfile import TemporaryDirectory

from daggerml import cli
from daggerml._sync_files import FRAME, HEADER
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

SIDECAR = ".dml-incremental-sync-v1"
# Independent valid empty-Tree record and frozen native ID, not a production codec.
TREE_ID = bytes.fromhex("3d59a6a9e972e506439764c073478164")
PACKED_TREE = bytes.fromhex("444d4c310100050018000000000000000000000000000000")
PIECE = FRAME.pack(5, 0, len(PACKED_TREE), TREE_ID) + PACKED_TREE
PIECE_HASH = hashlib.sha256(PIECE).hexdigest()
MANIFEST = (f"DMLM 1 1 1 {HEADER.size + 16 + len(PIECE)} {'0' * 64}\nroot {'0' * 32}\n"
            f"5 {TREE_ID.hex()} {PIECE_HASH} {len(PIECE)}\n").encode()
MANIFEST_HASH = hashlib.sha256(MANIFEST).hexdigest()


def snapshot(path):
    rows = []
    def visit(item):
        info = item.lstat()
        name = item.relative_to(path).as_posix()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & 0x400:
            rows.append((name, "link", os.readlink(item)))
        elif stat.S_ISDIR(info.st_mode):
            rows.append((name, "directory", ""))
            for child in sorted(item.iterdir()):
                visit(child)
        else:
            rows.append((name, "file", hashlib.sha256(item.read_bytes()).hexdigest()))
    if path.exists() or path.is_symlink():
        visit(path)
    return rows


def link(target, path, directory=True):
    if os.name == "nt":
        import subprocess
        # Junctions require no Developer Mode or symlink privilege. A junction
        # even at a purported file name must be rejected before type dispatch.
        # MinGW Python uses '/', but cmd's built-in mklink needs native
        # backslashes to distinguish paths from command options.
        command = [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", "mklink", "/J",
                   str(path).replace("/", "\\"), str(target).replace("/", "\\")]
        child = subprocess.run(command, capture_output=True, text=True, errors="replace")
        if child.returncode:
            raise RuntimeError(f"junction creation failed ({child.returncode}): {command!r}\n"
                               f"stdout: {child.stdout}\nstderr: {child.stderr}")
    else:
        path.symlink_to(target, target_is_directory=directory)


def fixture(work, label, populated=True):
    path = work / label
    path.mkdir()
    # Deliberately NOT LMDB. A schema/open attempt would fail. All these paths
    # are protected selection-adjacent data, never staging candidates.
    (path / "data.mdb").write_bytes(b"ordinary marker, deliberately not LMDB")
    (path / "lock.mdb").write_bytes(b"do not open or lock")
    (path / "metadata").write_bytes(b"metadata outside staging")
    (path / "refs").mkdir()
    (path / "refs" / "main").write_bytes(b"protected ref")
    if populated:
        for kind, digest, data in (("pieces", PIECE_HASH, PIECE), ("manifests", MANIFEST_HASH, MANIFEST)):
            directory = path / SIDECAR / kind
            directory.mkdir(parents=True, exist_ok=True)
            (directory / digest).write_bytes(data)
    return path


class Observer:
    def __init__(self, work):
        self.work, self.rows, self.aliases = work, [], {PIECE_HASH: "PIECE", MANIFEST_HASH: "MANIFEST"}
        self.outside = work / "outside"
        self.outside.mkdir()
        (self.outside / "keep").write_bytes(b"foreign payload")

    def observe(self, label, path, command):
        before = snapshot(path)
        outside = snapshot(self.outside)
        output, error = io.StringIO(), io.StringIO()
        with redirect_stdout(output), redirect_stderr(error):
            code = cli.main(["-R", str(path), "--json", "staging", *command])
        stdout, stderr = output.getvalue(), error.getvalue()
        self.last_command = {"label": label, "command": command, "code": code,
                             "stdout": stdout, "stderr": stderr}
        value = json.loads(stdout) if stdout else {}
        after = snapshot(path)
        def protected(rows):
            return [row for row in rows if row[0] != SIDECAR and not row[0].startswith(SIDECAR + "/")]
        def normal(name):
            for digest, alias in self.aliases.items():
                name = name.replace(digest, alias)
            return name
        issues = [normal(row["path"]) + "=" + row["reason"] for row in value.get("issues", [])]
        found = re.search(r"\b(?:invalid_[a-z_]+|storage_error|not_found|integrity_error)\b", stderr)
        row = {"label": label, "code": code, "status": found[0] if found else stderr.strip(),
               "stdoutBytes": len(stdout.encode()), "canonical": not stdout or stdout == json.dumps(
                   value, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n",
               "windows": os.name == "nt", "protectedSame": protected(before) == protected(after),
               "outsideSame": outside == snapshot(self.outside), "same": before == after,
               "issues": issues, "keys": sorted(value), "allowed": value.get("cleanup_allowed", False),
               "nullToken": value.get("token") is None,
               "token": isinstance(value.get("token"), str) and bool(re.fullmatch("[0-9a-f]{64}", value["token"])),
               "profile": value.get("profile") == "dml-external-staging-admin-v1",
               "path": value.get("path") == str(path / SIDECAR), "present": value.get("present", False),
               "pieces": value.get("pieces", {}).get("count", -1),
               "pieceBytes": value.get("pieces", {}).get("bytes", -1),
               "manifests": value.get("manifests", {}).get("count", -1),
               "manifestBytes": value.get("manifests", {}).get("bytes", -1),
               "removedFiles": value.get("removed_files", -1),
               "removedDirectories": value.get("removed_directories", -1),
               "removedBytes": value.get("removed_bytes", -1)}
        self.rows.append(row)
        return value


def workflow(o):
    valid = fixture(o.work, "valid")
    safe = o.observe("valid", valid, ["inspect"])
    other = fixture(o.work, "other")
    o.observe("other-path-token", other, ["cleanup", "--expected", safe["token"], "--quiescent"])
    absent = fixture(o.work, "absent", False)
    report = o.observe("absent", absent, ["inspect"])
    o.observe("absent-cleanup", absent, ["cleanup", "--expected", report["token"], "--quiescent"])
    empty = fixture(o.work, "empty", False)
    (empty / SIDECAR).mkdir()
    report = o.observe("empty", empty, ["inspect"])
    o.observe("empty-cleanup", empty, ["cleanup", "--expected", report["token"], "--quiescent"])
    cases = ("bad-frame-tag", "bad-frame-reserved", "bad-frame-length", "bad-frame-id", "bad-manifest-header",
             "bad-manifest-row", "bad-manifest-total", "uppercase", "short-name", "digest-directory",
             "pieces-file", "bad-temp-suffix", "opaque-foreign", "pieces-link", "manifests-link",
             "entry-link", "nested-link", "temporary-file-link")
    for label in cases:
        path = fixture(o.work, label)
        sidecar = path / SIDECAR
        if label.startswith("bad-frame"):
            original = sidecar / "pieces" / PIECE_HASH
            original.unlink()
            if label == "bad-frame-id":
                data = FRAME.pack(5, 0, len(PACKED_TREE), bytes(16)) + PACKED_TREE
            else:
                tag, reserved, length = {"bad-frame-tag": (1, 0, 1), "bad-frame-reserved": (2, 1, 1),
                                         "bad-frame-length": (2, 0, 2)}[label]
                data = FRAME.pack(tag, reserved, length, bytes(16)) + b"\0"
            digest = hashlib.sha256(data).hexdigest()
            o.aliases[digest] = "BAD"
            (original.parent / digest).write_bytes(data)
        elif label.startswith("bad-manifest"):
            original = sidecar / "manifests" / MANIFEST_HASH
            original.unlink()
            data = {"bad-manifest-header": MANIFEST.replace(b"DMLM 1", b"DMLM 2"),
                    "bad-manifest-row": MANIFEST.replace(b"\n5 ", b"\n1 "),
                    "bad-manifest-total": MANIFEST.replace(b" 88 ", b" 89 ")}[label]
            digest = hashlib.sha256(data).hexdigest()
            o.aliases[digest] = "BAD"
            (original.parent / digest).write_bytes(data)
        elif label in ("uppercase", "short-name", "digest-directory", "entry-link"):
            target = sidecar / "pieces" / PIECE_HASH
            target.unlink()
            if label == "uppercase":
                (target.parent / PIECE_HASH.upper()).write_bytes(PIECE)
                o.aliases[PIECE_HASH.upper()] = "UPPERCASE"
            elif label == "short-name":
                (target.parent / "abc").write_bytes(PIECE)
            elif label == "digest-directory":
                target.mkdir()
                (target / "keep").write_bytes(b"opaque")
            else:
                link(o.outside if os.name == "nt" else o.outside / "keep", target, directory=os.name == "nt")
        elif label == "pieces-file":
            shutil.rmtree(sidecar / "pieces")
            (sidecar / "pieces").write_bytes(b"not a directory")
        elif label == "bad-temp-suffix":
            (sidecar / ".receive-not-dml").mkdir()
            (sidecar / ".receive-not-dml" / "piece").write_bytes(b"foreign")
        elif label == "opaque-foreign":
            (sidecar / "objects").mkdir()
            link(o.outside, sidecar / "objects" / "escape")
        elif label in ("pieces-link", "manifests-link"):
            directory = sidecar / label.removesuffix("-link")
            shutil.rmtree(directory)
            link(o.outside, directory)
        elif label == "nested-link":
            (sidecar / ".capture-abcdefgh").mkdir()
            link(o.outside, sidecar / ".capture-abcdefgh" / ".dml-export-Abcd12")
        elif label == "temporary-file-link":
            (sidecar / ".receive-abcdefgh").mkdir()
            link(o.outside if os.name == "nt" else o.outside / "keep",
                 sidecar / ".receive-abcdefgh" / "piece", directory=os.name == "nt")
        o.observe(label, path, ["inspect"])
        o.observe(label + "-cleanup", path, ["cleanup", "--expected", "0" * 64, "--quiescent"])
    alias = o.work / "alias"
    link(valid, alias)
    o.observe("ancestor-link", alias, ["inspect"])
    held = fixture(o.work, "held", False)
    directory = held / SIDECAR / "pieces"
    directory.mkdir(parents=True)
    incoming = directory / ".incoming-abcdefgh"
    incoming.write_bytes(b"held")
    report = o.observe("held-inspect", held, ["inspect"])
    if os.name == "nt":
        from ctypes import wintypes
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                                      wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
        kernel.CreateFileW.restype = wintypes.HANDLE
        kernel.CloseHandle.argtypes = [wintypes.HANDLE]
        handle = kernel.CreateFileW(str(incoming), 0x80000000, 3, None, 3, 0, None)
        if handle == ctypes.c_void_p(-1).value:
            raise ctypes.WinError(ctypes.get_last_error())
        close = lambda: kernel.CloseHandle(handle)
    else:
        handle = os.open(incoming, os.O_RDONLY)
        close = lambda: os.close(handle)
    try:
        o.observe("held-cleanup", held, ["cleanup", "--expected", report["token"], "--quiescent"])
    finally:
        close()
    report = o.observe("released-inspect", held, ["inspect"])
    o.observe("released-cleanup", held, ["cleanup", "--expected", report["token"], "--quiescent"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.rules = args.rules.absolute()
    with TemporaryDirectory(prefix="dml-staging-boundaries-") as temporary:
        work = Path(temporary).resolve()
        observer = Observer(work)
        try:
            workflow(observer)
        except BaseException:
            print("Partial staging boundary observations:\n" + json.dumps(
                {"attempts": observer.rows, "last_command": getattr(observer, "last_command", None)},
                indent=2, ensure_ascii=True), file=sys.stderr)
            raise
        finally:
            observations = [{"attempts": observer.rows}]
            if args.evidence:
                args.evidence.write_text(json.dumps(observations, indent=2) + "\n", encoding="utf-8")
        verdict_dir = work / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules, verdict_dir, observations)
        check_verdicts([[{"op": row["label"], "args": []} for row in observer.rows]], observations, verdicts)
    print("Local staging no-follow boundaries accepted by Quint.")


if __name__ == "__main__":
    main()

"""Observe explicit local staging administration; Quint owns all verdicts."""
import argparse
from contextlib import redirect_stdout, redirect_stderr
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
from tempfile import TemporaryDirectory
from unittest.mock import patch

from daggerml import core, remotes
from run_cli_workflow import repo, seed
from native_stream_helpers import import_expected
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

SIDECAR = ".dml-incremental-sync-v1"
TEMPS = {
    ".capture-abcdefgh/capture.dmll": b"capture",
    ".capture-abcdefgh/manifest": b"manifest",
    ".capture-abcdefgh/.dml-records-abcdefgh/index.sqlite": b"index",
    ".capture-abcdefgh/.dml-records-abcdefgh/index.sqlite-journal": b"journal",
    ".capture-abcdefgh/.dml-records-abcdefgh/frame": b"frame",
    ".capture-abcdefgh/dml-inventory-abcdefgh/rows": b"rows",
    ".capture-abcdefgh/dml-inventory-abcdefgh/piece": b"piece",
    ".inventory-abcdefgh/frame": b"frame",
    ".publish-abcdefgh/input.dmll": b"input",
    ".publish-abcdefgh/scratch": b"scratch",
    ".receive-abcdefgh/piece": b"piece",
    ".manifest-abcdefgh/manifest": b"manifest",
    "pieces/.incoming-abcdefgh": b"incoming",
    "manifests/.incoming-abcdefgh": b"incoming",
}


def digest(value):
    return hashlib.sha256(value).hexdigest()


def snapshot(path):
    """Snapshot without traversing links, including Windows directory junctions."""
    rows = []
    def visit(item):
        info = item.lstat()
        relative = item.relative_to(path).as_posix()
        reparse = bool(getattr(info, "st_file_attributes", 0) & 0x400)
        if stat.S_ISLNK(info.st_mode) or reparse:
            rows.append((relative, "link", os.readlink(item)))
        elif stat.S_ISDIR(info.st_mode):
            rows.append((relative, "directory", ""))
            for child in sorted(item.iterdir()):
                visit(child)
        else:
            rows.append((relative, "file", digest(item.read_bytes())))
    if path.exists() or path.is_symlink():
        visit(path)
    return rows


def junction(target, path):
    if os.name == "nt":
        # MinGW Python renders Paths with '/', which cmd's built-in mklink
        # interprets as option syntax. Use native spelling at this boundary.
        command = [os.environ.get("COMSPEC", "cmd.exe"), "/d", "/c", "mklink", "/J",
                   str(path).replace("/", "\\"), str(target).replace("/", "\\")]
        child = subprocess.run(command, capture_output=True, text=True, errors="replace")
        if child.returncode:
            raise RuntimeError(f"junction creation failed ({child.returncode}): {command!r}\n"
                               f"stdout: {child.stdout}\nstderr: {child.stderr}")
    else:
        path.symlink_to(target, target_is_directory=True)


class Observer:
    def __init__(self, work, args):
        self.work, self.args, self.rows = work, args, []
        self.command = [str(args.dml)] if args.dml else [sys.executable, "-B", "-m", "daggerml"]
        self.watched, self.env = [], dict(os.environ)

    def native(self):
        result = []
        for path in self.watched:
            child = subprocess.run([self.args.scanner, path], check=True, capture_output=True)
            result.append((digest(child.stdout), digest((path / "data.mdb").read_bytes()), child.stdout))
        return result

    def observe(self, label, repository, command, *, globals=(), state=None, text=False, call=None):
        sidecar = repository / SIDECAR
        before, native_before = snapshot(sidecar), self.native()
        outside_before = snapshot(self.work / "outside")
        state_before = snapshot(state) if state else []
        lock = repository / "lock.mdb"
        lock_before = lock.read_bytes() if lock.exists() else b""
        marker = repository / "data.mdb"
        marker_before = marker.read_bytes() if marker.exists() else b""
        argv = ["-R", str(repository), *map(str, globals), *([] if text else ["--json"]), *map(str, command)]
        if call is None:
            child = subprocess.run([*self.command, *argv], env=self.env,
                                   capture_output=True, text=True, encoding="utf-8", timeout=90)
        else:
            stdout, stderr = io.StringIO(), io.StringIO()
            with redirect_stdout(stdout), redirect_stderr(stderr):
                code = call(argv)
            child = subprocess.CompletedProcess(argv, code, stdout.getvalue(), stderr.getvalue())
        self.last_command = {"label": label, "argv": argv, "code": child.returncode,
                             "stdout": child.stdout, "stderr": child.stderr}
        marker_after = marker.read_bytes() if marker.exists() else b""
        lock_after = lock.read_bytes() if lock.exists() else b""
        after = snapshot(sidecar)
        result = json.loads(child.stdout) if child.stdout and not text else {}
        status = re.search(r"\b(?:invalid_[a-z_]+|not_found|storage_error|integrity_error|paused|interrupted)\b", child.stderr)
        files_before = {name: value for name, kind, value in before if kind == "file"}
        files_after = {name: value for name, kind, value in after if kind == "file"}
        pieces = result.get("pieces", {})
        manifests = result.get("manifests", {})
        temporary = result.get("temporary", {})
        issues = result.get("issues", [])
        native_after = self.native()
        changed_refs, ref_values = [], []
        for path, old, new in zip(self.watched, native_before, native_after):
            def refs(data):
                rows = {}
                for line in data.splitlines():
                    key, value = line.split()
                    key = bytes.fromhex(key.decode()).decode("ascii", errors="replace")
                    if key.startswith("refs/"):
                        rows[key] = value.decode()
                return rows
            old_refs, new_refs = refs(old[2]), refs(new[2])
            for key in sorted(old_refs.keys() | new_refs.keys()):
                if old_refs.get(key) != new_refs.get(key):
                    changed_refs.append(path.name + ":" + key)
                    value = new_refs.get(key, "ABSENT")
                    ref_values.append("ROOT" if value == getattr(self, "root", "") else value)
        row = {"label": label, "code": child.returncode, "status": status[0] if status else child.stderr.strip(),
               "stdoutBytes": len(child.stdout.encode()), "keys": sorted(result),
               "canonical": text or not child.stdout or child.stdout == json.dumps(
                   result, sort_keys=True, separators=(",", ":"), ensure_ascii=True, allow_nan=False) + "\n",
               "nativeSame": native_before == native_after, "sidecarSame": before == after,
               "changedRefs": changed_refs, "refValues": ref_values,
               "outsideSame": outside_before == snapshot(self.work / "outside"),
               "stateSame": state_before == (snapshot(state) if state else []),
               "lockSame": lock_before == lock_after, "markerSame": marker_before == marker_after,
               "removed": sorted(files_before.keys() - files_after.keys()),
               "added": sorted(files_after.keys() - files_before.keys()),
               "modified": sorted(name for name in files_before.keys() & files_after.keys()
                                  if files_before[name] != files_after[name]),
               "remaining": sorted(files_after), "present": result.get("present", False),
               "allowed": result.get("cleanup_allowed", False), "issues": len(issues),
               "token": isinstance(result.get("token"), str) and bool(re.fullmatch("[0-9a-f]{64}", result["token"])),
               "nullToken": result.get("token") is None,
               "pieceCount": pieces.get("count", -1), "pieceBytes": pieces.get("bytes", -1),
               "manifestCount": manifests.get("count", -1), "manifestBytes": manifests.get("bytes", -1),
               "temporaryFiles": temporary.get("files", -1), "temporaryDirectories": temporary.get("directories", -1),
               "temporaryBytes": temporary.get("bytes", -1),
               "removedFiles": result.get("removed_files", -1),
               "removedDirectories": result.get("removed_directories", -1),
               "removedBytes": result.get("removed_bytes", -1),
               "profile": result.get("profile", ""),
               "pathOutput": "SIDECAR" if result.get("path") == str(sidecar.absolute()) else result.get("path", ""),
               "pieceKeys": sorted(pieces), "manifestKeys": sorted(manifests), "temporaryKeys": sorted(temporary),
               "countTypes": [type(value).__name__ for value in [pieces.get("count"), pieces.get("bytes"),
                   manifests.get("count"), manifests.get("bytes"), temporary.get("files"),
                   temporary.get("directories"), temporary.get("bytes")]],
               "issueKeys": [sorted(issue) for issue in issues],
               "issuePaths": ["PIECE" if issue["path"] == getattr(self, "first_piece", "") else
                   "MANIFEST" if issue["path"] == getattr(self, "first_manifest", "") else issue["path"] for issue in issues],
               "issueReasons": [issue["reason"] for issue in issues],
               "temporaryPaths": temporary.get("paths", []),
               "expectedPieceBytes": self.piece_bytes, "expectedManifestBytes": self.manifest_bytes,
               "expectedFiles": self.expected_files,
               "outputId": result.get("id", "") == getattr(self, "root", "")}
        self.rows.append(row)
        return result


def workflow(o):
    source, remote, local, admin = (o.work / name for name in ("source", "remote", "local", "admin"))
    ids, base_stream = seed(source)
    for path in (remote, local, admin):
        with repo(path, True):
            pass
    # Native inventory must survive staging cleanup independently of the new
    # merge payload. This root retains the receiver's five base records.
    with repo(remote) as handle:
        import_expected(handle, base_stream, b"base", None)
    for path in (source, local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"upstream", b"filesystem", {"repository": str(remote)})
    o.watched = [source, remote, local, admin]
    o.root = ids["merge"].hex()
    o.piece_bytes, o.manifest_bytes, o.expected_files = -1, -1, []
    state = o.work / "push-state"
    o.observe("prepare", source, ["prepare", "upstream", "review", "--source-id", o.root,
              "--expected", "absent", "--operation-id", "staging-op", "--state", state])
    capture = state / "data"
    piece_paths = sorted((capture / "pieces").iterdir())
    manifest_paths = sorted((capture / "manifests").iterdir())
    o.first_piece = "pieces/" + piece_paths[0].name
    o.first_manifest = "manifests/" + manifest_paths[0].name
    o.piece_bytes = sum(path.stat().st_size for path in piece_paths)
    o.manifest_bytes = sum(path.stat().st_size for path in manifest_paths)
    o.expected_files = sorted(["pieces/" + path.name for path in piece_paths] +
                              ["manifests/" + path.name for path in manifest_paths] + list(TEMPS))
    shutil.copytree(capture, admin / SIDECAR)
    for relative, value in TEMPS.items():
        path = admin / SIDECAR / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(value)
    clean = o.observe("inspect", admin, ["staging", "inspect"], state=state)
    o.observe("inspect-text", admin, ["staging", "inspect"], state=state, text=True)
    token = clean["token"]
    o.observe("missing-guard", admin, ["staging", "cleanup", "--quiescent"], state=state)
    o.observe("missing-quiescence", admin, ["staging", "cleanup", "--expected", token], state=state)
    o.observe("bad-token", admin, ["staging", "cleanup", "--expected", "zz", "--quiescent"], state=state)
    o.observe("wrong-token", admin, ["staging", "cleanup", "--expected", "0" * 64, "--quiescent"], state=state)
    (admin / SIDECAR / ".receive-abcdefgh/piece").write_bytes(b"other")
    o.observe("changed-token", admin, ["staging", "cleanup", "--expected", token, "--quiescent"], state=state)
    # Restore fixture bytes, not a protocol repair. File identity/time still
    # changes the token; obtain a fresh observation before guarded deletion.
    (admin / SIDECAR / ".receive-abcdefgh/piece").write_bytes(b"piece")
    fresh = o.observe("reinspect", admin, ["staging", "inspect"], state=state)
    o.observe("cleanup", admin, ["staging", "cleanup", "--expected", fresh["token"], "--quiescent"], state=state)
    empty = o.observe("empty-inspect", admin, ["staging", "inspect"], state=state)
    o.observe("empty-cleanup", admin, ["staging", "cleanup", "--expected", empty["token"], "--quiescent"], state=state)
    o.observe("unexpected-state", admin, ["staging", "inspect", "--state", state], state=state)
    o.observe("unexpected-remote", admin, ["staging", "inspect", "--remote", "upstream"], state=state)
    o.observe("unexpected-runtime", admin, ["staging", "inspect"], globals=["--piece-budget", "1"], state=state)
    outside = o.work / "outside"
    outside.mkdir()
    (outside / "keep").write_bytes(b"unrelated")
    cases = ("unknown", "nested-unknown", "malformed-name", "corrupt-piece", "corrupt-manifest", "hardlink", "link", "root-link")
    for label in cases:
        path = o.work / label
        with repo(path, True):
            pass
        o.watched.append(path)
        sidecar = path / SIDECAR
        if label == "root-link":
            junction(outside, sidecar)
        else:
            shutil.copytree(capture, sidecar)
            if label == "unknown":
                (sidecar / "keep").write_bytes(b"unknown")
            elif label == "nested-unknown":
                (sidecar / ".receive-abcdefgh").mkdir()
                (sidecar / ".receive-abcdefgh/keep").write_bytes(b"unknown")
            elif label == "malformed-name":
                (sidecar / "pieces/not-a-digest").write_bytes(b"unknown")
            elif label == "corrupt-piece":
                (sidecar / "pieces" / piece_paths[0].name).write_bytes(b"damaged")
            elif label == "corrupt-manifest":
                (sidecar / "manifests" / manifest_paths[0].name).write_bytes(b"damaged")
            elif label == "hardlink":
                (sidecar / "pieces" / piece_paths[0].name).unlink()
                os.link(piece_paths[0], sidecar / "pieces" / piece_paths[0].name)
            elif label == "link":
                junction(outside, sidecar / ".receive-abcdefgh")
        o.observe(label + "-inspect", path, ["staging", "inspect"], state=state)
        o.observe(label + "-cleanup", path, ["staging", "cleanup", "--expected", token, "--quiescent"], state=state)
    # Release the fixture hardlink before using the capture as a sync source.
    (o.work / "hardlink" / SIDECAR / "pieces" / piece_paths[0].name).unlink()
    missing = o.work / "missing"
    o.observe("missing-repository", missing, ["staging", "inspect"], state=state)
    from daggerml import cli, _staging_admin as staging
    fake = o.work / "marker-only"
    fake.mkdir()
    (fake / "data.mdb").write_bytes(b"not an LMDB database; filesystem marker only")
    (fake / "lock.mdb").write_bytes(b"untouched lock marker")
    def no_native(argv):
        with patch.object(core, "repo_open", side_effect=AssertionError("LMDB open")), \
             patch.object(core, "repo_open_readonly", side_effect=AssertionError("LMDB readonly open")):
            return cli.main(argv)
    empty = o.observe("no-native-inspect", fake, ["staging", "inspect"], call=no_native)
    o.observe("no-native-cleanup", fake, ["staging", "cleanup", "--expected", empty["token"], "--quiescent"], call=no_native)
    for label, exception in (("delete-fault", OSError("injected deletion failure")),
                             ("interrupt", KeyboardInterrupt())):
        path = o.work / label
        with repo(path, True):
            pass
        o.watched.append(path)
        shutil.copytree(capture, path / SIDECAR)
        inspected = o.observe(label + "-inspect", path, ["staging", "inspect"])
        original, calls = staging._Directory.unlink, []
        def invoke(argv):
            def unlink(directory, name):
                calls.append(name)
                if len(calls) == 2:
                    raise exception
                return original(directory, name)
            with patch.object(staging._Directory, "unlink", unlink):
                return cli.main(argv)
        o.observe(label, path, ["staging", "cleanup", "--expected", inspected["token"], "--quiescent"], call=invoke)
        inspected = o.observe(label + "-reinspect", path, ["staging", "inspect"])
        o.observe(label + "-retry", path, ["staging", "cleanup", "--expected", inspected["token"], "--quiescent"])
    o.observe("paused-push", source, ["push", "--state", state], globals=["--piece-budget", "1"], state=state)
    paused = o.observe("paused-inspect", remote, ["staging", "inspect"], state=state)
    o.observe("paused-cleanup", remote, ["staging", "cleanup", "--expected", paused["token"], "--quiescent"], state=state)
    o.observe("resumed-push", source, ["resume", "--state", state], state=state)
    fetch_state = o.work / "fetch-state"
    o.observe("paused-fetch", local, ["fetch", "upstream", "review", "--source-id", o.root,
              "--expected", "absent", "--state", fetch_state], globals=["--piece-budget", "1"])
    # Change the current source head after selection. Recovery must use the
    # exact saved merge root, not recapture the now-current base tip.
    with repo(remote) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            core.txn_ref_update(txn, b"review", ids["base"])
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    selected = o.observe("fetch-source-inspect", remote, ["staging", "inspect"], state=fetch_state)
    o.observe("fetch-source-cleanup", remote, ["staging", "cleanup", "--expected", selected["token"], "--quiescent"], state=fetch_state)
    o.observe("resumed-fetch", local, ["resume", "--state", fetch_state])
    selected = o.observe("receipt-source-inspect", remote, ["staging", "inspect"], state=state)
    o.observe("receipt-source-cleanup", remote, ["staging", "cleanup", "--expected", selected["token"], "--quiescent"], state=state)
    shutil.rmtree(state / "data")
    source.rename(o.work / "retired-source")
    o.watched[0] = o.work / "retired-source"
    o.observe("historical-lookup", local, ["lookup", "--state", state], state=state)
    ssh_remote, ssh_local = o.work / "ssh-remote", o.work / "ssh-local"
    for path in (ssh_remote, ssh_local):
        with repo(path, True):
            pass
        o.watched.append(path)
    retired = o.work / "retired-source"
    for path in (retired, ssh_local):
        with repo(path) as handle:
            remotes.add_remote(handle, b"sshupstream", b"ssh", {"host": "staging-fixture"})
    o.env.update(DML_TEST_CLI_SSH_REPO=str(ssh_remote), DML_TEST_CLI_SSH_LOG=str(o.work / "ssh.jsonl"))
    ssh_state, ssh_fetch = o.work / "ssh-push-state", o.work / "ssh-fetch-state"
    o.observe("ssh-prepare", retired, ["prepare", "sshupstream", "review", "--source-id", o.root,
              "--expected", "absent", "--operation-id", "ssh-staging-op", "--state", ssh_state])
    o.observe("paused-ssh-push", retired, ["push", "--state", ssh_state], globals=["--piece-budget", "1"])
    selected = o.observe("ssh-push-inspect", ssh_remote, ["staging", "inspect"], state=ssh_state)
    o.observe("ssh-push-cleanup", ssh_remote, ["staging", "cleanup", "--expected", selected["token"], "--quiescent"], state=ssh_state)
    o.observe("resumed-ssh-push", retired, ["resume", "--state", ssh_state])
    o.observe("paused-ssh-fetch", ssh_local, ["fetch", "sshupstream", "review", "--source-id", o.root,
              "--expected", "absent", "--state", ssh_fetch], globals=["--piece-budget", "1"])
    selected = o.observe("ssh-fetch-inspect", ssh_remote, ["staging", "inspect"], state=ssh_fetch)
    o.observe("ssh-fetch-cleanup", ssh_remote, ["staging", "cleanup", "--expected", selected["token"], "--quiescent"], state=ssh_fetch)
    o.observe("resumed-ssh-fetch-rejected", ssh_local, ["resume", "--state", ssh_fetch])
    o.observe("fresh-ssh-fetch", ssh_local, ["fetch", "sshupstream", "review", "--source-id", o.root,
              "--expected", "absent", "--state", o.work / "fresh-ssh-fetch-state"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    parser.add_argument("--ssh-exe", type=Path, required=True)
    parser.add_argument("--dml", type=Path)
    parser.add_argument("--evidence", type=Path)
    args = parser.parse_args()
    args.scanner, args.rules = args.scanner.absolute(), args.rules.absolute()
    args.dml = args.dml.absolute() if args.dml else None
    with TemporaryDirectory(prefix="dml-staging-workflow-") as temporary:
        directory = Path(temporary).resolve()
        observer = Observer(directory, args)
        executables = directory / "bin"
        executables.mkdir()
        shutil.copy2(args.ssh_exe, executables / ("ssh.exe" if os.name == "nt" else "ssh"))
        observer.env.update(PATH=str(executables) + os.pathsep + os.environ["PATH"],
                            DML_TEST_PYTHON=sys.executable,
                            DML_TEST_CLI_SSH_FIXTURE=str(Path(__file__).with_name("cli_ssh_fixture.py").absolute()))
        try:
            workflow(observer)
        except BaseException:
            print("Partial staging workflow observations:\n" + json.dumps(
                {"attempts": observer.rows, "last_command": getattr(observer, "last_command", None)},
                indent=2, ensure_ascii=True), file=sys.stderr)
            raise
        finally:
            observations = [{"attempts": observer.rows}]
            if args.evidence:
                args.evidence.write_text(json.dumps(observations, indent=2) + "\n", encoding="utf-8")
        verdict_dir = Path(temporary) / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules, verdict_dir, observations)
        histories = [[{"op": row["label"], "args": []} for row in observer.rows]]
        check_verdicts(histories, observations, verdicts)
    print("Local external staging workflow accepted by Quint.")


if __name__ == "__main__":
    main()

"""Observe adversarial incremental inventory/manifest/SSH boundaries."""
import argparse
import hashlib
import json
from pathlib import Path
import sys
import subprocess
from tempfile import TemporaryDirectory

from daggerml import core, incremental_sync as app, full_sync
from daggerml._incremental_files import Manifest, capture
from daggerml._sync_files import Files, SyncError, HEADER, encoded, repository
from daggerml._incremental_ssh import SSHEndpoint
from daggerml._sync_ssh import read_message, write_message
from run_full_sync import seed, repo
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

MODES = ("lying-inventory", "missing-after-probe", "corrupt-after-probe", "typed-row", "thin-native",
         "second-parent", "divergent", "cache-filesystem-fetch",
         "m1-capability", "m1-manifest", "inventory-ack", "inventory-bad-ack", "inventory-truncated", "inventory-nonzero", "ssh-features", "ssh-fallback")


def relay(mode):
    request = read_message(sys.stdin.buffer)
    if mode.startswith("ssh-"):
        if request != {"op": "capabilities", "profile": app.PROFILE}:
            return 8
        caps = app.capabilities("44" * 32)
        if mode == "ssh-features":
            caps = {**caps, "features": ["has_batch", "list_heads"], "batch_max": 256}
        write_message(sys.stdout.buffer, {"ok": caps})
        if mode == "ssh-features":
            batch = read_message(sys.stdin.buffer, 64 << 10)
            if batch != {"op": "has_batch", "kind": "pieces", "items": [
                    {"digest": "11" * 32, "size": 1}, {"digest": "22" * 32, "size": 2}]}:
                return 8
            write_message(sys.stdout.buffer, {"ok": [True, False]})
            if read_message(sys.stdin.buffer) != {"op": "list_heads"}:
                return 8
            write_message(sys.stdout.buffer, {"ok": {"review": "33" * 16}})
        else:
            for digest, size, exists in (("11" * 32, 1, True), ("22" * 32, 2, False)):
                if read_message(sys.stdin.buffer) != {"op": "has", "kind": "pieces", "digest": digest,
                                                     "size": size, "scope": None}:
                    return 8
                write_message(sys.stdout.buffer, {"ok": exists})
        if read_message(sys.stdin.buffer) != {"op": "close"}:
            return 8
        write_message(sys.stdout.buffer, {"ok": None})
        return 0
    if mode == "inventory-truncated":
        sys.stdout.buffer.write(b'{"ok":')
        sys.stdout.buffer.flush()
        return 0
    write_message(sys.stdout.buffer, {"ok": 1 if mode == "inventory-bad-ack" else None})
    try:
        close = read_message(sys.stdin.buffer)
    except SyncError:
        return 0
    if request != {"op": "inventory", "manifest_sha256": "33" * 32} or close != {"op": "close"}:
        return 8
    write_message(sys.stdout.buffer, {"ok": None})
    return 7 if mode == "inventory-nonzero" else 0


def observe(mode, directory, scanner):
    status = "ok"
    batch, heads = [], []
    published, native_before, native_after = False, "", ""
    try:
        if mode.startswith("ssh-"):
            with SSHEndpoint("fixture", None, 10, ssh_command=(sys.executable, "-B", str(Path(__file__).absolute()),
                                                             "--relay", mode)) as peer:
                app.check_capabilities(peer.capabilities())
                batch = peer.has_batch("pieces", [("11" * 32, 1), ("22" * 32, 2)])
                # Catch locally unsupported enumeration so the legacy session
                # still performs the clean close exchange observed by relay.
                try:
                    heads = [name + ":" + tip for name, tip in peer.list_heads().items()]
                except SyncError as error:
                    status = error.status
        elif mode.startswith("inventory-"):
            with SSHEndpoint("fixture", None, 10, ssh_command=(sys.executable, "-B", str(Path(__file__).absolute()),
                                                             "--relay", mode)) as peer:
                peer.inventory("33" * 32)
            return {"mode": mode, "status": status, "published": False, "unchanged": True, "batch": [], "heads": []}
        elif mode == "m1-capability":
            app.check_capabilities(full_sync.capabilities("44" * 32))
        elif not mode.startswith("ssh-"):
            source, dest = directory / "source", directory / "dest"
            ids, base = seed(source)
            with repo(dest, True) as handle:
                if mode == "thin-native":
                    with repo(source) as handle_source:
                        closure = core.repo_export_commit(handle_source, ids["merge"])
                    core.repo_import_commit_expected(handle, closure, b"private", None)
                else:
                    core.repo_import_commit_expected(handle, base, b"private", None)
            native_before = subprocess.run([scanner, dest], check=True, capture_output=True).stdout.hex()
            if mode == "cache-filesystem-fetch":
                state = directory / "invalid-cache-state"
                child = subprocess.run([sys.executable, "-B", "-m", "daggerml.incremental_sync", "--manifest-cache",
                                        str(directory / "cache"), "fetch", str(state), ids["merge"].hex(), str(dest),
                                        "upstream", "private", "absent", "--backend", "filesystem", "--repository", str(source)],
                                       capture_output=True, text=True, timeout=30)
                status = child.stderr.strip().split(": ")[-1]
                return {"mode": mode, "status": status, "published": state.exists(),
                        "unchanged": child.returncode == 1 and not child.stdout and not state.exists(), "batch": [], "heads": []}
            data = Files(directory / "capture")
            manifest = capture(source, ids["side"] if mode == "divergent" else ids["merge"], data, app.MAP_SIZE)
            intent = {"profile": app.PROFILE, "action": "push", "target": {"backend": "filesystem", "repository": str(dest)},
                      "ref": "review", "expected": None, "root": manifest.root, "stream_sha256": manifest.stream_hash,
                      "manifest_sha256": manifest.digest, "operation_id": "op"}
            if mode in ("second-parent", "divergent"):
                intent.update(ref="private", expected=ids["base"].hex())
            if mode in ("typed-row", "thin-native", "m1-manifest"):
                rows = manifest.path.read_bytes().splitlines(keepends=True)
                if mode == "typed-row":
                    parts = rows[1].split()
                    parts[0] = b"3" if parts[0] != b"3" else b"2"
                    rows[1] = b" ".join(parts) + b"\n"
                elif mode == "m1-manifest":
                    rows[0] = rows[0].replace(b"DMLM 2 ", b"DMLM 1 ")
                else:
                    removed = rows.pop(1).split()
                    header = rows[0].split()
                    count, total = int(header[3]) - 1, int(header[4]) - int(removed[3])
                    digest = hashlib.sha256(HEADER.pack(b"DMLL", 1, ids["merge"], count))
                    for row in rows[1:]:
                        digest.update(data.path("pieces", row.split()[2].decode()).read_bytes())
                    rows[0] = b" ".join((b"DMLM", b"2", header[2], str(count).encode(), str(total).encode(),
                                             str(total - 32).encode(), digest.hexdigest().encode())) + b"\n"
                raw = b"".join(rows)
                digest = hashlib.sha256(raw).hexdigest()
                from io import BytesIO
                data.put("manifests", digest, len(raw), BytesIO(raw))
                manifest = Manifest(data.path("manifests", digest), digest)
                intent.update(manifest_sha256=digest, stream_sha256=manifest.stream_hash)
            remote = app.LocalEndpoint(dest)
            if mode == "lying-inventory":
                original_has = remote.has
                remote.has = lambda kind, digest, size=None: True if kind == "pieces" else original_has(kind, digest, size)
                remote.inventory = lambda digest: None
            app._copy_push(remote, data, manifest)
            if mode in ("missing-after-probe", "corrupt-after-probe"):
                piece = next((dest / ".dml-incremental-sync-v1" / "pieces").glob("[0-9a-f]" * 64))
                if mode == "missing-after-probe":
                    piece.unlink()
                else:
                    piece.write_bytes(piece.read_bytes()[:-1])
            remote.publish(intent)
            published = True
    except core.Error as error:
        status = error.args[0]
    except SyncError as error:
        status = error.status
    finally:
        if (directory / "dest" / "data.mdb").exists():
            native_after = subprocess.run([scanner, directory / "dest"], check=True, capture_output=True).stdout.hex()
    return {"mode": mode, "status": status, "published": published, "unchanged": native_before == native_after,
            "batch": batch, "heads": heads}


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--relay":
        raise SystemExit(relay(sys.argv[2]))
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-incremental-protocol-") as tmp:
        directory = Path(tmp)
        rows = []
        for mode in MODES:
            work = directory / mode
            work.mkdir()
            rows.append(observe(mode, work, args.scanner.absolute()))
        observations = [{"attempts": rows}]
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in MODES]], observations, verdicts)
    print("incremental inventory and protocol boundaries accepted by Quint")


if __name__ == "__main__":
    main()

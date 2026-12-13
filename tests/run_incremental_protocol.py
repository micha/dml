"""Observe adversarial incremental inventory/manifest/SSH boundaries."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import subprocess
from tempfile import TemporaryDirectory

from daggerml import core, remotes, _incremental_sync as app
from native_stream_helpers import export_commit, import_expected
from daggerml._incremental_files import Manifest, capture
from daggerml._sync_files import Files, SyncError, encoded, repository
from fixture_streams import HEADER
from daggerml._incremental_ssh import SSHEndpoint
from daggerml._sync_ssh import read_message, write_message
from sync_test_helpers import seed, repo
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

MODES = ("lying-inventory", "missing-after-probe", "corrupt-after-probe", "typed-row", "thin-native",
         "second-parent", "divergent", "cache-filesystem-fetch",
         "m1-capability", "m1-manifest", "inventory-ack", "inventory-bad-ack", "inventory-truncated", "inventory-nonzero", "ssh-features", "ssh-scalar-only")
FRAME_MODES = ("ssh-list-heads-large", "ssh-list-heads-server-overlimit", "ssh-list-heads-wire-overlimit", "scalar-reply-overlimit",
               "batch-reply-overlimit", "scalar-request-overlimit", "batch-request-overlimit", "heads-request-overlimit")


def frame_relay(mode):
    source, destination = sys.stdin.buffer, sys.stdout.buffer
    if read_message(source) != {"op": "capabilities", "profile": app.PROFILE}:
        return 8
    caps = {**app.capabilities("44" * 32, typed_refs=True),
            "features": ["has_batch", "list_heads", "push_receipts", "atomic_batch"], "batch_max": 256}
    if mode == "scalar-reply-overlimit":
        value, maximum = caps, 4096
    else:
        write_message(destination, {"ok": caps})
        request = read_message(source, 64 << 10)
        if mode == "batch-reply-overlimit":
            if request != {"op": "has_batch", "kind": "pieces", "items": [{"digest": "11" * 32, "size": 1}]}:
                return 8
            value, maximum = [False], 64 << 10
        else:
            if request != {"op": "list_heads"}:
                return 8
            value, maximum = {}, 10 << 20
    # Deliberately bypass the production writer: valid JSON plus whitespace
    # exceeds the wire bound by one byte, including its reply envelope.
    data = encoded({"ok": value})
    destination.write(data + b" " * (maximum + 1 - len(data)) + b"\n")
    destination.flush()
    try:
        request = read_message(source)
    except SyncError:
        return 0
    if request != {"op": "close"}:
        return 8
    write_message(destination, {"ok": None})
    return 0


def heads_repository(path, count):
    ids, _ = seed(path)
    # Max-length names make the over-limit fixture practical without changing
    # native or application name limits. Reverse insertion checks ordering.
    expected = {f"head-{index:05d}-" + "x" * 117: ids["base"].hex() for index in range(count)}
    with repo(path) as handle:
        txn = core.txn_begin(handle, core.TXN_WRITE)
        try:
            for name in reversed(expected):
                core.txn_ref_create(txn, name.encode("ascii"), ids["base"])
            for name, tip in ids.items():
                core.txn_ref_delete_expected(txn, name.encode("ascii"), tip)
            core.txn_commit(txn)
        finally:
            core.txn_abort(txn)
    return expected


def observe_frame(mode, directory, scanner):
    real = mode in ("ssh-list-heads-large", "ssh-list-heads-server-overlimit", "scalar-request-overlimit", "batch-request-overlimit", "heads-request-overlimit")
    expected, result, batch = {}, {}, []
    status, clean, reaped = "ok", False, False
    peer = None
    path = directory / "repository"
    script = str(Path(__file__).absolute())

    def inventory():
        return hashlib.sha256(subprocess.run([scanner, path], check=True, capture_output=True).stdout).hexdigest()

    if real:
        count = 8000 if mode == "ssh-list-heads-large" else 64000 if mode == "ssh-list-heads-server-overlimit" else 1
        expected = heads_repository(path, count)
        before = inventory()
    try:
        if mode.endswith("request-overlimit"):
            if mode == "heads-request-overlimit":
                request = encoded({"op": "list_heads"})
                request += b" " * (4097 - len(request))
            else:
                request = encoded({"op": "tip", "ref": "x" * 4096} if mode == "scalar-request-overlimit" else
                                  {"op": "has_batch", "kind": "pieces", "items": [{"digest": "x" * (64 << 10), "size": 1}]})
            child = subprocess.run([sys.executable, "-B", script, "--serve", str(path)],
                                   input=encoded({"op": "capabilities", "profile": app.PROFILE}) + b"\n" + request + b"\n",
                                   capture_output=True, timeout=60)
            reaped = True
            replies = [json.loads(line) for line in child.stdout.splitlines()]
            last = replies[-1] if replies else {}
            status = last.get("error", "missing-error")
            clean = child.returncode == 0 and len(replies) == 2 and last == {"error": status, "terminal": True}
        else:
            command = (sys.executable, "-B", script, "--serve", str(path)) if real else (
                sys.executable, "-B", script, "--frame-relay", mode)
            with SSHEndpoint("fixture", None, 60, ssh_command=command) as peer:
                app.check_capabilities(peer.capabilities())
                if mode == "ssh-list-heads-large":
                    # The valid >4-KiB batch request still fits its 64-KiB bound.
                    batch = peer.has_batch("pieces", [(f"{index:064x}", 1) for index in range(256)])
                elif mode == "batch-reply-overlimit":
                    batch = peer.has_batch("pieces", [("11" * 32, 1)])
                result = peer.list_heads()
    except SyncError as error:
        status = error.status
    finally:
        if peer is not None:
            reaped = peer.process.poll() is not None
            clean = reaped and peer.process.returncode == 0
    return {"mode": mode, "status": status, "fixtureBytes": len(encoded({"ok": expected})) if real else 0,
            "replyBytes": len(encoded({"ok": result})) if result else 0, "headCount": len(result),
            "headsExact": bool(result) and result == expected,
            "headsSorted": bool(result) and list(result) == sorted(expected),
            "batchCount": len(batch), "batchAllAbsent": bool(batch) and all(value is False for value in batch),
            "clean": clean, "reaped": reaped, "unchanged": not real or before == inventory()}


def relay(mode):
    request = read_message(sys.stdin.buffer)
    if mode.startswith("ssh-"):
        if request != {"op": "capabilities", "profile": app.PROFILE}:
            return 8
        caps = {**app.capabilities("44" * 32, typed_refs=True),
                "features": ["has_batch", "list_heads", "push_receipts", "atomic_batch"], "batch_max": 256}
        if mode == "ssh-scalar-only":
            caps["features"].remove("has_batch")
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
        # A scalar-only peer must receive no probes or staging after negotiation.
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
                heads = [name + ":" + tip for name, tip in peer.list_heads().items()]
        elif mode.startswith("inventory-"):
            with SSHEndpoint("fixture", None, 10, ssh_command=(sys.executable, "-B", str(Path(__file__).absolute()),
                                                             "--relay", mode)) as peer:
                peer.inventory("33" * 32)
            return {"mode": mode, "status": status, "published": False, "unchanged": True, "batch": [], "heads": []}
        elif mode == "m1-capability":
            app.check_capabilities({**app.capabilities("44" * 32), "profile": "dml-full-sync-v1", "inventory_scope": "whole-stream"})
        elif not mode.startswith("ssh-"):
            source, dest = directory / "source", directory / "dest"
            ids, base = seed(source)
            with repo(dest, True) as handle:
                if mode == "thin-native":
                    with repo(source) as handle_source:
                        closure = export_commit(handle_source, ids["merge"])
                    import_expected(handle, closure, b"private", None)
                else:
                    import_expected(handle, base, b"private", None)
            native_before = subprocess.run([scanner, dest], check=True, capture_output=True).stdout.hex()
            if mode == "cache-filesystem-fetch":
                state = directory / "invalid-cache-state"
                with repo(dest) as handle:
                    remotes.add_remote(handle, b"upstream", b"filesystem", {"repository": str(source)})
                before_cli = subprocess.run([scanner, dest], check=True, capture_output=True).stdout
                child = subprocess.run([sys.executable, "-B", "-m", "daggerml", "-R", str(dest), "--manifest-cache",
                                        str(directory / "cache"), "fetch", "upstream", "private", "--source-id",
                                        ids["merge"].hex(), "--expected", "absent", "--state", str(state)],
                                       capture_output=True, text=True, timeout=30)
                status = "invalid_argument" if "invalid_argument:" in child.stderr else child.stderr.strip()
                after_cli = subprocess.run([scanner, dest], check=True, capture_output=True).stdout
                return {"mode": mode, "status": status, "published": state.exists(),
                        "unchanged": child.returncode == 2 and not child.stdout and not state.exists()
                                     and before_cli == after_cli, "batch": [], "heads": []}
            data = Files(directory / "capture")
            manifest = capture(source, ids["side"] if mode == "divergent" else ids["merge"], data, app.MAP_SIZE)
            from operation_fixtures import scalar, selection, alter_scalar
            intent = scalar("push", {"backend": "filesystem", "repository": str(dest)}, "head", "review",
                            None, selection(manifest), operation_id="op")
            if mode in ("second-parent", "divergent"):
                intent = alter_scalar(intent, ref="private", expected=ids["base"].hex())
            if mode in ("typed-row", "thin-native", "m1-manifest"):
                rows = manifest.path.read_bytes().splitlines(keepends=True)
                if mode == "typed-row":
                    parts = rows[2].split()
                    parts[0] = b"3" if parts[0] != b"3" else b"2"
                    rows[2] = b" ".join(parts) + b"\n"
                elif mode == "m1-manifest":
                    rows[0] = rows[0].replace(b"DMLM 1 ", b"DMLM 2 ")
                else:
                    removed = rows.pop(2).split()
                    header = rows[0].split()
                    count, total = int(header[3]) - 1, int(header[4]) - int(removed[3])
                    digest = hashlib.sha256(HEADER.pack(b"DMLL", 1, 1, 0, count) + ids["merge"])
                    for row in rows[2:]:
                        digest.update(data.path("pieces", row.split()[2].decode()).read_bytes())
                    rows[0] = b" ".join((b"DMLM", b"1", b"1", str(count).encode(), str(total).encode(),
                                             digest.hexdigest().encode())) + b"\n"
                raw = b"".join(rows)
                digest = hashlib.sha256(raw).hexdigest()
                from io import BytesIO
                data.put("manifests", digest, len(raw), BytesIO(raw))
                manifest = Manifest(data.path("manifests", digest), digest)
                intent = alter_scalar(intent, manifest_sha256=digest, stream_sha256=manifest.stream_hash)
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
    if len(sys.argv) > 2 and sys.argv[1] == "--frame-relay":
        raise SystemExit(frame_relay(sys.argv[2]))
    if len(sys.argv) > 2 and sys.argv[1] == "--serve":
        from daggerml._incremental_ssh import serve
        os.environ["SSH_ORIGINAL_COMMAND"] = app.COMMAND
        serve(sys.argv[2], app.MAP_SIZE)
        return
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("scanner", type=Path)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory(prefix="dml-incremental-protocol-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        rows = []
        for mode in MODES:
            work = directory / mode
            work.mkdir()
            rows.append(observe(mode, work, args.scanner.absolute()))
        frames = []
        for mode in FRAME_MODES:
            work = directory / mode
            work.mkdir()
            frames.append(observe_frame(mode, work, args.scanner.absolute()))
        observations = [{"attempts": rows, "frames": frames}]
        verdict_dir = directory / "verdicts"
        verdict_dir.mkdir()
        verdicts = evaluate(quint_command(args), args.rules.absolute(), verdict_dir, observations)
        check_verdicts([[{"op": mode, "args": []} for mode in (*MODES, *FRAME_MODES)]],
                       [{"attempts": rows + frames}], verdicts)
    print("incremental inventory and protocol boundaries accepted by Quint")


if __name__ == "__main__":
    main()

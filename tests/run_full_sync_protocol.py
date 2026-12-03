"""Observe malformed full-sync SSH replies through real subprocess pipes."""
import argparse
import hashlib
from pathlib import Path
import sys
from tempfile import TemporaryDirectory

from daggerml._sync_files import SyncError
from daggerml._sync_ssh import SSHEndpoint, read_message, write_message
from run_histories import add_quint_arguments, check_verdicts, evaluate, quint_command

ROOT = "00" * 16
OTHER = "11" * 16
MODES = ("valid", "wrong-publish", "unknown-status", "truncated", "bad-close", "trailing", "nonzero",
         "native-reject", "reject-nonzero", "terminal-reject", "terminal-nonzero", "wrong-lookup",
         "wrong-tip", "wrong-selection", "corrupt-get", "s3-prefix-877", "s3-prefix-878", "s3-constructor-878")


def relay(mode):
    source, destination = sys.stdin.buffer, sys.stdout.buffer
    request = read_message(source)
    if mode == "truncated":
        destination.write(b'{"ok":')
        destination.flush()
        return 0
    if mode in ("terminal-reject", "terminal-nonzero", "unknown-status"):
        write_message(destination, {"error": "invented_status" if mode == "unknown-status" else "invalid_state",
                                    "terminal": True})
        return 7 if mode == "terminal-nonzero" else 0
    if mode in ("native-reject", "reject-nonzero"):
        write_message(destination, {"error": "invalid_state", "terminal": False})
    elif mode == "wrong-selection":
        write_message(destination, {"ok": {"root": OTHER, "manifest_sha256": "22" * 32, "stream_sha256": "33" * 32}})
    elif mode == "wrong-tip":
        write_message(destination, {"ok": "not-an-id"})
    elif mode == "corrupt-get":
        write_message(destination, {"ok": {"size": 4}})
        destination.write(b"evil")
        destination.flush()
    else:
        write_message(destination, {"ok": OTHER if mode in ("wrong-publish", "wrong-lookup") else ROOT})
    try:
        close = read_message(source)
    except SyncError:
        return 0
    if request.get("op") not in ("publish", "lookup", "tip", "select", "get") or close != {"op": "close"}:
        return 8
    write_message(destination, {"ok": 1 if mode == "bad-close" else None})
    if mode == "trailing":
        destination.write(b"trailing")
        destination.flush()
    return 7 if mode in ("nonzero", "reject-nonzero") else 0


def observe(mode):
    result, status = "", "ok"
    try:
        if mode.startswith("s3-"):
            from daggerml.full_sync import validate_target
            from daggerml._sync_s3 import S3Endpoint
            length = 877 if mode == "s3-prefix-877" else 878
            prefix = "/".join(["a" * 127] * 6 + ["b" * (length - 768)])
            target = {"backend": "s3", "bucket": "dml-fixture", "prefix": prefix, "region": "us-east-1"}
            if mode != "s3-constructor-878":
                validate_target(target)
            # No SDK client is created and no network API is available.
            endpoint = S3Endpoint("dml-fixture", prefix, "us-east-1", 1 << 20, _client=object())
            endpoint.set_scope("44" * 32)
            return {"mode": mode, "status": "ok", "result": str(len(endpoint._key("pieces", "55" * 32)))}
        with SSHEndpoint("fixture", None, 10, ssh_command=(sys.executable, "-B", str(Path(__file__).absolute()),
                                                         "--relay", mode)) as peer:
            if mode == "wrong-lookup":
                result = peer.lookup({"root": ROOT})
            elif mode == "wrong-tip":
                result = peer.tip("main")
            elif mode == "wrong-selection":
                result = peer.select("main", ROOT)
            elif mode == "corrupt-get":
                result = str(peer.get("pieces", hashlib.sha256(b"good").hexdigest(), None, 4))
            else:
                result = peer.publish({"root": ROOT})
    except SyncError as error:
        status = error.status
        result = ""
    return {"mode": mode, "status": status, "result": result}


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "--relay":
        raise SystemExit(relay(sys.argv[2]))
    parser = argparse.ArgumentParser(description=__doc__)
    add_quint_arguments(parser)
    parser.add_argument("rules", type=Path)
    args = parser.parse_args()
    observations = [{"attempts": [observe(mode) for mode in MODES]}]
    histories = [[{"op": mode.replace("-", "_"), "args": []} for mode in MODES]]
    with TemporaryDirectory(prefix="dml-full-protocol-") as tmp:
        verdicts = evaluate(quint_command(args), args.rules.absolute(), Path(tmp), observations)
        check_verdicts(histories, observations, verdicts)
    print("full-sync SSH subprocess reply boundaries accepted by Quint")


if __name__ == "__main__":
    main()

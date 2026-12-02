"""Test-only pipe relay for real client and server processes, with controlled cuts."""

import json
import os
import struct
import subprocess
import sys
from pathlib import Path


HOST = "test-sync-host"
COMMAND = "dml-transfer-v1"


def relay(argv):
    request = sys.stdin.buffer.read()
    mode = os.environ["DML_TEST_SSH_MODE"]
    forwarded = request
    if mode == "cut_request":
        forwarded = request[:-1]
    elif mode == "extra_request":
        forwarded += b"!"
    elif mode in ("bad_marker", "bad_bundle"):
        marker_offset = 12 + struct.unpack_from("!H", request, 6)[0]
        if mode == "bad_marker":
            forwarded = request[:marker_offset] + b"\xff" + request[marker_offset + 1:]
        else:
            bundle_offset = marker_offset + (17 if request[marker_offset] == 1 else 1)
            forwarded = request[:bundle_offset] + b"!" + request[bundle_offset + 1:]
    result = subprocess.run(
        [sys.executable, "-B", "-m", "daggerml.ssh_transfer", "serve", os.environ["DML_TEST_SSH_REPO"]],
        env={**os.environ, "SSH_ORIGINAL_COMMAND": argv[-1]}, input=forwarded, capture_output=True, timeout=10,
    )
    response = result.stdout
    returned = response
    status = result.returncode
    if mode in ("cut_request", "drop_reply"):
        returned = b""
    elif mode == "cut_reply":
        returned = response[:-1]
    elif mode == "extra_reply":
        returned += b"!"
    elif mode == "wrong_tip":
        returned = response[:10] + b"\x00" * 16
    elif mode == "failed_exit":
        status = 255
    report = {
        "argvTail": argv[-3:], "requestSize": len(request), "sentSize": len(forwarded),
        "replyPrefix": response[:6].hex(), "replyLength": int.from_bytes(response[6:10], "big"),
        "replySize": len(response), "receivedSize": len(returned),
        "serverCode": result.returncode, "relayCode": status,
    }
    with Path(os.environ["DML_TEST_SSH_REPORT"]).open("a", encoding="utf-8") as log:
        log.write(json.dumps(report) + "\n")
    sys.stdout.buffer.write(returned)
    sys.stderr.buffer.write(result.stderr)
    return status


def main():
    mode, *argv = sys.argv[1:]
    if mode == "relay":
        return relay(argv)
    if mode == "client":
        from daggerml.ssh_transfer import main as client
        return client(argv, ssh_command=(sys.executable, "-B", __file__, "relay"))
    if mode == "recorded-client":
        example, *args = argv
        sys.path.insert(0, str(Path(example).parent))
        from recorded_calls import main as client
        return client(args, ssh_command=(sys.executable, "-B", __file__, "relay"))
    raise ValueError(f"unexpected fixture mode: {mode}")


if __name__ == "__main__":
    raise SystemExit(main())

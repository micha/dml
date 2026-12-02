"""Test-only pipe relay for real client and server processes, with controlled cuts."""

from hashlib import sha256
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
    if mode in ("cut_request", "cut_lookup"):
        forwarded = request[:-1]
    elif mode == "extra_request":
        forwarded += b"!"
    elif mode == "old_peer" and request[5] == 5:
        # Emulate the v1 dispatcher before it recognized lookup: the unknown
        # operation receives a framing rejection, not a failed publication.
        forwarded = request[:5] + b"\xff" + request[6:]
    elif mode == "lookup_bundle_size":
        forwarded = request[:8] + struct.pack("!I", 28) + request[12:]
    elif mode in ("bad_marker", "bad_bundle", "cut_receipt_id", "bad_receipt_id", "oversize_receipt_id", "unknown_opcode"):
        marker_offset = 12 + struct.unpack_from("!H", request, 6)[0]
        fields_end = marker_offset + (17 if request[marker_offset] == 1 else 1)
        if mode == "bad_marker":
            forwarded = request[:marker_offset] + b"\xff" + request[marker_offset + 1:]
        elif mode == "cut_receipt_id":
            forwarded = request[:fields_end + request[fields_end]]
        elif mode == "bad_receipt_id":
            forwarded = request[:fields_end + 1] + b"/" + request[fields_end + 2:]
        elif mode == "oversize_receipt_id":
            forwarded = request[:fields_end] + b"\x81" + request[fields_end + 1:]
        elif mode == "unknown_opcode":
            forwarded = request[:5] + b"\xff" + request[6:]
        else:
            bundle_offset = fields_end + (1 + request[fields_end] if request[5] == 4 else 0)
            forwarded = request[:bundle_offset] + b"!" + request[bundle_offset + 1:]
    saved_path = os.environ.get("DML_TEST_SSH_SAVED_OPERANDS")
    saved = json.loads(Path(saved_path).read_bytes())["bundle_sha256"] if saved_path else ""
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
    elif mode == "bad_bundle_reply":
        returned = response[:10] + b"!" + response[11:]
    elif mode == "fake_bundle_root":
        returned = response[:18] + b"\x00" * 16 + response[34:]
    elif mode == "failed_exit":
        status = 255
    report = {
        "argvTail": argv[-3:], "requestSize": len(request), "sentSize": len(forwarded),
        "replyPrefix": response[:6].hex(), "replyLength": int.from_bytes(response[6:10], "big"),
        "replySize": len(response), "receivedSize": len(returned),
        "serverCode": result.returncode, "relayCode": status,
    }
    if os.environ.get("DML_TEST_PUSH_RECEIPT") == "1":
        magic, version, op, ref_size, bundle_size = struct.unpack_from("!4sBBHI", request)
        marker = 12 + ref_size
        expect_end = marker + (17 if request[marker] == 1 else 1)
        tail = len(request) - (48 if op == 5 else bundle_size)
        report.update(
            headerMagic=magic.hex(), version=version, opcode=op,
            ref=request[12:marker].decode("ascii"), bundleSize=bundle_size,
            expectationTag=request[marker], expected=request[marker + 1:expect_end].hex(),
            idField=request[expect_end:tail].hex(),
            root=(request[tail:tail + 16] if op == 5 else request[tail + 8:tail + 24]).hex(),
            digest=request[tail + 16:].hex() if op == 5 else sha256(request[tail:]).hexdigest(),
            savedDigest=saved,
        )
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

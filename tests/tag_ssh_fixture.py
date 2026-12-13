"""Test-only deterministic SSH boundary using the installed real restricted server."""
import json
import os
from pathlib import Path
import sys

from daggerml import _incremental_ssh as wire

with Path(os.environ["DML_TEST_CLI_SSH_LOG"]).open("a", encoding="ascii") as output:
    output.write(json.dumps(sys.argv[1:]) + "\n")
os.environ["SSH_ORIGINAL_COMMAND"] = sys.argv[-1]
fault = os.environ.get("DML_TAG_SSH_FAULT", "")
original_request = wire.core.endpoint_request
original_advance = wire.core.endpoint_advance
original_read = wire.read_message
attempted = False


def endpoint_request(handle, data):
    global attempted
    operation = json.loads(data)["op"]
    if operation == "publish":
        attempted = True
    action = original_request(handle, data)
    if operation == "publish" and fault == "lost-reply":
        raise SystemExit(7)
    if operation == "capabilities" and fault == "old-capabilities":
        kind, body, size = action
        value = json.loads(body)
        del value["ok"]["ref_kinds"]
        action = kind, json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii"), size
    return action


def endpoint_advance(handle, data):
    action = original_advance(handle, data)
    if fault == "close-nonzero" and attempted and action[0] == "close":
        raise SystemExit(7)
    return action


def read_message(*args, **kwargs):
    request = original_read(*args, **kwargs)
    with Path(os.environ["DML_TEST_CLI_SSH_LOG"] + ".requests").open("a", encoding="ascii") as output:
        output.write(json.dumps(request) + "\n")
    return request


wire.core.endpoint_request = endpoint_request
wire.core.endpoint_advance = endpoint_advance
wire.read_message = read_message
wire.serve(os.environ["DML_TEST_CLI_SSH_REPO"], int(os.environ.get("DML_TAG_MAP_SIZE", str(64 << 20))))

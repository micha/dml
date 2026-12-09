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
original_publish = wire.LocalEndpoint.publish
original_write = wire.write_message
original_read = wire.read_message
attempted = False
current_operation = None


def publish(self, intent):
    global attempted
    attempted = True
    result = original_publish(self, intent)
    if fault == "lost-reply":
        raise SystemExit(7)
    return result


def write_message(output, value, maximum=wire.JSON_MAX):
    if isinstance(value.get("ok"), dict) and "ref_kinds" in value["ok"] and fault == "old-capabilities":
        del value["ok"]["ref_kinds"]
    original_write(output, value, maximum)
    if fault == "close-nonzero" and attempted and current_operation == "close":
        raise SystemExit(7)


def read_message(*args, **kwargs):
    global current_operation
    request = original_read(*args, **kwargs)
    current_operation = request.get("op")
    with Path(os.environ["DML_TEST_CLI_SSH_LOG"] + ".requests").open("a", encoding="ascii") as output:
        output.write(json.dumps(request) + "\n")
    return request


wire.LocalEndpoint.publish = publish
wire.write_message = write_message
wire.read_message = read_message
wire.serve(os.environ["DML_TEST_CLI_SSH_REPO"], int(os.environ.get("DML_TAG_MAP_SIZE", str(64 << 20))))

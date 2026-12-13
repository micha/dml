"""Test-only SSH stand-in; uses actual CLI serve, not authentication or a shell."""
import json
import os
from pathlib import Path
import sys

if __name__ == "__main__":
    with Path(os.environ["DML_TEST_CLI_SSH_LOG"]).open("a", encoding="ascii") as output:
        output.write(json.dumps(sys.argv[1:]) + "\n")
    os.environ["SSH_ORIGINAL_COMMAND"] = sys.argv[-1]
    # Test-only faults wrap the public native action boundary. Storage still
    # uses real native transactions; no fault state enters the installed library.
    from daggerml import _incremental_ssh as wire
    fault = os.environ.get("DML_TEST_CLI_SSH_FAULT")
    original_request = wire.core.endpoint_request
    original_advance = wire.core.endpoint_advance
    attempted = False
    maintenance_operation = None

    def record_maintenance_fault():
        marker = os.environ.get("DML_M4_MAINTENANCE_FAULT_TRACE")
        if marker and maintenance_operation:
            Path(marker).write_text(json.dumps({"backend": "ssh", "op": maintenance_operation, "fault": fault}))

    def endpoint_request(handle, data):
        global attempted, maintenance_operation
        operation = json.loads(data)["op"]
        mutating = operation in ("publish", "publish_batch", "delete_head", "delete_tag",
                                 "gc_collect", "staging_cleanup")
        if mutating:
            attempted = True
            if operation in ("gc_collect", "staging_cleanup"):
                maintenance_operation = operation
            if fault == "crash-before-publish":
                record_maintenance_fault()
                raise SystemExit(7)
        action = original_request(handle, data)
        if mutating and fault in ("crash-after-publish", "bad-publish-reply"):
            record_maintenance_fault()
            if fault == "bad-publish-reply":
                sys.stdout.buffer.write(b"invalid-json\n")
                sys.stdout.buffer.flush()
            raise SystemExit(7)
        if operation == "capabilities" and fault == "unsupported":
            kind, body, size = action
            value = json.loads(body)
            value["ok"]["features"].remove("head_delete")
            value["ok"]["features"].remove("tag_delete")
            action = kind, json.dumps(value, sort_keys=True, separators=(",", ":")).encode("ascii"), size
        return action

    def endpoint_advance(handle, data):
        action = original_advance(handle, data)
        if attempted and action[0] == "close" and fault == "close-nonzero":
            record_maintenance_fault()
            raise SystemExit(7)
        return action

    wire.core.endpoint_request = endpoint_request
    wire.core.endpoint_advance = endpoint_advance
    from daggerml.cli import main
    ttl = os.environ.get("DML_TEST_CLI_RECEIPT_TTL")
    flags = (["--allow-gc"] if os.environ.get("DML_TEST_CLI_ALLOW_GC") == "1" else [])
    flags += (["--allow-staging-cleanup"] if os.environ.get("DML_TEST_CLI_ALLOW_STAGING") == "1" else [])
    raise SystemExit(main(["serve", os.environ["DML_TEST_CLI_SSH_REPO"], *flags,
                          *(["--receipt-ttl", ttl] if ttl else [])]))

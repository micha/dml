"""Test-only SSH stand-in; uses actual CLI serve, not authentication or a shell."""
import json
import os
from pathlib import Path
import sys

if __name__ == "__main__":
    with Path(os.environ["DML_TEST_CLI_SSH_LOG"]).open("a", encoding="ascii") as output:
        output.write(json.dumps(sys.argv[1:]) + "\n")
    # The client must request exactly its documented restricted protocol token.
    os.environ["SSH_ORIGINAL_COMMAND"] = sys.argv[-1]
    # Test-only first-mutation/close faults; storage still uses the real native
    # transaction. No injected state enters the installed endpoint/library.
    from daggerml import _incremental_ssh as wire
    fault = os.environ.get("DML_TEST_CLI_SSH_FAULT")
    original_write = wire.write_message
    attempted, replies = False, 0
    maintenance_operation = None
    def record_maintenance_fault():
        marker = os.environ.get("DML_M4_MAINTENANCE_FAULT_TRACE")
        if marker and maintenance_operation:
            Path(marker).write_text(json.dumps({"backend": "ssh", "op": maintenance_operation, "fault": fault}))
    def deletion(original):
        def delete(self, ref, expected):
            global attempted
            attempted = True
            if fault == "crash-before-publish":
                raise SystemExit(7)
            result = original(self, ref, expected)
            if fault == "crash-after-publish":
                raise SystemExit(7)
            return result
        return delete
    def write_message(output, value, maximum=wire.JSON_MAX):
        global replies
        if isinstance(value.get("ok"), dict) and "features" in value["ok"] and fault == "unsupported":
            value["ok"]["features"].remove("head_delete")
            value["ok"]["features"].remove("tag_delete")
        if attempted:
            replies += 1
            if replies == 1 and fault == "bad-publish-reply":
                record_maintenance_fault()
                output.write(b"invalid-json\n")
                output.flush()
                raise SystemExit(7)
        original_write(output, value, maximum)
        if attempted and replies == 2 and fault == "close-nonzero":
            record_maintenance_fault()
            raise SystemExit(7)
    original_batch = wire.LocalEndpoint.publish_batch
    def publish_batch(self, intent):
        global attempted
        attempted = True
        if fault == "crash-before-publish":
            raise SystemExit(7)
        result = original_batch(self, intent)
        if fault == "crash-after-publish":
            raise SystemExit(7)
        return result
    def maintenance(original):
        def mutate(self, *args, **kwargs):
            global attempted, maintenance_operation
            attempted = True
            maintenance_operation = original.__name__
            if fault == "crash-before-publish":
                record_maintenance_fault()
                raise SystemExit(7)
            result = original(self, *args, **kwargs)
            if fault == "crash-after-publish":
                record_maintenance_fault()
                raise SystemExit(7)
            return result
        return mutate
    wire.LocalEndpoint.gc_collect = maintenance(wire.LocalEndpoint.gc_collect)
    wire.LocalEndpoint.staging_cleanup = maintenance(wire.LocalEndpoint.staging_cleanup)
    wire.LocalEndpoint.publish_batch = publish_batch
    wire.LocalEndpoint.delete_head = deletion(wire.LocalEndpoint.delete_head)
    wire.LocalEndpoint.delete_tag = deletion(wire.LocalEndpoint.delete_tag)
    wire.write_message = write_message
    from daggerml.cli import main
    ttl = os.environ.get("DML_TEST_CLI_RECEIPT_TTL")
    flags = (["--allow-gc"] if os.environ.get("DML_TEST_CLI_ALLOW_GC") == "1" else [])
    flags += (["--allow-staging-cleanup"] if os.environ.get("DML_TEST_CLI_ALLOW_STAGING") == "1" else [])
    raise SystemExit(main(["serve", os.environ["DML_TEST_CLI_SSH_REPO"], *flags,
                          *(["--receipt-ttl", ttl] if ttl else [])]))

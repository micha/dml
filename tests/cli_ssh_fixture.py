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
    original_delete, original_write = wire.LocalEndpoint.delete_head, wire.write_message
    attempted, replies = False, 0
    def delete_head(self, ref, expected):
        global attempted
        attempted = True
        if fault == "crash-before-publish":
            raise SystemExit(7)
        result = original_delete(self, ref, expected)
        if fault == "crash-after-publish":
            raise SystemExit(7)
        return result
    def write_message(output, value, maximum=wire.JSON_MAX):
        global replies
        if isinstance(value.get("ok"), dict) and "features" in value["ok"] and fault == "unsupported":
            value["ok"]["features"].remove("head_delete")
        if attempted:
            replies += 1
            if replies == 1 and fault == "bad-publish-reply":
                output.write(b"invalid-json\n")
                output.flush()
                raise SystemExit(7)
        original_write(output, value, maximum)
        if attempted and replies == 2 and fault == "close-nonzero":
            raise SystemExit(7)
    wire.LocalEndpoint.delete_head, wire.write_message = delete_head, write_message
    from daggerml.cli import main
    raise SystemExit(main(["serve", os.environ["DML_TEST_CLI_SSH_REPO"]]))

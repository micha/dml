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
    from daggerml.cli import main
    raise SystemExit(main(["serve", os.environ["DML_TEST_CLI_SSH_REPO"]]))

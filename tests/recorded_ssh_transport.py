"""Test-only SSH executable relay to the real incremental dml serve process."""

import os
from pathlib import Path
import subprocess
import sys

HOST = "test-sync-host"


def main():
    mode, *argv = sys.argv[1:]
    if mode == "relay":
        return subprocess.call([sys.executable, "-B", "-m", "daggerml", "serve",
                                os.environ["DML_TEST_SSH_REPO"]],
                               env={**os.environ, "SSH_ORIGINAL_COMMAND": argv[-1]})
    if mode == "recorded-client":
        example, *args = argv
        sys.path.insert(0, str(Path(example).parent))
        from recorded_calls import main as client
        return client(args, ssh_command=(sys.executable, "-B", __file__, "relay"))
    raise ValueError(f"unexpected fixture mode: {mode}")


if __name__ == "__main__":
    raise SystemExit(main())

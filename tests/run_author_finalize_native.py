"""Exercise reduced terminal budgets against real caller-owned writers."""
import pathlib
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="dml-author-finalize-") as directory:
    for index, binary in enumerate(sys.argv[1:]):
        subprocess.run([str(pathlib.Path(binary).resolve()),
                        str(pathlib.Path(directory).resolve(strict=True) / f"repo-{index}")], check=True)

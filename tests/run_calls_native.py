"""Run native recorder/closure boundary and fault checks in isolated storage."""
import subprocess
import sys
import tempfile
from pathlib import Path

for binary in sys.argv[1:]:
    with tempfile.TemporaryDirectory(prefix="dml-calls-") as work:
        subprocess.run([str(Path(binary).resolve()), str(Path(work).resolve(strict=True) / "repo")], check=True)

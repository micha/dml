"""Run native profile fault/boundary consumers in isolated repositories."""
import subprocess
import sys
import tempfile
from pathlib import Path

for binary in sys.argv[1:]:
    with tempfile.TemporaryDirectory(prefix="dml-profile-") as work:
        subprocess.run([str(Path(binary).resolve()), str(Path(work).resolve(strict=True) / "repo")], check=True)

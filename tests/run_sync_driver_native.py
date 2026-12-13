"""Run the native driver in an owned, in-build disposable fixture directory."""
import subprocess
import sys
from pathlib import Path
from tempfile import TemporaryDirectory

with TemporaryDirectory(prefix="m22-native-driver-", dir=Path.cwd()) as temporary:
    subprocess.run([sys.argv[1], str(Path(temporary).resolve(strict=True) / "fixture")], check=True)

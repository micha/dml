"""Run the public-only native endpoint consumer in a disposable build directory."""
import argparse
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

parser = argparse.ArgumentParser()
parser.add_argument("executable", type=Path)
args = parser.parse_args()
with TemporaryDirectory(prefix="m20-endpoint-", dir=Path.cwd()) as temporary:
    subprocess.run([str(args.executable.resolve()), str(Path(temporary).resolve(strict=True) / "case")], check=True)

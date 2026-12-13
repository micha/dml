"""Run native author faults and reduced bounds without machine exhaustion."""

from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def main():
    with TemporaryDirectory(prefix="dml-author-native-") as directory:
        subprocess.run([sys.argv[1], str(Path(directory).resolve(strict=True) / "repo")], check=True)
        for binary in sys.argv[2:]:
            subprocess.run([binary], check=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

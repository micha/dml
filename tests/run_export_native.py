"""Run native bounded-export subjects with owned-artifact checks."""
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def run(binary, variant):
    with TemporaryDirectory(prefix="dml-export-test-") as temporary:
        root = Path(temporary).resolve(strict=True)
        repo = root / "repo"
        repo.mkdir()
        sentinel = root / "unrelated"
        sentinel.write_bytes(b"untouched")
        subprocess.run([str(Path(binary).resolve()), str(repo), str(root / "stream"),
                        str(root), variant], check=True)
        assert sentinel.read_bytes() == b"untouched"
        expected = {"repo", "unrelated", "receiver"} if variant == "full" else {"repo", "unrelated"}
        assert {p.name for p in root.iterdir()} == expected
        print(f"native export {variant}: owned scratch/output cleanup verified")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[2] == "memory":
        run(sys.argv[1], "full")
    else:
        for binary, variant in zip(sys.argv[1:], ("full", "small-map", "small-total", "small-count"), strict=True):
            run(binary, variant)

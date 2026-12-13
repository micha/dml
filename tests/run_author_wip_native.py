"""Run native captured-authoring fault and reduced-resource binaries."""
import pathlib
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="dml-author-wip-") as directory:
    root = pathlib.Path(directory).resolve(strict=True)
    for index, binary in enumerate(sys.argv[1:]):
        binary = pathlib.Path(binary).resolve()
        paths = [str(root / f"repo-{index}-{slot}") for slot in range(2)]
        arguments = paths if binary.name.startswith("author_wip_full") else paths[:1] if "record" in binary.name or "pins" in binary.name else []
        subprocess.run([str(binary), *arguments], check=True)

"""Native merge checks with caller-owned temporary-root sentinel isolation."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

for binary in sys.argv[1:]:
    with TemporaryDirectory(prefix="dml-merge-test-") as temporary:
        root = Path(temporary).resolve(strict=True)
        scratch = root / "scratch"
        scratch.mkdir()
        sentinel = scratch / "caller-owned"
        sentinel.write_text("preserve\n", encoding="ascii")
        env = dict(os.environ, TMPDIR=str(scratch), TMP=str(scratch), TEMP=str(scratch))
        subprocess.run([str(Path(binary).resolve()), str(root / "repo")], env=env, check=True)
        assert sorted(p.name for p in scratch.iterdir()) == [sentinel.name]
        assert sentinel.read_text(encoding="ascii") == "preserve\n"
print("Native merge fault/bounds checks and owned scratch cleanup passed.")

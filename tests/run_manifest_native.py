"""Exercise native-only manifest subjects, including reduced resource ceilings."""
import pathlib
import subprocess
import sys
import tempfile


def main():
    for binary in sys.argv[1:]:
        variant = pathlib.Path(binary).stem.removeprefix("manifest_")
        with tempfile.TemporaryDirectory(prefix="dml-manifest-native-") as temporary:
            root = pathlib.Path(temporary).resolve(strict=True)
            subprocess.run([binary, str(root), variant], check=True)
            leftovers = list(root.glob(".dml-manifest-*"))
            if leftovers:
                raise AssertionError(f"owned scratch leaked: {leftovers}")


if __name__ == "__main__":
    main()

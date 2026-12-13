"""Native history fault/resource binaries with owned-scratch cleanup checks."""
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def main():
    if len(sys.argv) != 7:
        raise SystemExit('usage: run_history_native.py HISTORY SMALL_MAP SMALL_BYTES SMALL_COUNT SMALL_EDGES SMALL_PENDING')
    with TemporaryDirectory(prefix='dml-native-history-') as directory:
        root = Path(directory).resolve(strict=True)
        scratch = root / 'scratch'
        scratch.mkdir()
        sentinel = scratch / 'caller-owned'
        sentinel.write_bytes(b'unchanged')
        env = dict(os.environ, TMPDIR=str(scratch), TMP=str(scratch), TEMP=str(scratch))
        for binary, mode in zip(sys.argv[1:], ('', '--small', '--bytes', '--count', '--edges', '--pending')):
            repo = root / ('repo-' + (mode or 'normal'))
            repo.mkdir()
            subprocess.run([binary, str(repo)] + ([mode] if mode else []), env=env, check=True)
            if sorted(p.name for p in scratch.iterdir()) != ['caller-owned']:
                raise AssertionError('native cursor leaked scratch or touched caller paths')
            if sentinel.read_bytes() != b'unchanged':
                raise AssertionError('native scratch cleanup changed caller data')
    print('Native history fault/resource scratch cleanup passed.')


if __name__ == '__main__':
    main()

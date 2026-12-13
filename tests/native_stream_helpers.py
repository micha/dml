"""Application-test DMLL helpers, deliberately outside core one-call replay."""

from pathlib import Path
from tempfile import TemporaryDirectory

from daggerml import core
from daggerml._record_stream import export_stream


def export_commit(repo, root):
    with TemporaryDirectory(prefix="dml-test-stream-") as tmp:
        path = Path(tmp).resolve(strict=True) / "stream.dmll"
        export_stream(repo, root, path)
        return path.read_bytes()


def export_ref(repo, name):
    with TemporaryDirectory(prefix="dml-test-stream-") as tmp:
        path = Path(tmp).resolve(strict=True) / "stream.dmll"
        export_stream(repo, None, path, name)
        return path.read_bytes()


def _import(method, repo, data, *args):
    with TemporaryDirectory(prefix="dml-test-import-") as tmp:
        directory = Path(tmp).resolve(strict=True)
        path = directory / "stream.dmll"
        path.write_bytes(data)
        return method(repo, path, directory / "scratch", *args)


def import_staged(repo, data, name):
    return _import(core.repo_import_file_staged, repo, data, name)


def import_expected(repo, data, name, expected):
    return _import(core.repo_import_file_expected, repo, data, name, expected)


def import_tracking(repo, data, remote, name, expected):
    return _import(core.repo_import_file_tracking, repo, data, remote, name, expected)

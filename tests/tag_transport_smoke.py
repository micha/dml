"""M3-only installed filesystem tag transport smoke, not full Spike 2 porcelain."""
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

import daggerml as dml
from daggerml import core, remotes


def command(path, *args):
    child = subprocess.run([sys.executable, "-B", "-m", "daggerml", "--json", "-R", str(path),
                            *map(str, args)], capture_output=True, text=True, check=True)
    return json.loads(child.stdout)


with TemporaryDirectory(prefix="dml-m3-smoke-") as tmp:
    work = Path(tmp).resolve(strict=True)
    source, remote, local = (work / name for name in ("source", "remote", "local"))
    with dml.open(source, create=True) as repo:
        head = repo.refs.heads["main"]
        with head.dag("example") as dag:
            dag.commit(["typed", "tag"])
        repo.refs.tags["release"] = head
        selected = repo.refs.tags["release"]
        assert selected.tag_name == "release"
        root = selected.id.hex()
        del repo.refs.heads["main"]
        remotes.add_remote(repo._handle, b"upstream", b"filesystem", {"repository": str(remote)})
    for path in (remote, local):
        with dml.open(path, create=True, default_branch=None) as repo:
            if path == local:
                remotes.add_remote(repo._handle, b"upstream", b"filesystem", {"repository": str(remote)})
    assert command(source, "push", "--ref-kind", "tag", "upstream", "release", "--source-id", root,
                   "--expected", "absent", "--operation-id", "release", "--state", work / "push") == {"id": root}
    assert command(local, "fetch", "--ref-kind", "tag", "upstream", "release", "--source-id", root,
                   "--expected", "absent", "--state", work / "fetch") == {"id": root}
    with dml.open(local) as repo:
        tracked = repo.refs.remotes["upstream"].tags["release"]
        assert tracked.id.hex() == root and tracked.tag_name is None
        assert not repo.refs.heads and not repo.refs.tags and not repo.refs.remotes["upstream"].heads
        assert tracked["example"].value == ["typed", "tag"]
    command(remote, "gc")
    command(local, "gc")
    with dml.open(remote) as repo:
        assert repo.refs.tags["release"]["example"].value == ["typed", "tag"]
    with dml.open(local) as repo:
        assert repo.refs.remotes["upstream"].tags["release"]["example"].value == ["typed", "tag"]
print("M3 explicit filesystem tag transport smoke passed (no sync porcelain)")

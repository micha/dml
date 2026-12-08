"""M2 installed-wheel consumer; intentionally no deferred collection provenance."""

from pathlib import Path
import tempfile

import daggerml as dml
from daggerml import core, builtin, calls, remotes, cli


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "repo"
    with dml.open(path, create=True) as repo:
        head = repo.refs.heads["main"]
        with head.dag("greeting") as dag:
            dag["a"] = "hello"
            b = dag.put("world")
            dag["alias"] = b
            dag.commit(["hello", "world", dml.Uri("HTTP://EXAMPLE.COM/a")])
        original = head["greeting"]
        assert original.value == ["hello", "world", dml.Uri("http://example.com/a")]
        assert original.dag["alias"].value == "world"
        with head.dag("copy") as dag:
            dag["source"] = original
            dag["map"] = dml.Map([([1], "unhashable")])
            dag["set"] = dml.Set([True, 1, 1.0])
            dag.commit(original)
        assert head["copy"].dag["source"].dag["a"].value == "hello"
        for name in ("map", "set"):
            try:
                head["copy"].dag[name].value
            except ValueError:
                pass
            else:
                raise AssertionError("lossy native collection silently decoded")
        old = head.commit
        del head["greeting"]
        assert head.parents == (old,)
        assert list(head) == ["copy"]
    with dml.open(path) as repo:
        assert repo.refs.heads["main"]["copy"].value[0:2] == ["hello", "world"]
print("Installed porcelain M2 authoring smoke passed")

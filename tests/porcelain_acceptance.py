"""The handoff acceptance flow, also run against an isolated installed wheel."""

from pathlib import Path
import tempfile

import daggerml as dml


def main():
    with tempfile.TemporaryDirectory() as directory:
        with dml.open(Path(directory) / "repo", create=True) as repo:
            assert list(repo.refs.heads) == ["main"]
            assert list(repo.refs.heads["main"]) == []
            repo.refs.heads["exp"] = repo.refs.heads["main"]
            branch = repo.refs.heads["exp"]
            with branch.dag("greeting") as dag:
                dag["a"] = "hello"
                b = dag.put("world")
                dag["c"] = [dag["a"], "dml", b]
                dag.commit([*dag["c"], "!"])
            g = branch["greeting"]
            assert g.value == ["hello", "dml", "world", "!"]
            h = g.dag
            assert h["a"].value == "hello"
            assert h["c"][0].value == "hello"
            assert list(h) == ["a", "c"]
            try:
                h.value
            except AttributeError:
                pass
            else:
                raise AssertionError("Dag unexpectedly exposes .value")
            assert not hasattr(branch.parents[0], "dag")
            main = repo.refs.heads["main"]
            with main.dag("loud") as dag:
                dag.commit([*branch["greeting"], "!!"])
            assert main["loud"].value == ["hello", "dml", "world", "!", "!!"]
            merged = main.merge(branch)
            assert len(merged.parents) == 2
            assert set(main) == {"greeting", "loud"}
            del repo.refs.heads["exp"]
    print("Installed porcelain handoff acceptance passed")


if __name__ == "__main__":
    main()

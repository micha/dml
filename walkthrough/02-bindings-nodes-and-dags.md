# Lesson 2: Named bindings, anonymous nodes, and `Node` vs. `Dag`

> Status: Informative walkthrough. The [Local Python porcelain](../docs/spec/python.md#local-python-porcelain) contract is authoritative for implemented behavior.

A DAG isn't just a single result—it has a **root result** plus zero or more **named bindings** pointing to `Node`s.

## Core objects in this lesson

- **`Node`**: a read-only graph handle. Exposes `.value` (decodes a successful result), `.error` (the recorded `dml.Error` for a failed result, otherwise `None`), and `.dag` (returns its `Dag` for a user sub-DAG, or `None` for a literal). Failed results reject value access; see [Lesson 13](13-errors-and-error-dags.md).
- **`Dag`**: a read-only `Mapping[str, Node]` over a DAG's named bindings. Deliberately has **no `.value`**.

## Example

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        with main.dag("pipeline") as dag:
            # 1. Named binding vs. anonymous Node
            dag["config"] = {"lr": 0.01}        # exported under binding name "config"
            original = dag["config"]            # Node handle (immutable)
            result = dag.put({"loss": 0.42})    # anonymous Node (not exported by name)
            scratch = dag.put("throwaway")      # pinned while active, not in final DAG
            assert len(scratch._id) == 16       # native Node ID exists immediately

            # 2. Reassignment changes the export, NOT earlier Nodes
            dag["config"] = {"lr": 0.001}
            dag["initial_config"] = original    # binds the exact Node without copying
            assert dag["initial_config"] is original

            # 3. Inspecting bindings while building (`DagBuilder` is a Mapping)
            assert list(dag) == ["config", "initial_config"]  # sorted names
            assert original.value == {"lr": 0.01}

            # 4. Publish with `result` as the DAG's root
            dag.commit(result)

        # 5. Already-persisted Nodes keep working after commit
        assert result.value == {"loss": 0.42}
        assert original.value == {"lr": 0.01}

        # The final DAG does not retain unused scratch; a later GC can remove it.
        assert scratch.value == "throwaway"
        assert dag.index_name not in repo.refs.index

        # 6. Reading back: Node (value) vs. Dag (named bindings)
        node = main["pipeline"]                 # Node for the whole DAG
        assert node.value == {"loss": 0.42}     # resolves the root result

        d = node.dag                            # Dag of named bindings
        assert list(d) == ["config", "initial_config"]
        assert d["config"].value == {"lr": 0.001}
        assert d["initial_config"].value == {"lr": 0.01}
        assert d["config"].dag is None          # plain literal Node -> .dag is None

        # Why Dag has no .value: no ambiguity when the DAG returns a MAP!
        assert node["loss"].value == 0.42       # indexes the MAP result (Lesson 4)
        assert not hasattr(d, "value")
```

## Details worth knowing

- **Write-through retention**: each `put` or assignment persists immediately. The WIP envelope pins anonymous and overwritten nodes until `commit`, `fail`, or `abort`; only the result and final named bindings enter the published DAG.
- **Fresh values on every read**: mutating `v = node.value; v["loss"] = 99` never affects stored data—every `.value` read returns fresh Python containers.
- **Node identity equality and hashing**: `Node` compares and hashes by Python object identity, never by raw value (`node != {"loss": 0.42}`). That lets you place `Node`s directly in Python `set`s and `dict`s.
- **Direct reuse**: assigning or putting an already-persisted same-Repository `Node` preserves that exact wrapper and literal ID, or writes a `NODE_SUBDAG` edge to its complete selected DAG boundary. This also works across active builders while the source remains retained. Merely holding a Node wrapper does not retain it against GC.

---

Previous: [Lesson 1: Opening a repository, authoring a DAG, and reading it back](01-repositories-and-first-dag.md) | Next: [Lesson 3: Strict datum types, canonicalization, and lossless `Uri` / `Map` / `Set`](03-strict-datums-and-lossless-collections.md)

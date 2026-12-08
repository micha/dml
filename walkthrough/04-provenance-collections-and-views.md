# Lesson 4: Provenance-preserving collections, indexing, unpacking, and read-only views

> Status: Informative walkthrough. The [Collection and projection provenance](../docs/spec/python.md#collection-and-projection-provenance) section is authoritative for implemented behavior.

When you combine or slice `Node`s in Python, you don't want to drop down to `.value` and lose lineage. Porcelain lets you build nested collections, index, and unpack `Node`s directly while recording real native graph edges underneath.

## Example 1: Mixed-Node collections, unpacking, and `Node` selectors

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        with main.dag("greeting") as dag:
            dag["a"] = "hello"
            b = dag.put("world")

            # 1. Mixing Nodes and literals preserves exact native edges to dag["a"] and b
            dag["c"] = [dag["a"], "dml", b]

            # 2. Unpacking (`*`) yields tracked projection Nodes for each element
            dag.commit([*dag["c"], "!"])

        g = main["greeting"]
        assert g.value == ["hello", "dml", "world", "!"]
        assert g.dag["c"].dag is None           # recognized collection profile -> acts like a value
        assert g.dag["c"][0].value == "hello"
        assert g[-1].value == "!"               # negative indexing supported on LIST Nodes

        # 3. Index LISTs with an I64 Node or look up MAPs with a Node key
        with main.dag("lookup") as dag:
            idx = dag.put(-1)
            last = g[idx]                       # records edges to both `g` and `idx`
            table = dag.put(dml.Map([([1], "found"), (True, "bool")]))
            key = dag.put([1])
            dag["picked"] = table[key]          # records edges to both `table` and `key`
            dag.commit({"last": last, "picked": dag["picked"]})

        assert main["lookup"].value == {"last": "!", "picked": "found"}
```

## Example 2: Outside-builder read-only views and nested builder ownership

Indexing and iterating a `Node` works both **inside** and **outside** a `DagBuilder`, with clear ownership semantics:

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        with main.dag("source") as dag:
            dag["metadata"] = "keep-me"
            dag.commit([["chosen", "other"]])

        # 1. Outside any builder: zero DB writes, read-only lazy view
        outside = main["source"][0][0]
        assert outside.value == "chosen"
        assert outside.dag is None

        # 2. Later passing `outside` into a builder adopts its full provenance chain!
        #    The persisted edges still point back to the whole `main["source"]` DAG
        #    (including `metadata`), not just the flattened string "chosen".
        with main.dag("consumer") as dag:
            dag.commit(outside)

        assert main["consumer"].value == "chosen"

        # 3. Nested builders: the innermost active builder owns new projections
        source = main["source"]
        with main.dag("outer") as outer:
            outer_staged = outer.put([10, 20])
            with main.dag("inner") as inner:
                # Using `outer_staged` inside `inner` rejects (no cross-builder leaks):
                try:
                    _ = outer_staged[0]
                except dml.InvalidStateError:
                    pass
                else:
                    raise AssertionError("expected InvalidStateError for cross-builder indexing")
                inner_proj = source[0]          # owned by `inner`
            # `inner` exited without commit -> `inner_proj` is now invalid:
            try:
                _ = inner_proj.value
            except dml.InvalidStateError:
                pass
            else:
                raise AssertionError("expected InvalidStateError after inner builder aborted")
            outer_proj = source[0]              # `outer` is restored as active owner
            outer.commit(outer_proj)

        assert main["outer"].value == ["chosen", "other"]
```

## Details worth knowing

- **Pure literals stay compact**: `[1, 2, 3]` with no `Node`s inside is stored as a single `NODE_LITERAL`. Only collections containing a `Node` (at any nesting depth) and collection projections emit `NODE_SUBDAG` operation profiles (`dml-porcelain-*-v1`), with **no 16-member cap**.
- **Strict LIST indexing**: `list_node[i]` accepts exact `int` or same-repository `I64` `Node`. `bool` (`True`/`False`), `float`, `str`, and slices (`node[0:2]`) raise `TypeError` or `InvalidArgumentError`; out-of-range raises `IndexError`.
- **No GC pinning on read**: an outside view like `outside = main["source"][0][0]` revalidates its source on every `.value` read rather than caching or pinning it. If the source becomes unreachable and native GC removes it, reading `outside.value` raises `dml.NotFoundError`.
- **Tree boundary rule**: `head["name"]` *always* keeps its `Dag` (`node.dag` is a `Dag`), even if someone constructs a DAG with the same field names as an internal collection profile.

---

Previous: [Lesson 3: Strict datum types, canonicalization, and lossless `Uri` / `Map` / `Set`](03-strict-datums-and-lossless-collections.md) | Next: [Lesson 5: Branching, immutable `Commit`s, and cross-branch composition](05-branching-commits-and-composition.md)

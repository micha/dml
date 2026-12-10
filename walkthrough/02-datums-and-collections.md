# Lesson 2: Datums, Lossless Collections, and Provenance

> Informative walkthrough. Authoritative spec: [Exact literal datum input](../docs/spec/python.md#exact-literal-datum-input) and [Collection and projection provenance](../docs/spec/python.md#collection-and-projection-provenance).

Store exact Python value types, or compose existing Nodes without discarding their dependencies.
Node traversal stays lossless when a native collection cannot become a Python `dict` or `set`.

## Exact values and frozen input

```python
from pathlib import Path
import math
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("values") as dag:
            source = [None, True, 7, 2.5, b"bytes", "text"]
            frozen = dag.put(source)
            source.append("not stored")           # each put freezes its input
            assert frozen.value == source[:-1]
            uri = dml.Uri("HTTPS://EXAMPLE.COM/a/../b")
            assert uri.text == "https://example.com/b"
            dag["uri"] = uri                     # URI differs from STRING
            dag["tuple"] = (1, 2)                # LIST decodes as a fresh list
            dag["canonical"] = [-0.0, "e\u0301"]
            for invalid in (object(), 1 << 63, dml.Set(["é", "e\u0301"]),
                            dml.Map([("é", 1), ("e\u0301", 2)])):
                try:
                    dag.put(invalid)
                except dml.InvalidArgumentError:
                    pass                         # exact types, bounds, canonical duplicates
                else:
                    raise AssertionError("invalid datum accepted")
            dag.commit(frozen)
        bindings = main["values"].dag
        assert bindings["uri"].value == uri
        assert bindings["tuple"].value == [1, 2]
        zero, text = bindings["canonical"].value
        assert math.copysign(1, zero) == 1 and text == "é"
```

Inputs accept `None`, exact `bool`, signed 64-bit `int`, `float`, `bytes`, `str`,
`Uri`, `Error`, and the collection types shown here. Subclasses and cyclic
collections reject; strings normalize to NFC and NaNs canonicalize.

## Collections Python cannot represent

`Map` and `Set` snapshot their outer iterables, allowing unhashable entries and
keys that Python considers equal. Their nested values freeze when stored.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("lossless") as dag:
            dag["members"] = dml.Set([True, 1, 1.0, [1, 2]])
            dag.commit(dml.Map([(True, "bool"), (1, "int"),
                                (1.0, "float"), ([1, 2], "list")]))
        mapping = main["lossless"]
        members = mapping.dag["members"]
        assert len(mapping) == len(members) == 4
        for node in (mapping, members):
            try:
                _ = node.value
            except ValueError:
                pass                             # Python projection would lose information
            else:
                raise AssertionError("lossy projection accepted")
        assert mapping[True].value == "bool"
        assert mapping[1].value == "int"
        assert mapping[1.0].value == "float"
        assert mapping[[1, 2]].value == "list"
        assert sorted(value.value for _, value in mapping.items()) == [
            "bool", "float", "int", "list"]
        assert len(list(mapping.keys())) == len(list(iter(mapping))) == 4
        assert any(node.value == [1, 2] for node in members)
```

LIST traversal preserves order. SET/MAP traversal follows native canonical
member/key order, not insertion order; compare keys through Node lookup, not a
Python dictionary that could collapse distinct kinds.

## Reuse Nodes and lazy projections

Collections containing Nodes retain member dependencies instead of flattening
`.value`. Indexing, unpacking, `keys`, and `items` create read-only views; a later
builder persists their source and selector edges when consuming them.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]
        with main.dag("source") as dag:
            numbers = dag.put([10, 20, 30])
            dag["lookup"] = {"answer": 42}
            dag["index"] = -1
            dag["key"] = "answer"
            dag.commit(numbers)
        source = main["source"]
        index = source.dag["index"]               # exact I64 Node selector
        mapping = source.dag["lookup"]
        key = source.dag["key"]                   # MAP Node selector
        before = main.commit
        last = source[index]
        assert last.value == source[-1].value == 30
        unpacked = [*source]                      # no write, even inside a builder
        selected = mapping[key]
        assert selected.value == 42 and main.commit == before
        with main.dag("derived") as dag:
            dag["mixed"] = [unpacked[0], "literal", last]
            dag["pairs"] = [[k, v] for k, v in mapping.items()]
            dag.commit([selected, *unpacked])
        assert main["derived"].value == [42, 10, 20, 30]
        assert main["derived"].dag["mixed"].value == [10, "literal", 30]
        assert main["derived"].dag["pairs"].value == [["answer", 42]]
```

LIST indices accept exact integers or same-repository I64 Nodes, including
negative indices, but not booleans or slices. All reused Nodes belong to the
same `Repository`; views alone do not retain objects against garbage collection.

[Previous: Repositories and DAGs](01-repositories-and-dags.md) · [Index](README.md) · [Next: Errors and WIP](03-errors-and-wip.md)

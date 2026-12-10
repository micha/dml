# Lesson 3: Strict datum types, canonicalization, and lossless `Uri` / `Map` / `Set`

> Status: Informative walkthrough. The [Exact literal datum input](../docs/spec/python.md#exact-literal-datum-input) and [Read-only graph values](../docs/spec/python.md#read-only-graph-values) sections are authoritative for implemented behavior.

DML's data model has **11 canonical datum kinds**. Porcelain accepts **exact Python types**—no silent numeric coercions (`bool` is never `int`), no subclasses (`IntEnum`, `str` subclasses, `bytearray`, etc. all reject), and immediate input validation/freezing before each write transaction.

## The 11 datum kinds

| Python input (exact type) | DML kind | `.value` output | Canonicalization / notes |
| --- | --- | --- | --- |
| `None` | `NULL` | `None` | |
| `bool` | `BOOL` | `bool` | Distinct from `int` `0`/`1` |
| signed 64-bit `int` | `I64` | `int` | Outside `[-2^63, 2^63 - 1]` raises `InvalidArgumentError` |
| `float` | `F64` | `float` | `-0.0 -> +0.0`; all NaNs share one canonical encoding |
| `bytes` | `BYTES` | `bytes` | |
| `str` | `STRING` | `str` | NFC-normalized UTF-8; unpaired surrogates rejected |
| `dml.Uri(text)` | `URI` | `dml.Uri` | Frozen standalone type (not a `str` subclass); auto-canonicalized |
| `list`, `tuple` | `LIST` | fresh `list` | Order and duplicates preserved |
| `set`, `frozenset`, `dml.Set(items)` | `SET` | fresh `set` | Unordered, canonical-unique members |
| `dict`, `dml.Map(pairs)` | `MAP` | fresh `dict` | Unordered, canonical-unique keys |
| `dml.Error(...)` | `ERROR` | `dml.Error` | Frozen error data; distinct from an error-terminated DAG |

## Example 1: Canonicalization, freezing, and duplicate rejection

```python
import math
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        # Uri validates and canonicalizes on construction (absolute URIs only)
        uri = dml.Uri("HTTP://EXAMPLE.com/a/../b%7e")
        assert uri.text == "http://example.com/b~"
        assert str(uri) == "http://example.com/b~"
        assert uri != "http://example.com/b~"   # distinct from plain str

        with main.dag("scalars") as dag:
            # 1. Input is frozen immediately on put / assignment
            buf = {"items": [1, 2]}
            dag["frozen"] = buf
            buf["items"].append(999)
            assert dag["frozen"].value == {"items": [1, 2]}

            # 2. Native canonicalization
            dag["nfc"] = "e\u0301"              # -> "é"
            dag["zero"] = -0.0                  # -> +0.0
            dag["uri"] = uri

            # 3. Canonical duplicates in SET / MAP fail immediately (zero DB writes):
            for bad in (
                {"é", "e\u0301"},                         # NFC-equivalent strings
                dml.Set([-0.0, 0.0]),                     # canonical zero
                dml.Set([float("nan"), float("nan")]),    # canonical NaN
                dml.Set([[1], (1,)]),                     # both encode as LIST([1])
                dml.Map([(dml.Set([1, 2]), "a"), (frozenset([2, 1]), "b")]),
            ):
                try:
                    dag.put(bad)
                except dml.InvalidArgumentError:
                    pass
                else:
                    raise AssertionError(f"expected InvalidArgumentError for {bad!r}")

            dag.commit("ok")

        d = main["scalars"].dag
        assert d["nfc"].value == "é"
        assert math.copysign(1.0, d["zero"].value) == 1.0
        assert d["uri"].value == dml.Uri("http://example.com/b~")
```

## Example 2: `dml.Map` and `dml.Set` for unhashable or Python-colliding values

In Python, `True == 1 == 1.0` collapse in a `dict`/`set`, and `list`/`dict`/`set` are unhashable. In DML, `BOOL(True)`, `I64(1)`, `F64(1.0)`, and `LIST([1, 2])` are all distinct, valid `SET` members and `MAP` keys.

```python
from pathlib import Path
import tempfile

import daggerml as dml

with tempfile.TemporaryDirectory() as tmp:
    with dml.open(Path(tmp) / "repo", create=True) as repo:
        main = repo.refs.heads["main"]

        with main.dag("lossless") as dag:
            # Author keys/members Python's built-in dict/set cannot represent:
            m = dag.put(dml.Map([
                (True, "bool"),
                (1, "int"),
                (1.0, "float"),
                ([1, 2], "list-key"),
            ]))
            s = dag.put(dml.Set([True, 1, 1.0, [1, 2]]))
            dag["map"], dag["set"] = m, s
            dag.commit(m)

        node = main["lossless"]

        # .value refuses lossy Python conversion rather than silently dropping keys:
        try:
            _ = node.value
        except ValueError:
            pass
        else:
            raise AssertionError("expected ValueError for lossy MAP projection")

        # Node-level access is 100% lossless (and distinguishes True, 1, 1.0, [1, 2]):
        assert len(node) == 4
        assert node[True].value == "bool"
        assert node[1].value == "int"
        assert node[1.0].value == "float"
        assert node[[1, 2]].value == "list-key"

        # Iterate losslessly as Nodes:
        decoded_pairs = [(type(k.value), k.value, v.value) for k, v in node.items()]
        assert len(decoded_pairs) == 4

        set_node = node.dag["set"]
        assert len(set_node) == 4
        assert {type(item.value) for item in set_node} == {bool, int, float, list}
```

## Details worth knowing

- **No recursion limit surprises**: deep encoding, decoding, and duplicate checking are iterative (nesting > 1,000 levels works cleanly), and cyclic Python containers (`x = []; x.append(x)`) raise `dml.InvalidArgumentError`.
- **Error data is not a dict or a failed DAG**: `dml.Error("example.Failure", "bad input")` is a frozen standalone value encoded as `ERROR`, distinct from its MAP payload. Committing it succeeds with `.error is None`; its canonical equality, exception capture, nested collections and raw-payload fallback are covered in [Lesson 13](13-errors-and-error-dags.md).
- **Node duplicates use datum identity**: two distinct `Node`s holding `"é"` and `"e\u0301"` still reject as duplicate `SET` members or `MAP` keys—even though `Node` objects themselves compare by Python identity.
- **Unordered traversal order**: persisted `SET`/`MAP` iteration follows native canonical ID order, including immediately after `put`.

---

Previous: [Lesson 2: Named bindings, anonymous nodes, and `Node` vs. `Dag`](02-bindings-nodes-and-dags.md) | Next: [Lesson 4: Provenance-preserving collections, indexing, unpacking, and read-only views](04-provenance-collections-and-views.md)

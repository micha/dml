# Session handoff: callable nodes and MULTISET

**Historical context:** This handoff records the pre-implementation state after
PR #126. Native MULTISET and eager persistent-heap authoring are now implemented;
see the current [datum contract](spec/records.md#datum-model) and
[Python collection contract](spec/python.md#intrinsic-collection-calls).
The original notes below remain historical, not current behavior.

**Next session:** Work on native MULTISET before returning to extrinsic functions.
Start by resolving how to project an individual occurrence when several sources
have the same value. No MULTISET implementation has started.

## Authority boundary

This is an informative handoff, not an as-built specification. See
[design decisions](design-decisions.md#callable-nodes-and-collection-identity)
for agreed direction and the [specification map](spec/README.md#concept-ownership)
for implemented behavior. API sketches below are illustrative, not commitments.

## What shipped

[PR #126](https://github.com/micha/dml/pull/126) merged as `b209511` and
`556ccf9` on `master`. [All six CI jobs](https://github.com/micha/dml/actions/runs/50119307104)
passed. This is evidence for the merged code, not for future changes.

- [Nine collection intrinsics](spec/python.md#intrinsic-collection-calls) are
  callable through ordinary exact `dml://builtin/…` URI nodes, including nodes
  recovered through collection projections. `make_list(n, 2, 3)` and
  `dag.put([n, 2, 3])` have identical stored node IDs when `n` is a node.
  Explicit calls, even with zero or only raw operands, are expressions;
  `dag.put([1, 2, 3])` is a constant.
- Evaluation is synchronous and read-only. Storage waits for `put`, assignment
  or `commit`. Two regressions worth guarding against: lazy MAP/SET traversal
  once changed order on persistence, and nested calls repeatedly rebuilt
  immutable datum plans. Revalidate sources against GC without reconstructing
  every result. See [collection tests](../tests/test_porcelain_collections.py).
- The separate [recorded built-ins](internal-builtins.md) and
  [implementation-bound calls](implementation-bound-calls.md) still exist.
  Porcelain does not dispatch through `Recorder`. Do not conflate their
  different getter contracts or treat the examples as a general executor.

## Next iteration: native MULTISET

Use [the two independent identity rules](design-decisions.md#multisets).
In this acceptance example, `a` and `b` are **different stored node IDs**
resolving to the same typed datum, say I64 `42`. Two calls to `dag.put(42)`
will not make such a fixture. Use distinct source DAGs or projections instead.

| Construction | Datum ID | Stored expression node ID |
| --- | --- | --- |
| `multiset(a, b)` | D1 | N1 |
| `multiset(b, a)` | D1 | N1 |
| `multiset(a, a)` | D1 | N2 |
| `multiset(b, b)` | D1 | N3 |
| `multiset(a)` | D2 | N4 |

These are equality classes, not prescribed IDs. Preserve repeated edges even
when storage deduplicates their target. The two sorted sequences are **not**
positionally aligned: validate the multiset of resolved source datum IDs
against the result, not `source[i].datum == result[i]`.

### Questions and implementation checks

1. **Occurrence selection:** SET lookup by value cannot distinguish equal-valued
   sources. Decide how iteration and any projection identify an occurrence,
   including a failed node versus a literal ERROR with the same datum. A
   canonical traversal order need not imply user-visible sequence semantics.
   Ensure the answer works both before and after source node IDs are stored.
2. **Native representation:** a count followed by nondecreasing datum IDs is a
   candidate, not a frozen encoding. Check [datum records](spec/records.md#datum-model),
   `include/dml/record.h`, `src/record.c`, `src/object.c`, `src/author.c`,
   `src/author_wip.c` and `src/profile.c`. Audit contiguous kind/role ranges,
   explicit child counts, sorting and duplicate checks. Keep existing SET
   rejection and LIST ordering intact. Exercise round trips, malformed records,
   nested values, GC, integrity and transfer.
3. **Python surface:** consider a lossless `Multiset` wrapper and a
   `dml://builtin/multiset` constructor. Keep native code authoritative for
   canonical identities. See `python/dml_core.c` and the `_porcelain_datums`,
   `_porcelain_nodes`, `_porcelain_profiles` and `_porcelain_builder` modules in
   `python/daggerml/`. Test raw versus mixed inputs, empty and repeated members,
   Python-equal distinct types, unhashable members, composition, reopening and
   read-only evaluation. A multimap constructor and a frequency operation can
   wait; neither is a prerequisite.

## Return to extrinsic functions later

[Agreed model](design-decisions.md#extrinsic-calls-and-reuse). Open design points:

- **Definition:** a Python-like signature without a body could normalize names,
  positions and defaults into a typed argument MAP. No function type system is
  needed to start. A user-defined URI can distinguish `double` from `square`
  despite identical signatures. Decide whether the reuse key uses that URI
  directly or an immutable functional definition including it. Neither a lookup
  path nor a documentation edit should change the meaning. A URI alone is not
  a graph edge for retention or transfer.
- **Binding:** `f.boundto` would be the fixed current binding; `f.bindings`
  an optional collection of suggestions, not an allowlist. `f.bind(...)`
  derives a callable. Whether the adapter belongs to the binding or execution
  environment remains open.
- **Handoff:** work through `y = await double(x)` with a local subprocess and
  filesystem remote first. The proposed isolated request pins the function and
  arguments without importing the caller's whole history. The child fetches
  the pinned request, builds a result sub-DAG and publishes a guarded successor.
  The caller retains provenance before releasing the ref. Define failure,
  recovery, concurrent joins and cleanup separately. Existing
  [index refs](spec/repository.md#index-refs) are local only.
- **Equivalence:** default to exact typed argument values. Consider explicit
  single-invocation coercions: MULTISET for interchangeable arguments, SET for
  deliberate deduplication, or numeric normalization with loss checks. Decide
  whether normalization changes what runs or only what matches; the latter can
  make result types depend on who ran first. Do not infer associativity by
  inspecting how already-evaluated arguments were produced.

For prior work, see [requests and attempts](spec/glossary.md#request),
[the surviving reuse example](implementation-bound-calls.md#walkthrough-request-b-reuse-a-then-run-b),
[Iteration 25's design discussion](https://github.com/micha/dml/blob/archive/dml-design/discussion.md#iteration25-implementation-only-captures-and-candidate-preparation)
and `git show feasibility-complete:docs/recorded-argument-maps.md`. The
[archived claim model](archive/spec/execution.md#13-idempotent-claim-model)
was a proposal, not evidence of distributed singleflight.

## Working practices

The user prefers Workmux teams for implementation and independent follow-up
review. Follow [AGENTS.md](../AGENTS.md) and `workmux team -h`. Leave the
user-managed `.venv/` and unrelated untracked `docs/plans/test-runtime.md`
alone. Use fresh checkout builds. Follow the [validation policy](validation-policy.md),
including focused native/installed Python checks and `scripts/check.sh --quint`
on final sources. Update the owning contracts and [LMDB diagram](lmdb-entity-diagram.html)
when implementing the new datum, not in advance.

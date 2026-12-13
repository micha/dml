# Native built-ins

## Authority boundary

This document owns shared native fixed-handler evaluation, strict builtin profile
inspection, recomputation, ownership, errors and budgets. [Internal built-ins](../internal-builtins.md)
owns the recorded v1 profile fields, handler arguments and Python recorder API.
[Objects](objects.md) and [records](records.md) own underlying native storage;
[Python APIs](python.md) owns general binding/thread/lifetime rules.

## Services

[`builtin.h`](../../include/dml/builtin.h) is the shared C boundary. Its policy
is separate from the generic porcelain collection recognizer: builtin MAPs
require STRING keys and LIST indices must be nonnegative I64 values. Generic
container selection semantics do not replace these restrictions.

- `dml_builtin_supports()` checks only the exact func/source URI pair, without
  fetching a URI, accessing storage or selecting a fallback. Unknown canonical
  source URIs remain inspectable binding data, not executable handlers.
- `dml_builtin_inspect()` accepts a caller-owned read or unpoisoned write
  transaction. It checks the complete typed dependency closure, including unused
  fields, then validates exact roles, roots, field sets, argument/source values,
  trace positions and return links. It recomputes operation values without
  writing. Its owned graph contains copied profile fields and reached DAG IDs;
  named ordinary source DAGs count as reached but are not builtin profiles.
- `dml_builtin_evaluate()` validates the exact binding and argument profiles and
  stores the fixed result datum and literal node in the caller's write
  transaction. `dml_builtin_recompute()` strictly inspects a value-bearing
  profile and stores its terminal datum and literal node. Neither authors an
  operation, trace or closure profile, publishes refs, starts a nested writer
  or commits.

These services are fixed builtins, not a general evaluator, scheduler, sandbox
or ordinary-function dispatcher. No persisted node kind, role or error payload
schema is added. [Native recording](calls.md) owns recorder/profile authoring
and closure construction. Python retains value conversion, handle ownership and
callback/thread/context/exception integration.

## Ownership and failures

Graphs and values must start zeroed and are released with
`dml_builtin_graph_free()` / `dml_builtin_value_free()`. Input/output,
transaction/repository and optional error storage must not overlap; the public
header states the permitted immutable input aliasing. All returned bytes and
IDs survive transaction and repository close and create no retention roots.
A failed call leaves its output unchanged; every evaluate/recompute failure
poisons a valid supplied writer, so catching an error cannot commit a partial
result. Inspection does not poison the writer or author data.

Native corruption returns `DML_SERVICE_INTEGRITY_ERROR`; unsupported roles,
func/source pairs and argument types return `DML_SERVICE_UNSUPPORTED_PROFILE`.
Resource ceilings return `DML_SERVICE_INVALID_BOUNDS` separately from corruption
and unsupported execution. Allocation failures return
`DML_SERVICE_RESOURCE_ERROR`. Missing MAP keys, duplicate insertion keys and
out-of-range LIST indices return `DML_SERVICE_NOT_FOUND`,
`DML_SERVICE_CONFLICT` and `DML_SERVICE_INVALID_BOUNDS`, respectively, at
`builtin.computation`. They do not create an error profile. A `NODE_ERROR`
value rejects at that stage even when its generic ERROR datum is valid;
a literal ERROR datum remains data. Structural damage to either dependency
still returns an integrity error.

## Bounds

Every transaction service takes explicit `dml_builtin_limits`. Callers may
reduce, but not exceed, these ceilings:

| Limit field | Ceiling | Counted resource |
| --- | --- | --- |
| `profiles` | 64 | Distinct reached DAG IDs, including binding, trace and named source DAGs |
| `map_entries` | 16 | Entries in a builtin MAP container |
| `arguments` | 16 | Argument/source pairs |
| `positions` | 16 | Trace positions, including repeated operation IDs |
| `visits` | `DML_BUILTIN_MAX_VISITS` (1,048,576) | Checked typed objects |

`profiles` and `visits` must be positive; the other ceilings may be zero.
Inspection accepts a copied prior reached-ID set so repeated recorder reads
share the native distinct-DAG budget without charging the same ID twice.
Typed-closure checks also retain the [profile service's structural bounds](profile.md#integrity-errors-and-bounds)
and bounded private scratch. Scratch is not a repository entity or retention
root. Visit limits count the current query's checked closure, not prior reads.

## Python boundary and evidence

The four `core.builtin_*` functions return copied dictionaries/tuples; optional
limits are `(profiles, map_entries, arguments, positions, visits)`, with `None`
selecting native defaults. Inspection's `seen` operand is an immutable tuple of
at most 64 copied IDs. `daggerml.builtin` only hydrates immutable descriptions;
it does not duplicate handler, profile recognition or inspection-budget policy.
It translates domain/profile/budget rejections to `BuiltinError`; integrity,
resource and other native failures retain `core.Error`. A Python allocation
failure while converting a successful mutating result also poisons the writer.

The [installed C consumer](../../tests/installed_builtin.c) constructs profiles
independently with generic codecs and exercises all handlers, strict inspection,
recomputation, named sources, repeated trace positions, limits and owned
lifetimes. [Binding checks](../../tests/test_builtin_binding.py) compare every
handler with independent packed datums and immutable Python descriptions and
inject CPython output-allocation failures. A separate scoped `tracemalloc`
sweep measures post-GC live Python allocation growth for inspection, hydration,
evaluation and recomputation; it does not claim interpreter-wide Memcheck
cleanliness. Test-only native fault/negative checks are not installed. The existing builtin/closure/ordinary workflow replays
remain application-level evidence, separate from core service checks.

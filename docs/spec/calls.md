# Native recording and closures

## Authority boundary

This document owns `include/dml/calls.h`: native builtin-profile authoring,
recorder associations, argument sources, ordered traces, lifecycle, closure
construction/inspection and limits. [Native built-ins](builtin.md) owns fixed
evaluation and strict builtin inspection; its policy remains separate from
[porcelain profiles](profile.md). [Internal built-ins](../internal-builtins.md)
and [implementation-bound calls](../implementation-bound-calls.md) own the Python
interfaces. These services use ordinary DAGs, not new record kinds, a scheduler,
a sandbox or execution attestation.

## Detached state and explicit transactions

`dml_calls_recorder_new` copies explicit limits into an opaque single-use
recorder. It retains copied identities, reached DAGs, successful call positions,
association and poison/terminal state. It retains **no transaction, repository,
LMDB page or application callback**. Every operation accepts an explicit caller
transaction; load and DAG access also accept read snapshots. Authoring requires
an unpoisoned write transaction. The service never starts a nested writer,
commits, publishes refs or executes application code. Application logic may run
between native calls with no LMDB transaction open.

`dml_calls_recorder_poison` makes failure sticky. `dml_calls_recorder_finish`
closes an active successful recorder without committing anything; later append
fails. `dml_calls_recorder_free` releases its state. Copied node results have
separate ownership and use `dml_calls_node_free`; they survive recorder,
transaction and repository destruction, but are not append authority in another
recorder. Copied identities do not pin stored objects: a host using separate
snapshots must retain dependencies against GC. Handles require external
synchronization.

The Python compatibility wrapper `with builtin.Recorder(txn)` deliberately keeps
its supplied caller-owned transaction for whole-batch rollback. Python owns that
transaction/context/exception lifecycle; the native handle does not retain it.
An escaping or caught authoring error aborts that supplied transaction on scope
exit. This compatibility workflow is distinct from a C host using short writers
around individual operations. Already committed short writers cannot be undone
by a later recorder failure.

## Exact profiles and provenance

- `dml_calls_binding_put` authors the strict builtin binding, including unknown
  canonical source URIs without implying executable support.
- `dml_calls_literal`, `dml_calls_source` and `dml_calls_load` return owned copied
  nodes. A named source pins the exact DAG, field name and selected literal node;
  equal values do not substitute another origin.
- `dml_calls_arguments` accepts named recorder-owned sources, canonicalizes and
  sorts STRING keys, rejects duplicate canonical slots, and records both the MAP
  datum values and exact source DAG links. MAP entries contain datum IDs, not
  node IDs. Native association checks reject foreign scopes and altered values.
- `dml_calls_call` requires an argument profile from the active recorder and the
  exact fixed func/binding source pair. It delegates evaluation to the builtin
  service and records the resulting operation. Each successful append occupies
  one ordered trace position even if its content ID repeats.
  `dml_calls_supports` validates and charges an exact captured binding without
  appending a trace position, including bindings prepared but not called.
- `dml_calls_trace` authors those positions; `dml_calls_returned` retains exact
  input, returned-node and trace links with the returned value. `dml_calls_dag`
  validates association before yielding the exact DAG ID.

The v1 roles and layouts are defined in
[recorded profiles](../internal-builtins.md#recorded-profiles). C is the sole
production authoring/validation authority; Python freezes arguments and hydrates
copied descriptions.

## Implementation closures

`dml_calls_closure_put` stores the `implementation-call-closure-v1` role, URI
literals `intent` and `implementation`, and exact named capture DAG links.
Capture names cannot duplicate canonical names or shadow `role`, `intent` or
`implementation`. Capture IDs include ordinary origin captures unchanged.
`dml_calls_closure_inspect` requires exactly the adapter-supplied capture slots,
checks complete typed dependencies before semantic shape, and returns copied
URIs and sorted capture names/IDs. `dml_calls_closure_free` releases the result.
Inspection is read-only: it neither resolves code nor validates
implementation-specific dependency semantics or authorizes execution.

## Bounds, errors and publication

`dml_calls_limits` contains builtin limits plus a capture limit. Defaults and
ceilings are 16 arguments, 16 positions, 64 distinct reached semantic DAGs,
16 builtin MAP entries, 16 captures and the builtin checked-DAG visit ceiling.
Limits may only be reduced. Reached accounting includes bindings, trace and
ordinary named-source DAGs; it is not a bound on the entire native datum closure.
Repeated operation IDs consume separate position slots. Oversized input fails
rather than publishing a truncated result.

Results start zeroed (handle outputs start NULL) and remain unchanged on failure.
Operands, output, state, transaction/repository and diagnostic storage must be
disjoint; immutable inputs may overlap as documented in the header. Unsafe
aliases reject without modifying aliased storage. Native failures poison the
recorder and a valid caller writer; structural closure/binding write failures
also poison their writer. Read-only closure inspection never poisons.
Allocation or write failure therefore cannot be followed by successful commit
of an incomplete mutation. The caller still owns abort/commit and its commit
failure handling. Operation diagnostics preserve the underlying core cause and
stage, with cleanup failures separate; `dml_status` remains core-only. Reduced
fault-injection builds and allocation hooks are test-only, never installed.

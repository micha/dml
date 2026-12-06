# Quint trace interpreter

[`run_histories.py`](run_histories.py) is the shared entry point for the ref,
transfer, staged-import, garbage-collection, and public Python binding suites. Quint
histories, rules, fixtures, and design models live in [`spec/`](../spec/);
replay runners and native checks live here. Run the suites through
[`scripts/check.sh --quint`](../README.md#quint-behavior-checks).

## Direct core replay

Each history is an ordered list of `{ op: str, args: List[str] }` requests.
Each native request names **one DML core function**, without the `dml_` prefix.
The [shared adapter](replay_core.py) resolves handles, object IDs and buffers,
then calls the matching [Python binding](../python/dml_core.c) once. Ref and
Python boundary replay import the same [public module](../docs/spec-next/python.md)
that ships in the wheel. The transfer, staged-import, and collection suites
use a private build with extra output-slot instrumentation, even where a public
wrapper exists. Neither layer implicitly begins, commits or aborts transactions
or judges the outcome.

For example, `txn_ref_create` with `List("writer", "main", "A")` uses the
transaction aliased as `writer` and the commit ID aliased as `A`. A separate
`txn_commit` request publishes the change. Repositories have distinct paths in
the test workspace. Histories explicitly end their transactions and close their
repositories, or release a Python handle to exercise its destructor. For
packed data, bundles and IDs, an operand can reference an output alias or
supply fixture bytes in hex. A bundle operand like `exported~1`
uses the saved bytes with one byte removed from the end.

The adapter records returned statuses and values, including observed output
slots where the API promises to leave them unchanged on failure. The independent
[read-only LMDB scanner](lmdb_inventory.c) observes committed state after every
step, including on other initialized repositories. It cannot see uncommitted
changes. Exported bundles are also read with an independent wire parser. Quint
judges these observations against expected records, dependencies, ref values,
and transaction outcomes. Dispatch errors, missing observations or verdicts,
and insufficient history coverage fail the suite.

## Unified CLI

`cli-workflow` runs [`dml` commands](../docs/spec-next/cli.md) in separate
processes. The [workflow histories](../spec/cli_workflow_histories.qnt) and
[independent Quint rules](../spec/cli_workflow_rules.qnt) check deterministic
JSON, exit/status discriminators, all datum/object decoder shapes, bounded
ordered-parent history, explicit guards and transactional rollback. The runner
observes native heads/tracking/remotes, independent LMDB inventories and data-file
hashes rather than trusting CLI success output. Damaged fixtures and transport
fault injection live only in tests.

The transport matrix uses filesystem, the actual `dml serve` entry through a
portable SSH pipe fixture, and the existing `dml-remote-testrepo` and
`dml-remote-testcas` subprocess adapters. It covers saved and one-shot push,
piece-budget pause/new-process resume, tracking-only fetch, separate offline
apply, historical payload-free lookup and ambiguous-publication recovery. This
does not establish real OpenSSH authentication, AWS/IAM/TLS, or maximum-scale
behavior. Existing transport/conformance suites remain independent gates.

The same runner accepts `--dml /absolute/venv/bin/dml` to exercise an installed
console script. For an installed wheel, invoke it with that venv's Python and
`PYTHONPATH` unset, supplying the built `lmdb_inventory`, `dml-remote-testrepo`,
`dml-remote-testcas` and `cli-ssh` fixture paths as in the Meson test definition.
The final gate is `scripts/check.sh --quint`; the parallel
[Packaging matrix](#installed-wheel-packaging) repeats this workflow against the
installed wheel.

## Installed wheel packaging

[`check_packaging.py`](check_packaging.py) is the separate CI Packaging job on
Linux x86-64/ARM64, macOS ARM64 and Windows x86-64. It does not rerun the full C
core suite. With pip, a C compiler, Python development headers, Meson/Ninja and
[Quint 0.33.1](../README.md#quint-behavior-checks) available:

```sh
python -B tests/check_packaging.py
# Existing log directories are not overwritten; select a new one for a rerun:
python -B tests/check_packaging.py --log-dir build/packaging-rerun-logs
```

The runner accepts `--quint /absolute/path/to/quint`, or `--quint /path/to/node
--quint-script /path/to/cli.js`; `DML_QUINT_SCRIPT` supplies the latter by default.
It configures `build/packaging-check/` with `quint_tests=true` but compiles only
`lmdb_inventory`, `dml-remote-testrepo`, `dml-remote-testcas`,
`dml-remote-testnative` and `cli-ssh`. Wheel builds use pip's isolated build
backends by default. For MSYS2 UCRT64, install its toolchain, Python/pip,
Meson/Ninja, meson-python, setuptools, wheel and Node packages as listed in
[CI](../.github/workflows/ci.yml), then pass `--no-build-isolation` to use those
backends instead. Boto3 and its dependencies are still installed into a clean
adapter venv, not supplied by the host.

Checks run outside the checkout with `PYTHONPATH` unset:

- Build both wheels and audit ZIP metadata/payload with
  [`packaging_audit.py`](packaging_audit.py): core has **no `Requires-Dist`
  headers**, its `dml` entry point and native extension, and no headers, static
  libraries, tests or former `_incremental_s3` bridge; adapter declares bounded
  Boto3, not daggerml, and includes
  its module and console entry point. `wheel-audit-controls` in the Quint Meson
  gate runs [`test_check_packaging.py`](test_check_packaging.py) with synthetic
  positive/negative wheels, including marked dependencies and payload leaks.
- Venv A installs only the core wheel with `--no-deps`; current incremental and
  retained legacy command modules (including full sync's private `_sync_s3`)
  must import from that venv without Boto3. Boto3 and `daggerml._incremental_s3`
  must be absent, and installed `dml --json version` must match canonical
  installed package/library versions.
- Venv B installs only the adapter and its dependencies; both adapter/Boto3
  imports must originate there and daggerml must be absent. On **every OS**, the
  installed executable rejects arguments, bad handshakes and invalid targets,
  returns canonical capabilities using offline dummy credentials, and closes
  with the exact frame, EOF and successful exit.
- On **every OS**, A runs the complete installed `run_cli_workflow.py --dml`
  histories with Quint verdicts, then `check_remote_adapter.py` through the
  native/CAS fixture driver (single/two-target, batching/scalar fallback and the
  opaque repository fixture). SSH is a portable executable fixture, not OpenSSH.
- On Unix, A runs [`smoke_adapter_conformance_s3.py`](smoke_adapter_conformance_s3.py)
  against B's installed adapter and the SigV4 HTTP loopback, requiring **25/25**
  passing checks for both two-target and single-target arrangements. Windows
  explicitly skips this check because its test wrappers need Unix shebangs and
  symlinks; it still runs all portable installed checks above.

Temporary venvs/workspaces are removed; wheels, command/stdout/stderr logs, CLI
observations and Unix S3 reports are retained in the selected log directory. CI
uploads these plus helper Meson logs even on failure. This provides neither
coverage measurement nor real AWS, IAM, TLS or OpenSSH authentication evidence;
large consumers and installed named-remote CLI loopbacks below remain opt-in.

## Named remotes

`quint-named-remotes` replays [core histories](../spec/named_remotes_histories.qnt)
against the public binding, one native API call per step. Independent
[rules](../spec/named_remotes_rules.qnt) check exact requests, packed metadata
bytes, owned get/list results, committed inventory, uncommitted reads, rollback,
strict orphan/tracking guards, atomic prune/delete/recreate, and metadata-aware
collection. A raw LMDB fixture supplies malformed metadata and a dangling orphan
tracking row. Native `repo_check` additionally covers malformed key/value shapes,
UTF-8/NUL/size boundaries, visitor stop/error propagation, allocation/cursor/delete
faults, real map exhaustion, and transaction poisoning. Fault hooks instrument
only test copies, never the installed library.

`named-remotes-workflow` separately observes the installed
[`daggerml.remotes`](../python/daggerml/remotes.py) helpers. Its
[Quint rules](../spec/named_remotes_workflow_rules.qnt) check canonical built-in and
plugin JSON, duplicate/non-object/runtime/credential rejection, atomic explicit-tip
pruning/removal/retargeting, a fetch committed after inspection, unchanged adjacent
namespaces, DMLB/DMLL bytes unchanged by definitions, no definitions on import,
and collection with no remote retention roots. These workflows are not disguised
core API steps. Public binding histories additionally check wrong types/handles,
thread/consumed-handle misuse and copied remote results after deletion and close.

The finite [ordering model](../spec/named_remotes_design.qnt) bounds two remotes,
two endpoints and two tips per endpoint, with one tracking name each. Fetch in
that model resolves a saved definition; explicit-label low-level imports are
outside this workflow and orphan labels have their own transition. It checks
`noMixedTrackingHistory`, `noDeleteWithTracking`, `noCreateOverOrphanTracking`,
`remoteNeverRetainsObjects`, and `atomicRetargetOrRollback`. Four independently
runnable bad transitions are negative controls. TypeScript simulation preceded
implementation validation; a subsequent TLC check with Quint 0.33.1 and Java 21
completed with 15,153 distinct states (13,877,441 generated, depth 11), no violation;
each negative control produced a counterexample. These finite-model results are
not exhaustive implementation evidence.

```sh
quint typecheck spec/named_remotes_design.qnt
quint run spec/named_remotes_design.qnt --backend=typescript --invariant=safety \
  --max-samples=1000 --max-steps=30 --seed=2
quint verify spec/named_remotes_design.qnt --backend=tlc --invariant=safety
# Each bad step must fail with a counterexample, not a tooling error:
quint verify spec/named_remotes_design.qnt --backend=tlc --invariant=safety \
  --init=controlInit --step=badRetarget
```

For an installed-wheel replay, use the outside-checkout setup below and also run:

```sh
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/named_remotes_histories.qnt" "$source/spec/named_remotes_rules.qnt" \
  --remote-inspection-fixture --quint-module "$source/spec/ref_histories.qnt" \
  --quint-module "$source/spec/ref_rules.qnt" \
  --quint-module "$source/spec/named_remotes_histories.qnt"
"$consumer_python" -EB "$source/tests/run_named_remotes.py" "$(command -v quint)" \
  "$source/spec/named_remotes_workflow_rules.qnt"
```

## Interpreter conformance

`interpreter-conformance` checks the replay tooling itself. The
[independent Node driver](check_interpreter.mjs) runs Quint directly and reads
its ITF output without the replay runner's ITF reader or verdict checker.
[Dispatch cases](../spec/interpreter_dispatch.qnt) specify requests and compare raw
observations from a scripted binding and scanner, including exact calls and
handle identities, cleanup, and parsing valid and malformed bundle bytes.
The normal replay suites still check behavior against the live C library.

[Transport cases](../spec/interpreter_transport.qnt) compile and evaluate the actual
encoder output to check ordering, snapshot multiplicity, defaults, and types.
Generated Quint names and source formatting are not a contract. The Node
process separately checks that the real runner accepts a complete verdict and
rejects a missing step verdict even when coverage and controls both pass; see
[requests](../spec/interpreter_verdict_histories.qnt) and
[rules](../spec/interpreter_verdict.qnt).

To rerun just this test after configuring the opt-in build:

```sh
meson test -C build/core-check-quint --print-errorlogs interpreter-conformance
```

## Replay the public binding against the installed wheel

After [installing the binding](../README.md#install-the-python-binding) in a
clean virtual environment and building the opt-in suite, run from outside the
checkout with no `PYTHONPATH`. Set `source` to the absolute checkout path and
`consumer_python` to the virtual environment's Python. Use the scanner
executable for the platform (`lmdb_inventory.exe` on Windows).

```sh
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/ref_histories.qnt" "$source/spec/ref_rules.qnt" \
  --init init --init changedInit --ref-inspection-fixture
"$consumer_python" -EB "$source/tests/run_histories.py" "$(command -v quint)" \
  daggerml.core "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/python_binding_histories.qnt" "$source/spec/python_binding_rules.qnt" \
  --python-boundary --quint-module "$source/spec/python_binding_fixture.qnt" \
  --quint-module "$source/spec/python_binding_histories.qnt"
```

The [binding histories](../spec/python_binding_histories.qnt) pass exact Python types to
`daggerml.core`. The adapter passes typed operands such as a two-item tuple as
`py`, `tuple:2`, and its two operands on a `datum_encode` request. Single
operands can use `py:` followed by one token, such as `py:float:1.5`. Quint
checks exception class, native status and diagnostic, Python result shape and
values, and committed effects. Public inspection cases cover schema reads,
head/tracking lists and exact remote filters, guarded tracking deletion, both
integrity result forms, URI canonicalization, all datum kinds (including SET
members and F64 canonicalization), and DAG binding/view metadata access.

For lifetime checks, the history can retain a capsule after close, commit,
or abort (`py:keep:txn`) or dispatch one of those calls to the history's worker
thread (`py:worker:txn`). Binding-only steps create a tracked bytes subclass
(`track_packed`), attach a view backreference (`link_view`), or drop the caller's
reference (`release`, also with a worker operand). These steps do not invoke a
core function; any automatic cleanup comes from the public binding's destructor.
`retain_result` retains an inspection result, and `retained_refs` or
`retained_integrity` observes that same Python object after the transaction and
repository end. Quint checks copied list/ID ownership, finalizer observations,
worker placement, and readback after the owner resumes.

## Exercised behavior

- **Refs:** create-only refs, successful atomic snapshot publication, explicit
  abort, poisoned rollback, and conditional publication. Enumeration covers empty
  and ordered heads/tracking rows, exact remote filters, uncommitted changes,
  rollback, and nonpoisoning filter errors. Guarded tracking release covers matching
  deletion, stale/missing/invalid guards, isolation from local heads, and explicit
  garbage collection after the final tracking root is released. Quint's histories show
  two callers reading the same tip, one moving it and the stale caller aborting.
  Readback closes and reopens the repository before resolving commits and parents.
  With `--ref-inspection-fixture`, the scanner's explicit setup mode seeds a separate
  `ref-damage` repository before applicable histories: canonical schema, dangling
  head/tracking rows, and one wrong-width tracking row. This is external test
  setup, not a replay API step or installed-library injection. Quint independently
  declares the fixture bytes and checks raw-ID visibility/deletion, malformed-row
  read failures, poisoning deletion failures, rollback, and head isolation.
- **Transfer:** exact self-contained export, dependency ordering, deterministic
  re-export, independent input ordering, malformed and thin bundles, and
  explicit import, inspection and publication. The histories check datums at
  the selected and parent snapshots. The guarded receive history exports by
  ref, moves that ref and collects the exported commit on the source, then
  publishes the already captured bundle to a destination ref. It exercises
  absence, same-tip retry, stale expectation, divergence, and a fast-forward
  through the second parent. Reopen and collection checks cover both the
  published snapshot and an unchanged destination head. Local apply histories
  check both guards (even when both current tips are equal), non-first-parent
  advancement, explicit head creation, rewind and divergence rejection, and
  exact inventory changes. See the [complementary TLC models](../docs/epics/remote-push-fetch.md#design-evidence).
  A separate history records and pins a
  result through individual writes, rejects a distinct duplicate pin, returns
  the result, conditionally publishes it, and releases the staging ref with an
  expected target. Integrity reports and exact typed IDs show what the remaining
  refs retain. The [installed example](../examples/transfer_history.c) separately
  demonstrates invoking an actual caller function.
- **Staged import and collection:** import with or without a retention ref, exact
  rollback of distinct staged results on duplicate refs, stale publication,
  and last-root collection. The histories exercise ref edits before and after
  collection, partial and full sweeps, explicit abort and poisoned commit.
- **Native boundary checks:** separate focused tests exercise raw LMDB corruption,
  map exhaustion, bundle limits and dirty export buffers. They inject allocation,
  ref write, commit and deletion failures. These aren't replay requests and do not emulate core
  operations in the adapter.

## Add a history or operation

Compose existing requests in a `*_histories.qnt` module under [`spec/`](../spec/).
Add a thin Python binding and an argument/result mapping to the shared adapter
only when exposing a new **core function**. Do not add an adapter or a native
replay executable for a new suite. Keep application workflows (such as
publication) as separate requests within Quint histories.

Each `*_rules.qnt` exports `Observation`, `historyVerdicts(observed)`,
`verdictAccepted(verdict)`, `coveragePass(evidence, verdicts)`, and `controlsPass`.
Check exact changes rather than counts where practical, require the histories
that exercise rejection, and retain synthetic controls that reject fabricated
success. Meson can pass local rule imports with `--quint-module`. Encode
arbitrary bytes as lowercase hex in evidence.

## Process integration

### Provenance handoff

Start with [the Quint handoff histories](../spec/handoff_histories.qnt) for the
expected workflow and [the evidence rules](../spec/handoff_rules.qnt) for how a
run is judged.
The histories cover request selection, transfer and restart, no-clobber export,
publication guards and their precedence, and retention through cleanup and
collection. Inspection must report the expected checkpoint and request, and
leave the LMDB data file unchanged even when it rejects a staged result. A
fixture result with a matching lineage but a deliberately wrong scalar shows
that these checks do not recompute the output.

The [process runner](run_provenance_handoff.py) executes the requested steps and
records exit codes, report lines, diagnostics, and filesystem observations. The
[C fixture](handoff_fixture.c) uses public APIs to seed and observe committed
refs and lineage independently of the report. Only bundle paths pass between
handoff roles. Quint—not the runner—checks the observations and requires the
inspection scenarios to be exercised. This is a separate workflow suite; the
core replay above still dispatches one public API call per step.

`provenance-handoff` runs in the opt-in Meson suite. To verify the installed
boundary, [install the C library](../README.md#install-and-link-the-c-library)
and run the same test using only the installed headers and archive. Use the
Python and Quint from the [opt-in environment](../README.md#quint-behavior-checks).
For example, with a Unix compiler driver:

```sh
run_dir=$(mktemp -d "$PWD/build/handoff-test.XXXXXX")
cc -std=c11 -Ibuild/install/include examples/provenance_handoff.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/provenance_handoff"
cc -std=c11 -Ibuild/install/include tests/handoff_fixture.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/handoff_fixture"
python3 -B tests/run_provenance_handoff.py "$(command -v quint)" \
  "$run_dir/provenance_handoff" "$run_dir/handoff_fixture" \
  spec/handoff_histories.qnt spec/handoff_rules.qnt
```

### Filesystem push, fetch and local apply

`filesystem-sync` runs the [example command](../README.md#push-and-fetch-between-filesystem-repositories)
against initialized filesystem repositories. The [workflow histories](../spec/filesystem_sync_histories.qnt)
cover same-tip, stale and divergent pushes, a second-parent fast-forward,
tracking isolated by remote and source ref, divergence and rewind on fetch,
and missing source refs. Exact push and fetch cases distinguish an immutable
source selection from a moving head and check that a wrong source or stale
tracking expectation leaves no residue. The `tip` checks read the exact current
head before and after a move and reject a missing ref or uninitialized path.
They compare committed bytes as well as the inventory. A separate history runs local
inspect and apply with both head and fetch writers between the commands. It checks explicit
creation, same-tip no-op, rewind rejection, and fast-forward through a second
parent after the sender is moved off its original path. The runner then
collects and reads back the receiver's refs and history.

The [runner](run_filesystem_sync.py) captures process outputs, compares complete
LMDB key/value inventories on both sides, and reopens the receiver to read ref
tips, parents, and snapshot values independently of the CLI output. The
[Quint rules](../spec/filesystem_sync_rules.qnt) check that rejected commands
leave no residue, fetch leaves the local head unchanged, and the published
closures still resolve after collection.

To run the workflow against the installed wheel, use the same setup as the
[public binding replay](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_filesystem_sync.py" "$(command -v quint)" \
  "$source/examples/filesystem_sync.py" "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/filesystem_sync_histories.qnt" "$source/spec/filesystem_sync_rules.qnt"
```

#### Recorded scale request by filesystem path

`recorded-scale-path` replays the [path-based workflow](../README.md#hand-off-a-saved-scale-request-by-filesystem-path)
without an SSH process or relay. Its [history](../spec/recorded_scale_path_histories.qnt)
and [rules](../spec/recorded_scale_path_rules.qnt) check that the portable request
can be worked without the requester's plan or private main. A fetch offered the
wrong result must fail before opening its destination, even when the tracking
expectation would admit a write or the destination does not exist. The replay
also checks stale guards, unchanged committed bytes on rejection, and that a
successful fetch changes tracking without moving same-named local heads.
After the worker path is removed, the runner discards the first publication's
stdout, checks refs and the receipt, then retries without any writes.

To replay against the installed wheel, use the
[public binding replay setup](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_recorded_scale_ssh.py" "$(command -v quint)" \
  "$source/examples/recorded_calls.py" "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/recorded_scale_path_histories.qnt" "$source/spec/recorded_scale_path_rules.qnt" \
  "$source/spec/filesystem_sync_histories.qnt" "$source/spec/filesystem_sync_rules.qnt" \
  "$source/spec/recorded_scale_ssh_histories.qnt" "$source/spec/recorded_scale_ssh_rules.qnt"
```

The [bounded TLC design](../spec/recorded_scale_path_design.qnt) checks result
selection before opening the receiving repository, replacement of the tracking
ref, and rollback. It models one export snapshot and concurrent ref edits,
not LMDB storage or process failures beyond an aborted import. Run it outside
the CI gate with Quint 0.34.0 and Java:

```sh
mkdir -p build/recorded-scale-path-tlc
(cd build/recorded-scale-path-tlc && quint verify \
  ../../spec/recorded_scale_path_design.qnt --backend=tlc --search-observations)
```

### SSH push and fetch

`ssh-sync` starts the [transfer module](../docs/spec-next/ssh-transfer.md) as
separate client and restricted server processes. A test-only pipe relay records and
can cut or corrupt bytes between them; it does not run OpenSSH or stand in for
an authentication check. The [runner](run_ssh_sync.py) records process outcomes,
relay observations, and independent LMDB inventories and ref readback. Quint
checks those observations against the [workflow histories](../spec/ssh_sync_histories.qnt)
and [rules](../spec/ssh_sync_rules.qnt). A truncated push request must leave no
residue. Losing the reply after publication must leave the commit published,
report an unknown outcome, and not cause an automatic retry. Separate cases
check invalid framing, stale expectations, all-parent fast-forward, and fetch
tracking isolated from local heads. Exact fetch also rejects a moved head or
bad bundle header before opening the destination, without changing the SSH
request frame.

To replay against the installed wheel, use the same setup as the
[public binding replay](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_ssh_sync.py" "$(command -v quint)" \
  "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/ssh_sync_histories.qnt" "$source/spec/ssh_sync_rules.qnt" \
  "$source/spec/filesystem_sync_histories.qnt" "$source/spec/filesystem_sync_rules.qnt"
```

#### Guarded push receipts

`filesystem-push-receipt` and `ssh-push-receipt` replay separate application
histories against real repositories and subprocesses. The filesystem history
discards stdout; the SSH history uses the pipe relay to lose or corrupt replies
and interrupt or corrupt request frames. [Quint](../spec/guarded_push_receipt_rules.qnt)
checks immutable source selection, absence and same-tip acknowledgment,
all-parent fast-forward, intent collisions, and historical retry after head
replacement and collection. Lookup checks cover operands saved before request,
non-overwrite on save failure, original absence, and lookup after collection
without a source repository or saved bundle. They also cover missing receipts,
intent mismatches, malformed operand files, simulated old-peer opcode rejection,
and malformed or lost SSH replies without fallback. The runner compares entire
committed `data.mdb` bytes as well as inventory on lookup, rejection, and retry.
The separate core transfer replay checks same-root DMLB byte-order collisions
and row-only lookup. Native checks also cover malformed stored receipts and
inject receipt writes and transaction commit failures.

To run both workflows against the installed wheel, use the
[public binding replay setup](#replay-the-public-binding-against-the-installed-wheel):

```sh
for transport in filesystem ssh; do
  "$consumer_python" -EB "$source/tests/run_push_receipt.py" "$(command -v quint)" "$transport" \
    "$source/examples/filesystem_sync.py" "$source/build/core-check-quint/lmdb_inventory" \
    "$source/spec/guarded_push_receipt_histories.qnt" "$source/spec/guarded_push_receipt_rules.qnt" \
    "$source/spec/filesystem_sync_histories.qnt" "$source/spec/filesystem_sync_rules.qnt"
done
```

The [separate TLC design model](../spec/guarded_push_receipt_design.qnt)
bounds the receiver to two heads, two receipt IDs and a fixed DAG, with two
callers that may compete or repeat their exact selected inputs. It assumes
atomic serialized transactions, validated transport, collision-resistant
fingerprinting and independently saved bundle bytes. It checks the safety
of input completion, publication, receipt reuse, and collection, not delivery
fairness, format correctness, storage corruption or source-byte availability.

```sh
mkdir -p build/guarded-push-receipt-tlc
(cd build/guarded-push-receipt-tlc && quint verify \
  ../../spec/guarded_push_receipt_design.qnt --backend=tlc --search-observations)
```

#### Recorded scale request over SSH

`recorded-scale-ssh` reuses the pipe relay to replay the
[recorded scale workflow](../README.md#hand-off-a-saved-scale-request-over-ssh).
The [runner](run_recorded_scale_ssh.py) reports process output, native ref and
object readback, and complete LMDB inventory comparisons. The
[Quint history](../spec/recorded_scale_ssh_histories.qnt) and
[rules](../spec/recorded_scale_ssh_rules.qnt) check the portable closure,
exact selection and staging isolation, successful offline publication, and
unchanged state after wrong request, stale main, plan and tracking selections.
The [bounded TLC model](../spec/recorded_scale_ssh_design.qnt) explores
competing ref edits before the local publication writer lock; it is separate
from replay and is not a model of the network.

`recorded-scale-tracked-receipt` uses the same runner with separate
[histories](../spec/recorded_tracked_scale_receipt_histories.qnt) and
[rules](../spec/recorded_tracked_scale_receipt_rules.qnt). After fetch it moves
the worker offline. It discards the first publication's actual stdout and uses
native reads to check the committed refs and the receipt DAG before retrying.
It checks unchanged inventory and committed bytes on retry and rejection,
including stale guards, each changed receipt operand, malformed receipts, and
mixing receipt kinds. A retry must still acknowledge the original result after
ref replacement and confirmed collection of the old plan, saved main, and
result. A one-shot publication cannot acquire a receipt retroactively.

To replay the receipt history against the installed wheel, use the
[public binding replay setup](#replay-the-public-binding-against-the-installed-wheel):

```sh
"$consumer_python" -EB "$source/tests/run_recorded_scale_ssh.py" "$(command -v quint)" \
  "$source/examples/recorded_calls.py" "$source/build/core-check-quint/lmdb_inventory" \
  "$source/spec/recorded_tracked_scale_receipt_histories.qnt" \
  "$source/spec/recorded_tracked_scale_receipt_rules.qnt" \
  "$source/spec/filesystem_sync_histories.qnt" "$source/spec/filesystem_sync_rules.qnt" \
  "$source/spec/recorded_scale_ssh_histories.qnt" "$source/spec/recorded_scale_ssh_rules.qnt"
```

The separate [TLC model](../spec/recorded_tracked_scale_receipt_design.qnt) starts
after fetch with one plan slot, one tracking slot, and one optional receipt key.
It checks atomic first publication and retry safety as other writes replace
refs and collection removes objects. It abstracts away the wire protocol,
immutable object bodies, and manual changes to a retained receipt. Run it
separately from CI:

```sh
mkdir -p build/recorded-tracked-scale-receipt-tlc
(cd build/recorded-tracked-scale-receipt-tlc && quint verify \
  ../../spec/recorded_tracked_scale_receipt_design.qnt --backend=tlc --search-observations)
```

#### Real OpenSSH loopback smoke (opt-in)

Use a normal unprivileged Unix account with a working local OpenSSH `sshd`,
`ssh`, and `ssh-keygen`. The account must be eligible for public-key login
without PAM. Use the [installed wheel](#replay-the-public-binding-against-the-installed-wheel)
and run from outside the checkout:

```sh
(cd /tmp && "$consumer_python" -IB "$source/tests/smoke_ssh_loopback.py" --sshd /usr/sbin/sshd)
```

Adjust the `sshd` path for your system (omit the option if it is on `PATH`).
The script starts `sshd` on individual connections to a private ephemeral
IPv4 loopback listener. It generates test-only keys and explicitly trusts the
host public key it just generated; no SSH agent, existing keys, or user or
system SSH config are used. Repositories, keys, configs, and process logs are
removed when the smoke exits. Its private server config disables `StrictModes`
for the temporary authorization file; this is not a production deployment
recipe. Some `sshd` builds require existing system prerequisites such as a
privilege-separation directory; the smoke does not set up or modify them.

The smoke verifies exact `push`, `tip`, and exact `fetch` against the installed
client and forced-command endpoint. It checks that a moved source head fails
an exact fetch without touching the destination, then reads both repositories
independently. It also checks that an unknown host key, unlisted client key, and unexpected
SSH command are refused. A separate endpoint discards the first receipted
push reply after publication. It changes the receiving head and collects the
original history, checks historical acknowledgment by both SSH and direct
filesystem without changing committed bytes, and rejects a colliding intent.
A third isolated endpoint runs the recorded example from the checkout with
the installed package. It verifies the exact push and
fetch over authenticated SSH, shuts down the endpoint and moves the worker
repository, then checks offline inspection and publication. The first successful
publication discards stdout; native reads verify the commit before retry. The
smoke retries immediately and after moving `main` and tracking, reusing the
plan pin, and collecting the original plan and result. It checks the exact
receipt report, compares committed bytes on rejection and retry, and verifies
the offline worker is unchanged. The smoke runs separately from
`scripts/check.sh --quint` and is not a portable replay dependency.

### Direct S3 push and fetch

`s3-remote` exercises the [installed S3 application contract](../docs/spec-next/s3-transfer.md)
against real DML repositories and a deterministic conditional object store. It
uses no SDK, network or credentials. The [runner](run_s3_remote.py) records the
written heads, receipts and blob digests independently of command results, the
store requests, and the native inventory and lineage. The
[Quint rules](../spec/s3_remote_rules.qnt) judge the
[histories](../spec/s3_remote_histories.qnt), including competing clients,
interrupted upload and publication, exact historical acknowledgment, corruption
and tracking without a local head change. Run with `scripts/check.sh --quint`,
or `meson test -C build/core-check-quint --print-errorlogs s3-remote`.

`legacy-s3-sdk-diagnostics` separately runs [`test_s3_sdk.py`](test_s3_sdk.py)
without an installed SDK or AWS access. Import and service-model fixtures check
`sdk_unavailable`, `sdk_incompatible` and the compatible client path. Both failure
diagnostics name the explicit `boto3>=1.35.69,<2` requirement, not a removed extra.
This focused presentation check does not replace real-SDK loopback coverage.

The [design model](../spec/s3_remote_design.qnt) checks finite publication
interleavings separately. With Java available, run
`quint verify spec/s3_remote_design.qnt --backend=tlc --search-observations`.
The model starts with two initialized heads and assumes an intact store with
strongly consistent reads, serialized ETag CAS, and immutable staging. First
creation is covered by replay. Quint 0.34.0 with TLC explored 4,678 distinct
states and reached all nine design observations.

For the legacy real SDK boundary, install the wheel and `boto3>=1.35.69,<2` in a clean
virtual environment and run from outside the checkout with no `PYTHONPATH`:

```sh
(cd /tmp && "$consumer_python" -EB "$source/tests/smoke_s3_loopback.py")
```

The smoke invokes the installed command through Boto3, using a private loopback
HTTP endpoint and dummy credentials only. It checks signed conditional headers,
checksum, conditional 409/412 responses, no retry after losing a publication
acknowledgment, and `lookup-receipt` without a source repository or bundle file.
It also exercises exact source selection, legacy syntax, local tracking with
offline inspect/apply, and rejection of a region redirect without replay. It
does not exercise AWS IAM, TLS, or the actual S3 service.

### Resumable full repository sync

The additive [full-sync-v1 contract](../docs/spec-next/full-sync.md) is covered by:

- `quint-file-transfer`: actual single C API calls per replay step, typed/all-parent
  closure, exact LMDB inventory rollback, guarded heads and tracking rewind.
- `native-file-transfer-boundaries`: malformed/truncated/thin/unrelated streams,
  content IDs, map exhaustion after forced dirty-page spill, rollback/reopen/retry,
  no implicit repair of damaged old history, receipt profile isolation.
- `quint-incremental-native`: one C API call per step for every typed bounded
  frame export, no-clobber/mode/type rejection, and exact profile-3 metadata
  insertion, collision and historical lookup/replay after collection. Independent
  documented byte vectors predict receipt bytes; Quint owns inventory verdicts.
- `native-incremental-transfer-boundaries`: byte-exact typed frame export,
  old-reader snapshot export after a concurrent GC writer commits, external file
  survival, legitimate over-limit native records, record-local export despite a
  missing/oversized child, corrupt requested IDs, and profile-1/2/3 isolation.
- `full-sync-filesystem`: separate CLI processes, durable pause/resume after
  retiring the source, no early publication, tracking-only fetch, old read-snapshot
  isolation, offline inspect/apply, saved receipt after head movement/collection,
  changed-intent refusal, and exact-stream-only completion reuse. A different
  16-frame snapshot sharing 15 hashes must transmit all frames in its own scope;
  a new process reuses that exact scope's two completed files. Quint owns verdicts.
- `full-sync-protocol`: actual subprocess pipes through the SSH client framing,
  malformed or wrong IDs/statuses, truncated replies, close/trailing/exit failures,
  and conservative publication ambiguity. Three additional nonnetwork cases
  check the new S3 profile's 877-byte prefix/key limit before SDK setup. This is
  not OpenSSH authentication.

These suites run in `scripts/check.sh --quint`. Finite preimplementation design
checks are in [resumable_sync_design.qnt](../spec/resumable_sync_design.qnt),
[the exact-stream scope supplement](../spec/resumable_scope_design.qnt), and
the complementary [S3 CAS model](../spec/s3_remote_design.qnt); their bounded
assumptions/results are recorded in [validation evidence](../docs/full-sync-validation.md).

For **installed** Unix consumers with real private OpenSSH and Boto3 loopback,
install the wheel and `boto3>=1.35.69,<2`, then run with a fresh persistent evidence path
outside disposable `build/`:

```sh
(cd /tmp && "$consumer_python" -IB "$source/tests/smoke_full_sync.py" /tmp/dml-full-evidence)
```

The default selected closure is nine distinct 8-MiB payloads (over the old 64-MiB
cap), including two parent branches. The script checks exact payload hashes,
reopened source-independent history/GC, new-process piece reuse, corrupt/missing
pieces, source-head movement, offline apply, no early publication, exact receipts
and lost final replies. S3 checks real signed SDK requests, immutable conditional
staging, full checksum HEAD reuse without body retransmission, and a racing
unrelated metadata CAS. All three backends must transmit a new 46-frame snapshot's 45
shared hashes in its own namespace, then reuse only exact-stream progress on
new-process resume. Capability refusal is checked before staging mutation,
including metadata lacking the exact-stream marker.
Each CLI reports Python traced peak, process VmHWM where available and externally
sampled anonymous/RSS memory. `--extra-commits 9 --backend filesystem` doubles
payload without increasing record size. This opt-in evidence does **not** test
real AWS, IAM, TLS, maximum profile capacity, Windows or 32-bit large transfers.

### Incremental repository sync

The separate [incremental contract](../docs/spec-next/incremental-sync.md) adds:

- `incremental-sync-filesystem`: new CLI processes, actual frame-body counters,
  cold native inventory after deleting fixture-owned external cache, changed
  snapshot push/fetch, source-independent pause/resume, same-tip no payload,
  stale guards, tracking-only fetch, offline apply and historical receipts.
- `incremental-sync-protocol`: lying availability, deletion/corruption after
  probing, forged typed manifest identity, a thin stream despite native records,
  second-parent ancestry, divergent rejection, M1/capability refusal, cache-option
  applicability and bounded SSH inventory acknowledgment/exit failures. Real
  LMDB head lists exercise exact sorted replies above 1 MiB, clean server
  `invalid_bounds` above the 10-MiB reply bound, and oversized rogue-wire replies
  classified `transport_error` with child reaping. Scalar requests/replies remain
  4096 bytes and batches 64 KiB; CAS metadata remains separately bounded to 1 MiB.
- `incremental-sync-s3`: conditional/checksum disk fixture, multi-head/receipt
  preflight, distinct-piece HEAD dedup, warm verified control cache, missing/corrupt
  old/other-head/historical-manifest no-repair, bounded final candidate/old-piece
  rechecks with a three-item batch limit, late missing/checksum/size faults despite
  warm caches, stale/checksum/CAS/lost-ACK cases, and damaged selected source
  rejected despite complete native receiver reuse. Its 22 Quint scenarios use
  [`incremental_s3_bridge.py`](incremental_s3_bridge.py), the test-only
  embedded-client bridge to the installed `ObjectStoreEndpoint`. The bridge is
  not part of either wheel; production S3 sessions use `dml-remote-s3`.

The native single-C-call and boundary suites listed above cover the bounded
record exporter and isolated profile-3 receipts. Quint judges replay observations;
application histories do not replace native API replay. Preimplementation finite
TLC checks are [incremental_sync_design.qnt](../spec/incremental_sync_design.qnt)
and [incremental_s3_design.qnt](../spec/incremental_s3_design.qnt). See
[the evidence record](../docs/incremental-sync-validation.md) for assumptions,
negative controls and exact results.

For the installed large consumer, build both wheels and install them in **separate
clean virtual environments**. Environment A needs only `daggerml`; environment B
needs `dml-remote-s3` and its declared Boto3 dependency. The main wheel has no
`Requires-Dist` entries and A must not contain Boto3. For example, after building
the wheels into an external `$wheels` directory:

```sh
python3 -m venv /tmp/dml-consumer-a
python3 -m venv /tmp/dml-adapter-b
/tmp/dml-consumer-a/bin/pip install "$wheels"/daggerml-*.whl
/tmp/dml-adapter-b/bin/pip install "$wheels"/dml_remote_s3-*.whl
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_incremental_sync.py" /tmp/dml-incremental-evidence \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3)
```

Use fresh evidence paths outside the checkout and disposable `build/`. The harness
imports shared test helpers from `tests/`; its consumer and adapter children use
`-IB` and installed packages. The test-only PATH wrapper selects B's interpreter
from the console-script shebang (including pip's long-path shell trampoline),
then imports the installed adapter. It does not assume A has the SDK. It patches
the child SDK only: path-style loopback endpoint, dummy credentials, no proxies,
nonloopback SDK egress rejection, and out-of-band assertions checked by the parent.
No fault or endpoint override is installed in either wheel. `--s3-adapter` defaults
to the installed executable found on PATH.

The default first closure exceeds 64 MiB. A changed value adds six frames totaling
1452 bytes to 45 shared frames. The installed filesystem/restricted OpenSSH/SigV4
Boto3 loopbacks independently verify exact all-parent contents and count actual
record body bytes both directions, including S3 PUT readback and cold old-history
validation GETs. S3 also records **all** metadata/manifest bodies and GET/HEAD/PUT
counts. The fixture has two heads/three receipts before the changed push. It uses
explicit global `--manifest-cache PATH` for warm S3 publication checks and turns
it off for the cold control comparison. Preflight's per-phase dedup assertion is
in the focused Quint suite; total installed-operation HEAD counts include final
validation and source checks, not just preflight.

The script covers new-process interrupted push/fetch and lost piece/final replies,
selected source changes, no early refs, cold native reuse, corrupt completions,
S3 no-repair/source-damage rejection and metadata-only historical lookup without
source/payload. It does not exercise real AWS/IAM/TLS, remote GC, maximum profile
size, Windows/32-bit large transfers, or constant total RSS. Evidence is retained
outside disposable `build/`; no unrelated data is cleaned up.

#### Installed named-remote CLI loopbacks (opt-in)

With the same split venvs, a normal unprivileged Unix account and working local
OpenSSH prerequisites, run the installed `dml` console script end to end:

```sh
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_cli_loopback.py" /tmp/dml-cli-evidence \
  --dml /tmp/dml-consumer-a/bin/dml \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3 --sshd /usr/sbin/sshd)
```

`--backend {ssh,s3,all}` selects the transports (default `all`). SSH runs a real
private `sshd` with generated host/client keys, pinned known-hosts, disabled
forwarding and a forced command launching **installed `dml serve`**. A test-only
byte relay records actual piece bodies and can discard a durable publication's
reply; it does not monkeypatch the endpoint. Unknown host key, unauthorized client
key and unexpected original command are negative checks. This temporary setup
uses `StrictModes no`; it is not a production SSH configuration recipe.

Both transports cover init and named remote add/list/show, offline prepare,
paused push/resume after source retirement, tip/ls-remote, paused fetch/resume,
tracking inspection, offline guarded apply, changed push/fetch with exactly
**1452 new frame bytes**, and payload-free historical lookup. The CLI fixture uses
nine 64-KiB values; the separate default incremental smoke above supplies the
75-MiB evidence. S3 additionally compares cold/warm verified manifest caches,
forces overlapping real HTTP HEADs at default 8 and explicit 16/32 workers, checks
serial 1-worker operation, and rejects runtime-option persistence in saved intent
and native remote metadata. Pool sizing supports all 32 allowed HEAD workers.
The shared store checks SigV4 HMAC signing, conditional checksums, service checksum
HEADs and actual request/response body counts. It injects redirect, unrelated CAS,
explicit conditional 409, lost final ACK, stale guard and missing/corrupt old-piece
failures; no-repair failures require zero PUTs. Faults remain strictly in `tests/`.
The stdlib helper's own signature-tampering, atomic competing-writer, body-count,
shebang and swallowed-egress-assertion regressions run in the Unix gate and can
also be checked directly:

```sh
python3 -B tests/test_s3_loopback_support.py -v
```

Optional `--s3-endpoint-url http://127.0.0.1:PORT` repeats the positive CLI workflow
against an extra externally managed local service, such as Floci. Precreate bucket
`dml-full-fixture`; a unique prefix avoids collisions. The wrapper still restricts
SDK requests to that exact loopback HTTP endpoint. This supplementary run does not
infer/check that service's wire bodies, concurrency, signature enforcement or
fault behavior. It is not real AWS/IAM/TLS coverage. These installed loopbacks are
opt-in, not part of the portable Quint gate. The separate reusable adapter checker
is described [below](#standalone-black-box-adapter-conformance).

### Executable remote adapters

[The normative adapter contract](../docs/spec-next/remote-adapters.md) separates
repository mode from CAS-store IO. `remote-adapters` replays subprocess transport
and shared native CAS workflows against test-only stdlib fixtures, with portable
C launchers for executable discovery. Quint owns the behavior verdicts; Python
reports status, repository changes, wire operations and child reaping. Negotiated
batching requires zero scalar piece probes across preflight, copy, publication
and fetch; the unbatched fallback requires scalar piece probes and zero batches.
Scalar manifest probes remain allowed. Repository head enumeration covers exact
replies above 1 MiB within the 10-MiB limit, clean `invalid_bounds` overflow and
raw-wire overflow with child reaping; the independent black-box checker's framing
self-tests cover the same reply limit and unchanged 4096-byte request bound.
CAS metadata retains its independent 1-MiB limit. Quint negative controls reject
regressions in both modes.
`remote_adapter_histories.qnt` owns the selected history set and
`remote_adapter_rules.qnt` owns acceptance. Standalone SDK request/framing tests
are independent of daggerml:

```sh
python3 -m unittest discover -s adapters/dml-remote-s3/tests -v
```

For the installed-wheel boundary, use the clean consumer setup above, run
outside the checkout with no `PYTHONPATH`, and select the platform's launcher
suffix (`.exe` on Windows):

```sh
"$consumer_python" -EB "$source/tests/run_remote_adapter.py" "$(command -v quint)" \
  "$source/spec/remote_adapter_histories.qnt" "$source/spec/remote_adapter_rules.qnt" \
  --testrepo-exe "$source/build/core-check-quint/dml-remote-testrepo" \
  --testcas-exe "$source/build/core-check-quint/dml-remote-testcas"
```

#### Standalone black-box adapter conformance

`tests/check_remote_adapter.py` accepts an arbitrary adapter executable and JSON
target, without fixture trace files, runtime fault knobs or remote filesystem
inspection. It requires an installed `daggerml` consumer (or the build's binding
environment) and no SDK in that consumer environment. For example:

```sh
"$consumer_python" -EB "$source/tests/check_remote_adapter.py" \
  --backend s3 --executable /path/to/dml-remote-s3 \
  --target-json '{"bucket":"disposable-test-bucket","prefix":"conformance","region":"us-east-1"}' \
  --runtime-option head_workers=4 --alt-runtime-option head_workers=2 \
  --mode cas-store --json --report /tmp/adapter-report.json
```

**Use fresh, disposable targets.** The checker writes immutable objects,
`metadata.json`, heads and historical receipts; it does not delete or restore
remote data. Target JSON omits `backend`. Optional `--wire-target-json` separates
low-level wire probes from workflow publication. If omitted, both layers share
one target; the CAS wire layer finishes with canonical empty incremental metadata
before the workflow starts. `--executable` is optional when the trusted executable
is already on PATH. An explicit executable is exposed through a private child-only
PATH directory, including `.exe` discovery on Windows; it is never run via a shell.
`--mode auto` is the default. Runtime options are repeatable `KEY=JSON` values;
alternative options must retain the same endpoint identity.

The low-level layer checks capabilities/identity, strict canonical frames, binary
payloads/checksums, immutable writes, ordered full-size batches, invalid bounds,
framed rejections and clean close. CAS mode additionally checks absent/current/
stale metadata conditions. Its strict conditional-store profile intentionally
requires `{"published":false}` for a non-null expectation against absent metadata,
followed by independent proof of continued absence. This is stronger than the
[wire contract](../docs/spec-next/remote-adapters.md#cas-store-mode), which also
permits `write_rejected` for a definite unretried recognized 4xx. Such a rejection
fails this suite's stricter profile; it does not alone establish a wire-protocol
violation. The workflow layer uses fresh consumer processes for
paused/resumed push and fetch, verifies exact all-entity contents independently,
checks guarded and all-parent fast-forward publication, head enumeration (when
supported), historical exact lookup, local-head preservation and offline apply.
`--opaque-repository` visibly skips only divergent-publication rejection for the
transport-only repository fixture; it is not appropriate for a native repository
adapter. Unsupported optional features are reported, not silently assumed.

The portable gate runs `remote-adapter-black-box` against the native LocalEndpoint
wire fixture, the shared CAS fixture (each with separate and shared targets),
their scalar-fallback profiles (also absent optional native head enumeration),
and the explicitly opaque repository fixture. `remote-adapter-black-box-controls`
requires broken framing/checksum/immutability/batching/close/identity/CAS adapters
to fail; `remote-adapter-fixtures` independently checks fixture rejection,
bad-upload preservation and truncated-upload temporary cleanup. Existing Quint
adapter histories remain independent.
These bounded cases do not prove arbitrary adapters, maximum-size transfers,
cloud IAM/TLS or concurrent administrator safety.

For the real installed S3 adapter, reuse the clean split environments above:

```sh
(cd /tmp && env -u PYTHONPATH /tmp/dml-consumer-a/bin/python -B \
  "$source/tests/smoke_adapter_conformance_s3.py" \
  --s3-adapter /tmp/dml-adapter-b/bin/dml-remote-s3 \
  --work /tmp/dml-adapter-conformance-evidence)
```

This driver (also run by the Unix Packaging jobs) checks both target arrangements against the SigV4 conditional
HTTP fixture using the unmodified installed adapter in environment B, with
`head_workers=4` and alternate `head_workers=2`. Add
`--s3-endpoint-url http://127.0.0.1:PORT` to repeat against an external loopback
service such as Floci; first create bucket `dml-full-fixture`. Unique prefixes
avoid collisions. Both target arrangements are attempted even if one fails;
reports and captured stdout/stderr are retained under `--work`. External-service
wire/signature enforcement is not inferred from the in-process fixture's
observations. No fault/endpoint hooks are installed
in either package, and this is not real AWS/IAM/TLS evidence.

Local Linux/aarch64 validation used fresh CPython 3.13 split environments: A had
only `daggerml` (no Boto3 or `Requires-Dist`), and B had `dml-remote-s3`/Boto3
1.44.19 (no `daggerml`). Seven installed fixture arrangements, 12 rejection
controls, four fixture regressions, 13 standalone adapter unit tests, six
loopback-support unit tests and the 63-test `scripts/check.sh --quint` gate
passed. Both real-adapter SigV4 loopback arrangements passed all 25 reported
checks, including AWS S3's HTTP 404 `NoSuchKey` response for `If-Match` against
an absent `metadata.json`.

Floci 2.6.0 (`floci/floci@sha256:8e4febf54c41...`) also passed all 25 reported
checks in both two-target and single-target arrangements after `dml-remote-s3`
mapped unretried `404 NoSuchKey` on `IfMatch` metadata CAS writes to
`{"published":false}`. This establishes end-to-end interoperability against that
local emulator only, not emulator signature enforcement, wire byte accounting,
fault injection or real AWS/IAM/TLS behavior.

#### Earlier executable-adapter validation

The slice's local Linux/aarch64 validation passed all 59 adapter cases, 13
standalone SDK/framing unit tests and the complete 58-test `scripts/check.sh
--quint` gate. A clean installed CPython 3.13 wheel repeated public ref/binding
replay and all 59 adapter cases outside the checkout; its METADATA contained no
`Requires-Dist` entries. A supplementary installed CLI smoke covered generic
`--backend`/`--target-json`, ephemeral runtime options and explicit pause/resume.
macOS/Windows, real AWS/IAM/TLS and maximum-size payloads were not verified here.

Before implementation both peers reviewed
[`remote_adapter_design.qnt`](../spec/remote_adapter_design.qnt). Quint 0.33.1 /
TLC / Java 21 checked 834 distinct states (1732 generated), depth 10, with no
safety violation. Bounds: two modes, one head/candidate, two **complete** intent
identities, batches 0–3 against bound 2; checksum/native validation is abstracted,
and trusted immutable-store writers never delete/overwrite completed data.
Each independently runnable negative control produced its intended invariant
counterexample, including the extra batch bound:

```sh
quint verify spec/remote_adapter_design.qnt --backend=tlc --invariant=safety
# Repeat for each action:invariant pair:
# badHandshake:noMutationBeforeHandshake badAtomic:atomicPublishOrNoChange
# badUnknown:postPublishCrashIsUnknown badFetch:fetchNeverCorruptsLocal
# badReceipt:exactReceiptRecovery badBatch:boundedBatch
quint verify spec/remote_adapter_design.qnt --backend=tlc \
  --step=badHandshake --invariant=noMutationBeforeHandshake
```

EOF/crash/timeout/malformed/nonzero after sending publication remain ambiguous,
including after an apparent acknowledgment; explicit exact receipt lookup uses
a new negotiated session. These finite-model results are design evidence, not
proof of the subprocess implementation or real AWS/IAM/TLS behavior. Fixtures
and fault injection are not installed in daggerml or the standalone adapter.
The LMDB diagram was reviewed: no persisted entity/key/retention or depicted
native validation boundary changes in this slice.

### Recorded calls

The [Python example](../README.md#record-two-composed-calls-in-python) uses the
public binding. The [workflow runner](run_recorded_calls.py) launches separate
CLI processes and observes their reports, diagnostics, repository presence, and
changes to `data.mdb`. The [Quint histories](../spec/recorded_calls_histories.qnt)
also request individual native reads and fixture writes on the same repositories.
The [rules](../spec/recorded_calls_rules.qnt) compare CLI reports to independent
native reads of commit parents, tree entries, and producer DAG edges.

For split recording, the runner passes an explicit immutable ID, never the
current pin target. CLI steps can name a prior receipt or use `native:<alias>`
for a native ID. Native ID operands can use `sum:<ref>`, `scale:<role>:<ref>`,
or `plan:<alias>` for prior CLI receipts. Quint checks that two equal-valued
sums remain distinct producers and that read-only reports stay the same after their
pins move or are deleted. For failed writes, Quint distinguishes stale and
missing pins, occupied refs, overflow, and out-of-range input. It checks file
preservation where applicable and uses native reads to verify that candidate
values and refs were not left behind.

The [stored-evidence histories](../spec/recorded_calls_stored_histories.qnt) build a
producer that stores `-17` for `2 + 3`. Inspection preserves that result and a
stored scale result of `-98`; fresh execution with factor 6 instead computes
`-102`. The histories also exercise an unsupported implementation, a result
whose input DAG does not match its equal-root parent, and a literal input used
in place of a sub-DAG edge. The workflow runs in the opt-in Meson gate.

The [one-way bundle handoff](../README.md#compose-from-a-producer-in-another-repository)
exercises the same caller on a second repository through the public binding.
The [outbound histories](../spec/recorded_calls_outbound_histories.qnt) check no-clobber
export, create-only staging, and release guarded by the exact parent and input
DAG. They check that both links survive collection while an unpinned decoy is
swept, and that transferring the stored sum does not change the value consumed.
A separate history truncates a copy of a bundle by one byte, checks that it
publishes neither the staging ref nor any object from its closure, and then
imports the intact bundle. The runner only performs the requested file edits
and reports observations; Quint checks the outcomes.

The opt-in Meson gate runs [durable plans](../spec/recorded_calls_plan_histories.qnt)
and [receipt histories](../spec/recorded_calls_receipt_histories.qnt) under a separate
`recorded-calls-durable` entry, using the same replay runner.

The [return and publication history](../README.md#return-and-publish-a-recorded-scale)
checks exact result export and staging, rejection of a same-valued wrong producer,
and conditional publication to either an absent or an existing `main`. Two scales
of a zero sum share an output node but record different factors. Even when the
exact result is staged and `main` matches, publication rejects the wrong factor
and accepts the same result with the matching expectation. Any rejection must
leave committed bytes unchanged. Success releases the staging ref and leaves both
calls readable after a sweep. The stored-result return history checks that
publication preserves the worker's `-98` and exact report, and that both physical
links survive collection without a source producer pin. The late-guard history
checks that moved and missing staging pins roll back `main` changes and that a
staging alias of `main` is rejected.

The [durable-request history](../README.md#save-a-scale-request-before-sending-it)
starts separate processes for planning, dispatch, work, staging, and publication.
It checks two requests with the same zero-valued sum and different factors, and
rejects a wrong request, stale plan, stale staging selection, and stale `main`
without changing committed bytes. `recorded-calls-durable` verifies that the
captured tip is not exported when unrelated to the request and resumes
publication without the bundles or producer pin. It rejects a future
implementation at work time, and a forged factor or input edge under the
right request parent. Native reads check exact lineage after collection.

The [publication retry history](../README.md#retry-bundle-file-publication-if-its-acknowledgment-was-lost)
checks first publication, a matching retry, rejection under a missing or occupied
key, and a retry after a second publication and collection. The retry must return
the first result ID without changing committed bytes or the newer tip.
`recorded-calls-durable` reads the native receipt DAG, checks each key field
independently, and verifies rollback of tentative receipts. It retries with
all original guards satisfied, then after ref reuse and actual reclamation
of the old commits.

The [abandonment history](../README.md#abandon-a-scale-request-without-publishing)
checks that a late staged result cannot publish after abandonment, no receipt or
`main` appears, and a stale ID cannot delete a replacement plan under the same
name. Removing the replacement leaves the exact staged result intact. The
publication retry history covers the opposite order: a consumed plan cannot be
abandoned, and the publication receipt still acknowledges success.
`recorded-calls-durable` checks abandonment with a moved `main`, invalid and
non-plan selections, exact ref preservation, and explicit collection.

The [reuse history](../README.md#reuse-an-explicitly-selected-local-scale-result)
retains one worker result locally and publishes that same commit through two
exact plans without dispatching more work. Replay rejects stale selections,
a wrong request for a zero-valued sum, and an occupied staging ref even at the
same ID. It also checks that a moved `main` blocks publication but not staging,
that abandonment blocks both commands, and that the original result and
receipt survive unchanged.

The [recorded reuse publication history](../README.md#publish-reuse-with-a-durable-record)
publishes the same result ID first from a freshly staged bundle, then by explicit
reuse. Only the reuse path leaves an inspectable record. Replay also checks
that stale `main` and abandoned plans cannot leave a record, that the result pin
survives, and that `main` still reports the original graph. The separate
[`recorded-calls-reuse` entry](../spec/recorded_calls_reuse_histories.qnt) stages and
publishes a stored result whose execution would overflow. It checks the exact
`main` move and stored proof graph, sweeps an unpinned alternate, and verifies
rollback even when the occupied ref holds the proof the caller would create.

The [version selection history](../README.md#select-a-scale-implementation-version)
checks that the default and explicit `@1` plans have the same ID, then runs `@1`
and `@2` through separate worker commands. The recorded calls share arguments
and an output node, not request, call, or result IDs. Replay checks rejection
without writes for an unsupported version and for cross-version publication
and reuse, then publishes and reuses the matching `@2` result. The durable
entry rejects execution of an imported future request. The reuse entry
exercises the exact request parent with a wrong implementation in the body.

The [durable selection history](../README.md#save-a-result-selection-before-publication)
checks that selection works with stale `main`, and that publication through a
new plan still uses the original result after its pin disappears and collection
runs. It distinguishes two selection IDs for the same request and result,
rejects cross-version reuse and occupied outputs without writes, and inspects
both the selection and the completed reuse record. The
[`recorded-calls-selection` entry](../spec/recorded_calls_selection_histories.qnt)
transfers a choice without its private plan or prior tip, publishes without
the old result pin, and checks which exact commits the proof keeps after
collection. It also runs select, inspect, and publish against malformed
persisted records with a valid counterpart.

The [execution attempt history](../README.md#distinguish-two-executions-of-the-same-request)
executes the same saved `@2` request twice in separate worker processes and
transfers the two distinct attempt commits. Both retain the same result ID
printed by `work-scale`. The runner uses exact native ref deletions as fixture
steps to simulate another writer. Quint checks rejection without writes after
the attempt or selection pin is replaced by a same-result occurrence and checks
publication from the surviving choice after collection. The selection entry
checks that reusing the same UUID produces the same attempt, reads the ordered
native parents and literal fields, distinguishes malformed nested records and
UUIDs, and checks reachability with the proof as the sole root. The
[`recorded-calls-python` histories](../spec/recorded_calls_python_histories.qnt) call the
example functions directly with values the CLI cannot pass. Quint checks the
exception and diagnostic, that the function never converts the path, and that
the repository is not created or changed.

The [versioned attempt selection history](../README.md#record-a-new-version-of-an-attempt-selection)
executes new attempts after the initial choice, adopts independently on two
branches, and explicitly reselects the original attempt on a descendant.
Replay checks exact version matching even when two versions select the same
attempt, rejects an occupied ref without writes, and reads reuse records for
the different choices after the attempt pins are removed and collection runs.
The separate [`recorded-calls-adoption` entry](../spec/recorded_calls_adoption_histories.qnt)
checks adoption after abandoning the plan, native parent order, and retention
through the adopted version after collection. It runs adopt, inspect, and
publish against malformed stored chains and inspects a valid chain of 1,025
alternating adoption links.

The [intent policy history](../README.md#set-a-reuse-default-for-the-scale-intent)
checks both defaults and overrides using the real CLI. It distinguishes a
missing selection from a moved selection, checks that fresh routes ignore a
moved slot, and verifies that reuse reports the original attempt and leaves no
live plan. Replay checks atomic rejection and decision readback after
collection. The separate [`recorded-calls-policy` entry](../spec/recorded_calls_policy_histories.qnt)
reads the captured prior `main` and ordered policy decision parents natively,
checks distinct decision IDs for equal intent, and exercises malformed
persisted policies and decisions.

The [implementation default history](../README.md#choose-an-implementation-from-a-pinned-intent-definition)
checks that pinned versions choose independently, an explicit implementation
can still reuse, and an exact but incompatible selection cannot satisfy a
request. It exercises atomic rejection and offline decision inspection. The
separate [`recorded-calls-intent` entry](../spec/recorded_calls_intent_histories.qnt)
checks definition ancestry and malformed stored decisions, and distinguishes
fresh routes that omit selection fields from explicit reuse that publishes the
selected attempt's exact result.

The [supersession history](../README.md#record-advisory-implementation-supersession)
checks that declaring and promoting are separate, that the predecessor can
still reuse its exact selection, and that a supplied knowledge version does
not change the historical decision. The separate
[`recorded-calls-supersession` entry](../spec/recorded_calls_supersession_histories.qnt)
checks exact pins, rollback on occupied output, and historical and supplied
views after transferring decisions and sibling knowledge to a replica without
origin refs. The [`recorded-calls-supersession-invalid` entry](../spec/recorded_calls_supersession_invalid_histories.qnt)
checks malformed stored declarations both directly and as knowledge, and
rejects invalid knowledge operands without writes. The Python boundary suite
retains the short raw knowledge-ID check.

The [multi-input history](../README.md#keep-reusable-results-for-multiple-scale-requests)
checks that exact request keys coexist and one-key adoption preserves the other
entry and the old branch. It covers routing, rollback, and pinned inspection
after collection and after transfer to a replica without input refs. The
[`recorded-calls-table-capacity` entry](../spec/recorded_calls_table_capacity_histories.qnt)
checks a full table, a one-row adoption, and rejection of result-only and
cross-version selections. It builds oversized and mismatched table deltas with
native writes, then checks reader rejection and explicit fresh bypass. The
[`recorded-calls-table-scope` entry](../spec/recorded_calls_table_scope_histories.qnt)
distinguishes intent ancestry from equal fields, tests when a table is
consulted, and checks a forged decision whose historical table lacks the key.

The [intent-scoped history](../README.md#share-selected-scale-results-across-implementations-of-one-intent)
checks requested and producing identities independently, exact producer and
signed-factor matching, cross-version adoption, and one-key removal. Replay
checks historical inspection on a replica without the original refs. The
[`recorded-calls-intent-table-edit` entry](../spec/recorded_calls_intent_table_edit_histories.qnt)
checks that removal frees capacity without changing the previous table, that
adoption must change the attempt and insertion rejects result-only selections,
and that later removal cannot hide a malformed ancestor. The
[`recorded-calls-intent-table-route` entry](../spec/recorded_calls_intent_table_route_histories.qnt)
reads the exact decision and result parents, rejects swapped plan and table
parents, and checks rollback on occupied decision and table-edit outputs.

The [recorded argument maps example](../docs/recorded-argument-maps.md) uses a
[separate Quint history](../spec/argument_maps_histories.qnt). The same typed map from
literal `42` and returned `42` reuses the original `double@1` result for a new
`double@2` request. Changed keys, types, values, and stale pins are tested
separately. The runner collects CLI reports and an independent LMDB inventory;
Quint checks request, result, attempt, and getter counts, exact ref effects,
and both constructions on a replica containing only the transferred hit ref.
A late decision-ref collision must report the exact `ref already exists`
diagnostic without changing the full native inventory. The fresh request leaves no pending
ref; the selected hit leaves `main` absent. Retrying each with the same
invocation ID and a free decision ref publishes the pending request or the reused result.
The same history then adopts a `double@2` attempt for the `42` map. Its getter
reads the returned `42`, not the literal read by `double@1`. Quint checks both
rows before and after adoption. An attempt to re-adopt the current selection
must fail without changing the native inventory. Removing `42` leaves a pending miss on that key; `43`
still routes to its original producer. After both edits and `main` updates,
inspecting the old hit must reproduce its complete pre-edit report.

Pending requests then exercise `work` failures. `double@1` rejects a missing
or STRING `x`, or a result outside the signed I64 range. `add@1` reads a valid
`a` before encountering a missing or STRING `b`. Quint checks each diagnostic
and the unchanged full native inventory: the pending request, its decision, and
`main` retain their targets, with no partial attempt, result, or getter record.

Three `add@1` requests separate key spelling from insertion order. `a=13, é=29`
produces the same MAP ID with composed or decomposed `é`, in either tested order.
Changing only the spelling preserves the construction ID; reversing the inserts
changes it. The history spells UTF-8 key bytes in hex, and the runner decodes them
only for the CLI arguments. Supplying both spellings together, with equal or
conflicting values, must report `request: duplicate canonical argument key` and
leave the full native inventory unchanged. The conflicting request starts with a
new singleton map so a partially committed first insert would be visible.

A returned argument pins an attempt, not its value or result commit. Two `add@1`
requests (`13 + 29` and `12 + 30`) return `42`; executing the first request twice
also yields two attempts with the same result commit. Neither alternative attempt
can pin the original ref. Both stale pins must report the exact mismatch and roll
back the preceding literal insert without changing the full native inventory.
Changing only the pin to the original attempt lets the request succeed. Quint checks
that the inspected `x` argument and the subsequent `double@1` getter name that attempt.

At the request-size boundary, a fresh `add@1` decision retains all sixteen named
literal arguments and points to the published pending request. Adding a new
seventeenth argument must report `request: expected up to sixteen named arguments`
without a receipt, new refs, or any change to the full native inventory. The extra
argument is first in the CLI list so even a partial insert would be visible.

The live-table boundary uses seventeen distinct MAP keys backed by returned
attempts. Quint checks all sixteen key-to-attempt pairs in the full table.
Inserting the seventeenth key must report
`update-table: insert requires an absent key and room in the table` without a
receipt, new refs, or any change to the full native inventory. After removing
one row, the same insert and output ref succeed against the reduced version.
Quint checks the exact mappings in both new versions and confirms the earlier
full version remains unchanged.

The [budget replay](../spec/argument_map_budget_histories.qnt) uses the same CLI
runner in a separate suite. It reaches 63 distinct attempts through four
disjoint groups of pinned returns. An `add@1` request pins all four group attempts and uses the
first one twice, so work adds exactly one more reached attempt. Quint checks
the pending source pins and the resulting getter links. A new request cannot
use that 64-attempt result as a source. Replacing the repeated pin with a
sibling that shares its request and result also reaches 64 distinct attempts
and leaves no slot for new work. Both requests must report
`request: too many reached argument-map attempts for a new invocation`, with
no receipt, new refs, or changes to the full native inventory. Each starts with
an unused new literal so a partial insert would be visible.

The [poisoned-table replay](../spec/argument_map_poison_histories.qnt) first confirms
that `42` is a hit against a clean table. A test-only native fixture then
inserts the distinct `43` MAP key with the attempt for `42`, and records a
later removal of the `43` key. Quint checks the recorded edits and their
parents. Lookup of `42` against either version must report
`request: selected attempt does not match the table intent and argument MAP`,
with no receipt or change to the full logical LMDB inventory. `fresh` ignores
both an exact and a stale pin to the poisoned history: each decision publishes
a pending request without a table parent or a change to `main`.

The [request integrity replay](../spec/argument_map_request_integrity_histories.qnt)
inspects two valid requests for `x=42` and `x=43`. A test-only native fixture
copies the first request, replacing only its root with the second request's
well-formed MAP. Quint checks both MAPs and the preserved construction,
bindings, and parents. CLI inspection must report
`inspect: request argument MAP differs from its construction`, with no
standard output and no changes to the full logical LMDB inventory. The
original request still returns the same inspection report.

The [returned-source replay](../spec/argument_map_returned_source_histories.qnt)
records two `add@1` attempts with distinct result DAGs that both return I64
`42`. A test-only native fixture copies a request pinned to the first attempt,
replacing only the construction's source link with the second result DAG.
Quint checks that the stored attempt parent, origin and MAP stay the same. CLI
inspection must report `inspect: returned source does not match the selected attempt result`,
with no standard output and no changes to the full logical LMDB inventory.
The original request still returns the same inspection report.

The [trace replay](../spec/argument_map_trace_histories.qnt) follows a linear 64-deep
returned-source chain, reading the ordered native parents at every link before
inspecting the tip. It also copies a getter trace to a request with the same
MAP but a different construction, then requires `inspect` to reject the
stored mismatch without changing the native inventory.

The [versioned built-ins replay](../spec/builtins_histories.qnt) runs the
[installed-module workflow](../docs/internal-builtins.md): a pinned v1 request
still works after promotion, v1 and v2 return the same value from the same
argument node with different operation IDs, equal MAPs reuse only the original
ordinary result, and a changed MAP runs a new attempt. Quint checks native
commit counts, full-inventory rollback on late ref collisions, and distinct
requested and producing edges. A read-only CLI verifies the transferred hit
closure and rejects two equal-value trace grafts.

The separate [built-in primitives replay](../spec/builtin_primitive_histories.qnt)
requests Recorder, NodeOperations and Inspector calls on the public Python
binding. It checks version-specific handler entry, exact stored and reported
edges, and independent profile forgeries written by single-call native steps.
Other histories check typed argument rejection, canonical keys and NaN bytes,
transaction rollback, and distinct profile IDs versus repeated call positions.
The separate [live scope replay](../spec/live_scope_histories.qnt) uses the same
runner. It checks built-in handle opacity, value access after exit, rejection
of foreign and fabricated sources, and rollback after recorder reentry.

The [finite design model](../spec/recorded_builtins_design.qnt) checks routing and exact
source/trace association separately from native encoding and arithmetic:

```sh
mkdir -p build/recorded-builtins-tlc
(cd build/recorded-builtins-tlc && quint verify ../../spec/recorded_builtins_design.qnt \
  --backend=tlc --search-observations)
```

Use Java and Quint 0.34.0 or newer for this standalone design check. Confirm
that all observations were reached; a checker exit alone is not coverage.

The [composed node calls replay](../spec/composition_histories.qnt) validates a
[recorded add-to-double workflow](../docs/composed-node-calls.md) with eight
requests and six published attempts. It checks that repeated and swapped adds
converge on the same downstream MAP value, that reused work retains its original
producer and trace, and that changed inputs cause fresh work. Work with an occupied attempt ref
reports the exact collision and leaves the full native inventory unchanged,
both before `main` exists and after it points to a previous result. Each retry
uses the same request and attempt ID at a free ref, publishes the result and
both getter calls, and creates or updates `main`. The replay also checks
read-only inspection of a transferred hit and rejects inconsistent producer
pins and input source edges. On the original composition, `request-double`
rejects reuse with the invocation ID that would recreate the producing request.
Separately, `inspect` rejects a copy of a valid transferred hit whose first
parent was replaced with the selected attempt's producing request. Both commands
must report the identity error and leave the full native inventory unchanged.
A separate history checks I64 overflow in add
(`MAX_I64 + 1`) and double (`MAX_I64 * 2`). Each work command must fail with
`work: int too big to convert` and leave the full native inventory unchanged.
The rejected add leaves `main` absent. The rejected double leaves `main` at the
successful `MAX_I64 + 0` add result and leaves the double decision pending.
A separate history replaces the first getter's literal key with a named
source of the same STRING value. Quint checks the stored source and return
value, requires `compose` to reject the wrong path without changing the native
inventory, and retries with the genuine attempt at the same output ref.

The [finite composition model](../spec/recorded_composition_design.qnt) covers producer
pins, atomic decisions, rollback, and requested versus producing history. It
models IDs and fixture values, not the native encoder or Python arithmetic.
Run it with Java and Quint 0.34.0 or newer; confirm all 18 observations are reached:

```sh
mkdir -p build/recorded-composition-tlc
(cd build/recorded-composition-tlc && quint verify ../../spec/recorded_composition_design.qnt \
  --backend=tlc --search-observations)
```

The [closure-bound dependency replay](../spec/closure_histories.qnt) checks eight
requests and four successful fresh attempts in the [scaled-sum example](../docs/closure-bound-dependencies.md).
It distinguishes captured source and getter version from the full-MAP reuse
key, validates a selected attempt even on a miss, and inspects transferred
history while rejecting capture and original-history grafts. Replay rejects a
reuse request with the producer's invocation ID, work with an occupied attempt
ref, and separate I64 subtotal and product overflows. Each rejection leaves
native storage unchanged. After the collision, replay retries with the same
attempt ID at a free ref and checks the result and getter trace. For overflow,
replay checks the exact stored operands and the distinct CLI diagnostics.
A separate history checks two stored records: invocation arguments that
try to override the captured scale, and a producing trace that uses equivalent
but unpinned getters. The trace mismatch must reject even on a capture-key
miss; the genuine selection gives a pending request at the same output refs.
The no-bind history observes the binder and logical callable enter during
work, then inspects the same attempt. Inspection returns the stored 84
without entering either one or changing the native inventory.
Direct Python steps reject bool, float, and out-of-range I64 values in captured
scale and invocation arguments before path conversion, with inventory unchanged.

The [finite closure design model](../spec/recorded_closures_design.qnt) checks three
captures, two equal-sum MAPs, one historical attempt, and at most one new
request and execution per path. It treats arithmetic values and IDs as
fixtures and does not model the native encoder or process lifecycle. Run it
with Java and Quint 0.34.0 or newer; confirm all 22 observations are reached:

```sh
mkdir -p build/recorded-closures-tlc
(cd build/recorded-closures-tlc && quint verify ../../spec/recorded_closures_design.qnt \
  --backend=tlc --search-observations)
```

The [captured ordinary call replay](../spec/ordinary_histories.qnt) exercises the real
[synchronous example](../docs/captured-ordinary-calls.md): captured targets
survive changing defaults; an outer hit skips both children; an inner hit
keeps the new request's add source and the old producer's original add source.
It also checks retained prefixes after failure and read-only transferred
inspection. A separate pinning history moves the double selection with a native
write transaction after add commits and before double starts. Quint checks that
the live call still uses the original producing attempt. The execution history
records in-process adapter entries and object identities. Quint checks one
outer call, add on the original arguments node, and double on the exact MAP
made from add's returned node. An outer hit executes no adapters. On an inner
hit, add runs once and the outer callable invokes double's slot with the new
MAP, but the double adapter does not run. Inspection of either hit executes no
adapters and leaves storage unchanged. If the required double selection is
pinned to an absent ref, the call stops at the double slot without running the
double adapter, retains add's result, and leaves `main` unchanged. An
overflowing add never reaches double, keeps only the start phase, and leaves
`main` on the earlier successful call. Replay checks these live observations
alongside native records and inspection. A separate history rejects an outer
reuse request that repeats the producer's invocation UUID: storage stays
unchanged, the output ref stays absent, and `main` stays on a later call.
Retrying at the same output ref with a different UUID succeeds, moves `main`
back to the selected producer, and reports distinct requested and producing
provenance. The ref-alias history rejects an output that shares the capture
ref, `main`, or an absent double-selection ref. Each rejection leaves native
storage unchanged. Retrying at the same output with a distinct absent selection
records fresh add and double attempts and publishes a new result. The
callback history passes a distinct equal-valued node to the guest callback,
checks that the caught error poisons the live session, and calls escaped
callbacks after exit from both poisoned and previously healthy sessions.
The rollback history observes two failed writes after real ref updates in
the writer: the double-phase output update and the final `main` update.
Each failure restores the full inventory at the last committed phase.
Direct Python invocation rejects bool, float, and both out-of-range I64 values
before path conversion, with inventory unchanged.

The [finite ordinary call model](../spec/recorded_ordinary_design.qnt) bounds each
path to one new outer request, two call slots, two capture versions, four MAP
values, and one historical success. It checks pinning, ordered publication,
rollback to the last committed phase, and requested versus producing history.
It uses symbolic IDs and an overflow sentinel; it does not model encoding,
Python handles, or processes. Run with Java and Quint 0.34.0 or newer and
confirm all 15 observations are reached:

```sh
mkdir -p build/recorded-ordinary-tlc
(cd build/recorded-ordinary-tlc && quint verify ../../spec/recorded_ordinary_design.qnt \
  --backend=tlc --search-observations)
```

The [implementation-bound replay](../spec/implementation_bound_histories.qnt) opts in
through the same CLI. Quint checks exact A and B closure links and getter
versions, B reusing A despite new input sources, B running fresh, B requesting
double but reusing A's double, and A still running after promotion. It verifies
actual entries into the common facade and adapters, exact pin and MAP-miss
rejections, rejection of a grafted equal-value source, and identical read-only
inspection of the transferred hit without its source repository.
The [live scope replay](../spec/live_scope_histories.qnt) checks the same facade
through public Scope and Recorder calls. Quint compares object identities and
adapter entries, checks poisoned and ended scopes, and matches the recorded
call to the exact prepared argument DAG and pinned getter binding.

The [finite routing model](../spec/recorded_implementation_bound_design.qnt) covers two
implementation versions, three MAP values, two source ledgers, one retained A
success, and one new call with two leaf positions. It assumes atomic batches
and validated native histories, and does not model native encoding or resource
limits. Run with Java and Quint 0.34.0 or newer and confirm all nine observations
are reached:

```sh
mkdir -p build/implementation-bound-tlc
(cd build/implementation-bound-tlc && quint verify ../../spec/recorded_implementation_bound_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the split-call design with TLC

The [design model](../spec/committed_calls_design.qnt) has two same-valued producer
commits with distinct DAGs, two movable producer pins, one disjoint create-only
result ref, and two classes of factor (valid or overflowing). It models each
workflow write as one transaction and allows other writers to change pins only
between transactions. It checks safety, not liveness, and abstracts away
native writes, malformed records, garbage collection, and ref-name aliases.
The replay and focused tests check those parts of actual behavior relevant to
this example, including the case where a result ref aliases a producer pin.

Run this design check separately from CI, with Java and a Quint CLI supporting
TLC observation search (for example, Quint 0.34.0):

```sh
mkdir -p build/committed-calls-tlc
(cd build/committed-calls-tlc && quint verify ../../spec/committed_calls_design.qnt \
  --backend=tlc --invariants pinsRetainProducers retainedAndConsistent scaleRefAndObjects \
  --search-observations)
```

Both producer selections, stale and missing pin rejection, overflow, duplicate
publication, and readback after pin release must be reachable. TLC checks this
finite design; [runtime replay](../docs/validation-policy.md#design-with-tlc-validate-implementation-with-replay)
checks the implementation on selected histories.

#### Check the one-way handoff design with TLC

The [handoff model](../spec/recorded_handoff_design.qnt) has one planned sum and one
same-valued decoy with distinct IDs, a fixed factor, distinct worker refs, and
abstract immutable closures. Source pin movement or collection can interleave
between pin selection and export; worker writes each use one transaction.
The model checks safety, not liveness. It abstracts away wire parsing,
filesystem errors and native corruption.

```sh
mkdir -p build/recorded-handoff-tlc
(cd build/recorded-handoff-tlc && quint verify ../../spec/recorded_handoff_design.qnt \
  --backend=tlc --invariants exactExport atomicStage exactScale guardedRelease retainedAndInspectable \
  --search-observations)
```

The observations include a decoy staging successfully but failing selection,
release rejecting a moved pin or mismatched result, and readback after the
producer pin is released and collection removes the decoy. The design check
runs separately from CI.

#### Check the return and publication design with TLC

The [return model](../spec/recorded_return_design.qnt) starts with immutable worker
fixtures: two scales of the selected producer with different factors, and three
results with incorrect parent, input DAG, or application shape. Each publication
chooses a request factor independently of the selected result. Worker pin changes
and collection can interleave between selection and export. Source writes are
serialized. The model checks main's conditional create or update and the expected
staging deletion as a single transaction, including modeled aborts after each
tentative write. It checks safety, not liveness, and abstracts away malformed
bundle bytes, filesystem errors, and native corruption.

```sh
mkdir -p build/recorded-return-tlc
(cd build/recorded-return-tlc && quint verify ../../spec/recorded_return_design.qnt \
  --backend=tlc --invariants exactExport stageOnly atomicPublish retainedAndReadable \
  --search-observations)
```

Observations include export despite pin movement, rejection after intervening
collection, isolated wrong-factor rejection with absent and existing `main`,
rollback after either tentative write, and readback through `main` alone after
collection. Run this design check separately from CI.

#### Check the durable-request design with TLC

The [request model](../spec/recorded_request_design.qnt) follows one selected plan from
creation through dispatch, worker execution, staging, and publication. It
covers absent or unrelated existing `main`, two same-valued sums, two factors,
and well-formed but mismatched results. Immutable closures abstract away the
record and bundle bytes. Each repository write is one transaction; concurrent
writers can move refs between commands. The model checks safety, not liveness,
and does not model storage corruption or recreating a consumed plan.

```sh
mkdir -p build/recorded-request-tlc
(cd build/recorded-request-tlc && quint verify ../../spec/recorded_request_design.qnt \
  --backend=tlc --search-observations)
```

Observations include restart after staging, equal-output substitution, a forged
factor under the correct request, rollback after each tentative ref write, and
readback after collection. Run this design check separately from CI.

#### Check the publication retry design with TLC

The [retry model](../spec/recorded_publication_retry_design.qnt) starts after staging.
It has one retained receipt key, two pairs of pin names, two exact plans with
different `main` expectations, and both matching and mismatching results.
Another writer may move `main` and recreate pins at the same or different IDs.
The model uses abstract immutable closures and treats first publication as one
transaction, independent of whether the caller observes the acknowledgment.
It checks safety only and does not model rewriting a retained receipt or
corrupting storage.

```sh
mkdir -p build/recorded-publication-retry-tlc
(cd build/recorded-publication-retry-tlc && quint verify ../../spec/recorded_publication_retry_design.qnt \
  --backend=tlc --search-observations)
```

Observations include a retry despite a moved `main` and collected objects, a
no-op retry with every original guard satisfied again, conflicts under the
same key, rejection when only `main` matches, and rollback without a receipt.
Run this design check separately from CI.

#### Check the request abandonment design with TLC

The [abandonment model](../spec/recorded_request_abandon_design.qnt) has one original
plan capturing an existing tip, an exact result that may arrive late, one
optional publication receipt, and a reused pin with a different target ID.
Other writers can move `main` between transactions. It checks safety, not
liveness, and abstracts away immutable closures, storage errors, byte-level
validation, and recreating the same name at the same ID.

```sh
mkdir -p build/recorded-request-abandon-tlc
(cd build/recorded-request-abandon-tlc && quint verify ../../spec/recorded_request_abandon_design.qnt \
  --backend=tlc --invariants exactAbandonment onlyPlanRemoved noWritesOnRejectionOrRetry \
  exclusiveConsumption publicationUnaffected --search-observations)
```

Observations include both transaction orders, a late stage, a moved tip, a
matching non-plan ref, `main` pointing to a valid plan, and stale rejection
against a reused pin. Run this design check separately from CI.

#### Check the explicit reuse design with TLC

The [reuse model](../spec/recorded_result_reuse_design.qnt) has two valid plans for one
portable request capturing different tips, two eligible result IDs, malformed
selections, and a vacant or occupied destination. It models ref changes only
between transactions and checks that reuse writes only the new destination,
while publication still checks the plan and captured tip. A receipt is passive
state. The model checks safety, not liveness, and abstracts away record bytes,
ref spellings, native failures, and receipt retry.

```sh
mkdir -p build/recorded-result-reuse-tlc
(cd build/recorded-result-reuse-tlc && quint verify ../../spec/recorded_result_reuse_design.qnt \
  --backend=tlc --search-observations)
```

Observations include a moved `main`, rejection after abandonment, publication
after removal of the original result pin, and separately malformed or stale
selections. Run this design check separately from CI.

#### Check the recorded reuse publication design with TLC

The [reuse publication model](../spec/recorded_reuse_publication_design.qnt) has one
slot for each ref role, three valid plans for the same request with distinct
`main` expectations, two eligible results, and separate malformed or mismatched
selections. Other writers may move or restore pins between transactions. The
model checks safety: atomic publication or rollback, competition for the plan
with abandonment and ordinary staged publication, and retention through both
ordered record parents. It abstracts record encoding and native errors, models
collection as a final readback, and does not model manually replacing the reuse
ref or retrying a publication receipt.

```sh
mkdir -p build/recorded-reuse-publication-tlc
(cd build/recorded-reuse-publication-tlc && quint verify ../../spec/recorded_reuse_publication_design.qnt \
  --backend=tlc --search-observations)
```

Observations include reuse without a change to the `main` target, rollback after
each tentative write, rejection under an occupied ref at the exact record ID,
and readback with the reuse ref as the sole root. Run this separately from CI.

#### Check the version selection design with TLC

The [version selection model](../spec/recorded_version_selection_design.qnt) bounds
planning and work to two supported versions and one unsupported version, with
one ref per role. It checks that dispatch uses the saved version and that each
publication or reuse path requires both the exact request ID and its recorded
implementation. The model also covers stale selections, abandonment, and retry
of a retained receipt. It abstracts bundles, GC, native faults, and ref aliases,
and checks safety, not liveness.

Run separately from CI with Java and Quint 0.34.0 or a compatible release:

```sh
mkdir -p build/recorded-version-selection-tlc
(cd build/recorded-version-selection-tlc && quint verify ../../spec/recorded_version_selection_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the durable result selection design with TLC

The [durable selection model](../spec/recorded_durable_selection_design.qnt) has one
name per ref role, two supported versions, and valid and malformed selection
records. Other writers can move refs between transactions. The model checks
exact pin and request matching, separation of selection from publication,
and atomic publication or rejection. It fixes the historical result-ref name
and abstracts record encoding, transfer, GC, and native failures. It checks
safety, not liveness. The command first checks the invariants exhaustively,
then searches for witnesses to the declared observations.

```sh
mkdir -p build/recorded-durable-selection-tlc
(cd build/recorded-durable-selection-tlc && quint verify ../../spec/recorded_durable_selection_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the execution attempt design with TLC

The [attempt model](../spec/recorded_attempt_design.qnt) uses two supported versions,
two canonical UUID symbols, two worker outputs, and one origin ref per role
plus a second staged attempt. It checks that distinct occurrences can keep the
same result ID, that exact pins and nested request/implementation checks govern
selection and publication, and that occupied outputs or stale guards preserve
committed state. The model searches for publication after collection of the
unselected attempt as well as readback with only the choice or reuse ref. It
abstracts packed records and bundles, UUID syntax, arithmetic, and native
failures. This is a safety check, not liveness or proof of execution.

```sh
mkdir -p build/recorded-attempt-tlc
(cd build/recorded-attempt-tlc && quint verify ../../spec/recorded_attempt_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the versioned attempt selection design with TLC

The [adoption model](../spec/recorded_adoption_design.qnt) bounds the workflow to three
eligible attempts with the same result, a single selection history with two
output refs, and one exact-request plan at a time. It checks adoption and
publication guards, immutable forks, retention through collection, and no
implicit adoption on fresh work. It abstracts ref-name syntax, packed data,
transfer and native faults. This checks safety, not liveness.

With Java and Quint 0.34.0 (the 0.33.1 replay shell lacks observation search):

```sh
mkdir -p build/recorded-adoption-tlc
(cd build/recorded-adoption-tlc && quint verify ../../spec/recorded_adoption_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the intent policy decision design with TLC

The [policy model](../spec/recorded_policy_design.qnt) explores one portable request,
two eligible selection versions sharing an attempt, several unusable slot
states, and at most two decisions. It checks the route table, exact version
matching, rollback, and immutable decision history across policy changes. It
abstracts native framing, UUID generation, dispatch, and collection.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-policy-tlc
(cd build/recorded-policy-tlc && quint verify ../../spec/recorded_policy_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the implementation default design with TLC

The [implementation default model](../spec/recorded_implementation_default_design.qnt)
uses two implementations for a fixed producer and factor, two selection
slots, three valid definitions, and at most two sequential decisions. It
checks that a new definition leaves the old one usable, that implementation
choice precedes the reuse decision, and that rejection preserves repository
state. Ref names, native framing, ID generation, and worker execution are
outside this safety model.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-implementation-tlc
(cd build/recorded-implementation-tlc && quint verify ../../spec/recorded_implementation_default_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the advisory supersession design with TLC

The [supersession model](../spec/recorded_supersession_design.qnt) checks the separation
between declaring supersession, promoting a default, and deciding reuse. It
also checks that a separately supplied knowledge snapshot does not change what
was available at the request's pinned intent version. See the
[CLI example](../README.md#record-advisory-implementation-supersession) for
the on-disk convention. The model abstracts native framing, hashing, evidence
contents, and worker execution.

With Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-supersession-tlc
(cd build/recorded-supersession-tlc && quint verify ../../spec/recorded_supersession_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the multi-input reuse design with TLC

The [multi-input model](../spec/recorded_multi_input_design.qnt) uses two versions,
separate intent lineages, exact request and attempt IDs, and a two-key cap to
check insertion, one-key adoption, atomic routing, rollback and pinned
inspection. It abstracts record framing, transfer, collection and worker
execution. Use Java and Quint 0.34.0:

```sh
mkdir -p build/recorded-multi-input-tlc
(cd build/recorded-multi-input-tlc && quint verify ../../spec/recorded_multi_input_design.qnt \
  --backend=tlc --search-observations)
```

The [intent-scoped model](../spec/recorded_intent_reuse_design.qnt) uses two
implementations, three exact input keys, a two-key cap, and a history of up to
four deltas. It checks cross-version provenance, one-key updates and rollback,
pinned routing, and historical inspection independent of ref movement. Native
framing, transfer, collection, and worker execution are not modeled. Use Java
and Quint 0.34.0:

```sh
mkdir -p build/recorded-intent-reuse-tlc
(cd build/recorded-intent-reuse-tlc && quint verify ../../spec/recorded_intent_reuse_design.qnt \
  --backend=tlc --search-observations)
```

#### Check the argument-map design with TLC

The [argument-map model](../spec/recorded_argument_maps_design.qnt) uses five
constructions, two active rows at most, and a one-edit, one-request, optional
inspection sequence. It checks that equal typed maps can share a result
without replacing provenance, that changed values/types/keys miss, and that
stale pins, poisoned rows, forged decisions, and late faults do not publish.
It abstracts native framing, execution, and transfer; it does not prove
liveness. Use Java and Quint 0.34.0 and check that all ten observations are found:

```sh
mkdir -p build/argument-map-tlc
(cd build/argument-map-tlc && quint verify ../../spec/recorded_argument_maps_design.qnt \
  --backend=tlc --search-observations)
```

# DML

DML currently provides a C library for content-addressed data and history in a local
transactional repository, with [binary commit transfer](docs/spec/transfer.md)
and an optional [Python core binding](docs/spec/python.md) with a
[unified `dml` CLI](docs/spec/cli.md). The native
[saved-operation v1 codec](docs/spec/operation.md) supplies one typed identity
family for saved push/fetch state and CAS receipt intents.
See the [as-built specification](docs/spec/README.md)
for the implemented contracts and [architecture](docs/architecture.md) for the module
boundaries.

The earlier Python package, CLI, test suites, and spike evidence are preserved at
[`feasibility-complete`](https://github.com/micha/dml/tree/feasibility-complete).
That package and its application layers are not maintained or run on this branch.

## Build and validation

Use a C11 compiler, Meson 1.4 or newer, and Ninja. Installed-C validation also
requires `pkg-config`. Meson uses the pinned dependency wraps from `subprojects/`. When updating an existing checkout that already has
an unpacked LMDB subproject, preserve any local vendor edits, then refresh its
maintained overlay before reconfiguring:

```sh
meson subprojects packagefiles --apply lmdb
```

Fresh dependency extraction applies the overlay automatically. The overlay
includes the pinned-engine transactional spill adapter; a stale unpacked overlay
can otherwise miss its symbol. The command replaces overlay files, so do not
use it to discard unpreserved local changes. Run the
[build check](docs/validation-policy.md) with:

```sh
scripts/check.sh
```

This configures and compiles a debug build in `build/core-check/` without running
tests. The CI matrix uses `--quint` to build and run the checks below, alongside
a separate [installed-wheel Packaging job](tests/README.md#installed-wheel-packaging)
on each of the same three active runners (Linux x86-64, Linux ARM64 and macOS).

### Quint behavior checks

The opt-in Nix shell supplies Python, Node.js and completion-capable Bash, and pins
[Quint](https://quint.sh/) 0.33.1 for the TypeScript backend:

```sh
nix develop .#quint -c ./scripts/check.sh --quint
```

Without Nix, use CPython 3.10+ with its development headers, Bash 4.3+ with
programmable completion enabled, and install Quint locally with Node.js 18+ and npm:

```sh
npm install --prefix build/quint-tool --no-save --ignore-scripts @informalsystems/quint@0.33.1
PATH="$PWD/build/quint-tool/node_modules/.bin:$PATH" scripts/check.sh --quint
```

On Windows, use the MSYS2 UCRT64 toolchain, including Python and Node. To bypass
npm launchers, point `DML_QUINT_SCRIPT` at the installed JavaScript entry point
(as CI does on every runner):

```sh
DML_QUINT_SCRIPT=build/quint-tool/node_modules/@informalsystems/quint/dist/src/cli.js \
  ./scripts/check.sh --quint
```

Pass `DML_QUINT_SCRIPT=` to switch an existing build back to `quint` on `PATH`.
Windows CI is currently disabled in the validation matrix. Its retained sharding
support uses `./scripts/check.sh --quint --slice 1/2` and `--slice 2/2`
(Meson 1.8+); when re-enabled, both are required and neither alone is a full gate. The
[inventory audit](tests/README.md#ci-orchestration-and-process-watchdog) verifies
selection and actual completion. Local final validation uses the unsliced command.

This builds the test executables in `build/core-check-quint/` and runs
`quint-refs`, `quint-transfer`, `quint-gc`, `quint-staged-import`,
`quint-maintenance-core`, `workflow-maintenance`, `quint-python-binding`, the
[filesystem, SSH and S3 transfer, provenance handoff, and recorded workflow integrations](tests/README.md#process-integration),
[independent interpreter conformance](tests/README.md#interpreter-conformance),
focused native integrity, boundary, and fault tests, and the automated
[installed-C consumer suite](tests/README.md#installed-c-consumers).
Quint modules live in [`spec/`](spec/). The [shared trace interpreter](tests/README.md)
replays one core function per native request. Ref and Python boundary replay use
public `daggerml.core`; the other core replay suites use a private test binding.
Quint checks observations against the contracts for
[Python handles and errors](docs/spec/python.md#handles-and-errors),
[refs](docs/spec/repository.md#refs), [transfer](docs/spec/transfer.md),
and [garbage collection](docs/spec/repository.md#explicit-garbage-collection).
Reopened read transactions and independent LMDB scans check snapshot publication,
rollback, datum readback from imported history, and recording, transferring back,
conditionally publishing a caller's result, and guarded staging-ref release.
The transfer history also checks exact unreachable IDs before staging an import and
retention after releasing `incoming`. The staging suite checks that a staged
result survives collection even when publication is stale, and that a rejected
import leaves no new objects or refs. The collection suite checks ref ordering,
rollback, and exact persisted removals. Native checks exercise damaged repositories,
allocation failures, and deletion failures. Active CI covers Linux (x86-64 and
ARM64) and macOS; Windows jobs are currently disabled. CI also builds/audits the
core and S3 adapter wheels and checks their isolated installed consumers in the
parallel Packaging matrix. Its real SDK S3 loopback runs on Unix only. Retained
portable Windows checks are not evidence of a Windows run while jobs are disabled. CI does not
measure coverage or establish real AWS/IAM/TLS coverage.

### Install the Python binding

With GIL-enabled CPython 3.10 or newer, Python development headers, and the native
build tools above, build and install a local wheel from the checkout. For example,
with an active virtual environment:

```sh
python -m pip install .
python -c 'from daggerml import core; print(core.TXN_READ)'
```

The wheel targets the CPython ABI and platform used to build it. It includes
[fixed current built-ins](docs/internal-builtins.md) and
[implementation-bound call scopes](docs/implementation-bound-calls.md), the
[unified `dml` CLI](docs/spec/cli.md) for filesystem, restricted SSH and
executable-adapter incremental sync. Daggerml has zero third-party runtime
dependencies; non-filesystem/non-SSH incremental backends are separately installed
`dml-remote-BACKEND` executables on trusted PATH. The wheel contains no C development
files or historical module/command aliases. Its
[host adapters](docs/spec/python.md#installed-host-surface) call the same-wheel
native services directly; protocol negotiation remains required for remote
endpoints. `dml serve` is the restricted server entry point, not a second client
grammar. `daggerml._incremental_sync` rejects direct execution. The standalone C build does not require Python headers; pass `-Dpython_bindings=true`
to also build and install the binding with Meson. See the
[Python contract](docs/spec/python.md) for supported operations and an example.

To reproduce CI's wheel verification, install pip, the build tools above and
[Quint 0.33.1](#quint-behavior-checks), then run:

```sh
python -B tests/check_packaging.py
```

It creates and removes two clean venvs outside the checkout and retains wheels,
logs and reports in a new `build/packaging-logs/` directory. See
[packaging checks and prerequisites](tests/README.md#installed-wheel-packaging),
including MSYS2's `--no-build-isolation` option.

### Unified repository CLI

The installed `dml` command (also `python -m daggerml`) provides local repository
administration, guarded refs, object/history inspection, named remotes and
incremental sync. Global flags precede the command; `-R` selects the exact path
without parent-directory discovery. Enable optional static Bash completion with:

```bash
source <(dml completion bash)
```

The generated script needs no `dml`, Python or external command on Tab. It offers
commands, options, fixed choices and local paths, not repository refs or remote
lookups. Path completion requires Bash 4.3+; older Bash, including macOS's system
Bash 3.2, omits paths.
Save the output and source it from `~/.bashrc` for subsequent sessions;
regenerate after upgrading. See the [completion contract](docs/spec/cli.md#static-shell-completion)
for scope and output behavior.

For example, with an existing recorded `./local` repository and an initialized peer:

```sh
dml init ./peer
dml -R ./local --json heads
dml -R ./local remote add origin --backend filesystem --repository ./peer
dml -R ./local --json inspect head main
# Supply the immutable ID actually inspected, plus an explicit receiver guard:
dml -R ./local push origin review --source-id "$source_id" --expected absent \
  --operation-id "$operation_id" --state ./push-state
dml lookup --state ./push-state
dml -R ./local --json receipt inspect "$operation_id" --remote origin
# Only after recovery/quiescence, use the exact token emitted by inspection:
dml -R ./local receipt prune "$operation_id" --remote origin --expected "$receipt_token"
```

Push retains state for explicit resume/lookup. Fetch updates only a local tracking
ref; inspection and guarded `apply` are separate. Remote removal/retargeting never
blindly prunes tracking refs. `receipt list/inspect/prune` provides explicit
historical acknowledgement administration, locally or on a named endpoint.
Pruning relinquishes acknowledgement, never cancels a push or permits operation-ID
reuse; CAS pruning reclaims metadata, not live heads or immutable data.
Remote heads have a separate explicit exact-ID deletion operation:

```sh
# Inspect the endpoint first; supply its exact lowercase commit ID:
dml -R ./local ref delete --remote origin review --expected "$remote_tip"
```

This deletes only the guarded remote head, never local heads/tracking, remote
objects/staging or historical receipts. It is not cancellation or remote GC.
After `outcome_unknown`, inspect explicitly; deletion never retries automatically.
See the [remote deletion contract](docs/spec/cli.md#guarded-remote-head-deletion).
CAS/S3 online repack is separate from collection and does not stop readers or
publishers:

```sh
dml -R ./local --json repack --remote origin
```

Repack coalesces live records and updates the pack catalog with one original-ETag
CAS, preserving refs and historical receipts. It never deletes old physical
packs, so readers using old metadata can finish; a concurrent writer may instead
cause a conflict, without an automatic retry. It makes no listing/deletion calls
and needs no delete permission.
CAS/S3 immutable collection is separate and never implicit:

```sh
dml -R ./local --json gc --remote origin --inspect
# Stop ALL endpoint users; use the exact safe inspection token:
dml -R ./local --json gc --remote origin --expected "$gc_token" --quiescent
```

Default inspection verifies bound indexes, head/tag root membership, exact pack
HEAD checksums/sizes, complete listing and metadata stability. Add `--deep` to
**both** inspection and collection for independent pack-body and complete
head/tag-closure validation; the token binds the depth. Every catalogued pack is
retained, even if some of its records are unreachable. Collection deletes only
recognized `packs/<sha256>` absent from the catalog, never `metadata.json`.
Repack reduces the catalog first; receipts retain no objects and pruning them is
not a prerequisite for pack collection. Foreign keys, missing metadata and
detected damage block collection. Quiescence means stopping **all** readers,
pushers and repackers throughout collection; it is an operator promise, not a
lock. Interrupted/unknown sweeps require reinspection, not blind retry. Routine
push/fetch/repack/metadata operations never list/delete and need no S3 delete
permission; use a dedicated prefix-scoped GC administrator. Native repository
maintenance uses its separate native GC interface. See the [CAS GC contract and JSON/exit schemas](docs/spec/cli.md#guarded-remote-cas-garbage-collection)
and [S3 permission boundary](docs/spec/remote-adapters.md#s3-deployment-and-limits).

`check` is read-only and returns failure for damage. Local accounting, logical
collection and physical compaction are separate explicit operations:

```sh
dml -R ./local --json stats   # Capacity/page/key counts, not an integrity verdict.
dml -R ./local gc             # Remove unreachable objects; does not shrink data.mdb.
dml -R ./local compact ./local-compact  # New or empty destination; source unchanged.
```

Compaction validates a separate storage snapshot, preserving metadata and any
intact unreachable objects that have not been collected. It never replaces an
open repository or copies external sync staging or `.dml-pack-cache` index tails. `stats` and `compact` open the
source read-only without resizing it, including on Windows; normal LMDB locking
still applies. External staging is a separate local-only maintenance choice:

```sh
dml -R ./local --json staging inspect
# Stop ALL sync users of this sidecar, then supply the exact inspected token:
dml -R ./local --json staging cleanup --expected "$staging_token" --quiescent
```

This never opens LMDB or cleans caller-owned `--state`. Unknown files/links block
cleanup. Interrupted deletion can be partial: inspect again, never retry blindly.
Paused filesystem/SSH pushes can retransmit, and local filesystem fetches can
reconstruct their exact retained native selection. A paused SSH fetch may reject
after server-side cleanup; start a fresh explicitly selected fetch instead. See
[external staging safety](docs/spec/incremental-sync.md#external-staging-administration)
and the [maintenance contract](docs/spec/repository.md#repository-statistics)
and [CLI contract](docs/spec/cli.md) for all commands,
JSON schemas, exit codes, runtime options, map capacity and safety guards.
`dml` is the sole public sync CLI; legacy transfer modules/formats are removed.
The [installed CLI loopbacks](tests/README.md#installed-named-remote-cli-loopbacks-opt-in)
exercise filesystem and separately installed S3-adapter workflows in Unix
packaging; real OpenSSH remains opt-in. They use split-venv setup and do not
establish real AWS/IAM/TLS coverage.

### Incremental repository sync

`dml` transfers only missing complete typed records across snapshots, including
native receiver reuse without a prior transfer cache. It still validates the
complete selected all-parent closure and publishes atomically under the original
guard; fetch updates only tracking refs. For the configured `origin` above:

```sh
dml -R ./local prepare origin review --source-id "$source_id" --expected absent \
  --operation-id "$operation_id" --state ./incremental-state
dml --piece-budget 10 push --state ./incremental-state
# Explicit original-operation recovery, not a new selection:
dml resume --state ./incremental-state
dml lookup --state ./incremental-state
dml -R ./receiver remote add origin --backend filesystem --repository ./peer
dml -R ./receiver fetch origin review --source-id "$source_id" --expected absent \
  --state ./incremental-fetch
```

Filesystem/SSH `prepare` is offline; executable adapters negotiate capabilities
only, without metadata or payload I/O. Keep state after `outcome_unknown`; use historical `lookup`,
not a changed guard or new operation ID. A missing receipt does not prove failure.
Use `--map-size BYTES` for sufficient local LMDB capacity; there is no automatic
growth. The [incremental contract](docs/spec/incremental-sync.md) owns state,
repository manifests, packed plans, resource qualifications and publication safety.

For SSH, configure a remote with `--backend ssh --host dml-peer` and install the
[restricted fixed-repository endpoint](docs/spec/incremental-sync.md#restricted-openssh-deployment-informative).
For S3, separately install `dml-remote-s3` on trusted PATH and configure a remote
with `--backend s3 --bucket BUCKET --prefix PREFIX --region REGION`. Use only an
authorized dedicated initially empty prefix in an existing general-purpose
bucket. Follow the [S3 IAM/deployment rules](docs/spec/remote-adapters.md#s3-deployment-and-limits).
Daggerml has no SDK dependency. Optional `--pack-cache PATH` overrides the native
CAS index-tail cache (default `<repo>/.dml-pack-cache`); every hit is verified and
never certifies a remote body. Metadata, remote packs, index-tail files and
private ephemeral LMDB scratch are not repository LMDB entities. Packed sync
transfers only missing records in immutable packs, with bounded native planning
rather than a per-record object-store inventory. `--piece-budget` counts missing
packs actually transferred for CAS, and missing pieces for repository endpoints. See [validation evidence](docs/incremental-sync-validation.md)
and [installed loopback checks](tests/README.md#installed-named-remote-cli-loopbacks-opt-in).

#### Inspect and apply a fetched tip

Inspection and guarded local apply are offline and separate from fetch:

```sh
dml -R ./receiver --json inspect tracking origin review
# Review the exact tracking ID and, for an existing head, its old ID first:
dml -R ./receiver apply origin review reviewed --inspected "$inspected" --expected absent
```

A racing fetch/head update invalidates either expectation; apply never chooses
a replacement or retries. See [guarded local apply](docs/spec/transfer.md#guarded-local-apply).

### Record two composed calls in Python

With the [public binding installed](#install-the-python-binding), run the
[recorded-calls example](examples/recorded_calls.py) from the checkout. Use a new
repository path with an existing parent directory:

```sh
python examples/recorded_calls.py record ./calls-repo 7 5 3
python examples/recorded_calls.py inspect ./calls-repo
```

`record` computes `sum(7, 5)` and then `scale(sum_result, 3)`. It prints the ID of
an initial commit published to `main` in the same write transaction as both calls.
The inputs and results must fit signed 64-bit integers. Arithmetic overflow aborts
the write and leaves the initialized repository without a published snapshot.

This is an application convention using ordinary DML objects, not a new core
record type. The commit's sole tree entry, `recorded-calls-v1`, selects the scale
DAG. Each call DAG's root is its result literal and its `implementation` binding
names the versioned operation. Sum binds `a` and `b`. Scale binds `factor` and an
`input` sub-DAG node that points to the exact sum DAG. Scale reads its first
argument through this edge, not by looking up the scalar value.

`inspect` opens a read transaction and prints JSON with the commit ID and both
calls in dependency order. It follows the stored edge and reports argument and
result values and node IDs without executing or verifying either operation. The
versioned names identify implementations by example convention, not by code
fingerprint or attestation. IDs identify immutable records, not distinct execution
attempts; recording identical calls can produce the same IDs. Inspection leaves
committed data unchanged; the repository still uses LMDB's normal locking.

#### Compose from an already committed call

Use separate invocations to record a sum and later scale its stored result:

```sh
producer=$(python examples/recorded_calls.py record-sum ./split-repo producer 7 5)
python examples/recorded_calls.py record-sum ./split-repo decoy 8 4
python examples/recorded_calls.py record-scale ./split-repo producer "$producer" result 3
python examples/recorded_calls.py inspect ./split-repo result
```

`record-sum REPO PIN A B` initializes the repository if needed and publishes a
parentless `recorded-sum-v1` commit under a new ref. `record-scale REPO PIN COMMIT
RESULT_REF FACTOR` requires an existing repository. In one write transaction it
checks that `PIN` still names the supplied commit ID and that the commit has the
expected sum layout. It multiplies the stored result without rerunning the sum.
The `recorded-scale-v1` commit has that exact producer commit as its sole parent,
and its `input` node points directly to the producer DAG. Both write commands
print the committed ID and refuse to replace an existing ref. A missing or stale
pin, invalid producer, overflow, or occupied result ref leaves committed data
unchanged. A failed first `record-sum` can still leave an initialized repository.

`inspect REPO [REF]` defaults to `main`. For a split scale commit it reports
`producer_commit` and checks that the stored input edge matches the parent
commit's DAG. The result remains readable after the producer pin moves or is
released: inspection follows committed links, not the original pin name. The
example uses only the explicitly selected stored input; it does not search for
reusable results.

#### Compose from a producer in another repository

Use fresh source and worker paths and a new bundle filename:

```sh
producer=$(python examples/recorded_calls.py record-sum ./origin producer 7 5)
python examples/recorded_calls.py export-sum ./origin producer "$producer" ./sum.dml
python examples/recorded_calls.py stage-input ./worker incoming ./sum.dml
result=$(python examples/recorded_calls.py record-scale ./worker incoming "$producer" result 3)
python examples/recorded_calls.py release-input ./worker incoming "$producer" result
python examples/recorded_calls.py collect ./worker
python examples/recorded_calls.py inspect ./worker result
```

Only the bundle and the originally selected commit ID need to cross between
repositories. `export-sum` checks the source pin and exports by immutable ID;
if collection removes the commit between the check and export, export fails
rather than substituting another commit. Use regular binary bundle files. Export
never overwrites a file, but a failed write can leave a partial file. Discard it
and retry to a fresh output path.

`stage-input` atomically imports a bundle and creates a new local ref. It prints
the bundle's actual root ID, not proof that it is the selected sum. Pass the
original ID, not the staging receipt, to `record-scale`. A valid wrong bundle
can be staged for inspection, but scale rejects it without writing a result,
even if the stored numbers agree. Staging a different bundle under an existing
ref is rejected; use a new staging name. Failed staging can leave a newly
initialized worker without refs.

`release-input` checks in one write transaction that `result` has the expected
producer commit as its sole parent and links to that parent's sum DAG. It deletes
`incoming` only if it still points to that producer. The result ref then retains
both calls through explicit `collect`, which prints the number of objects
removed. The final read reports `36` and the original producer ID, without
opening the source or executing either call. Export and the worker steps leave
the source unchanged.

#### Return and publish a recorded scale

Continue from the previous example with a new bundle filename:

```sh
python examples/recorded_calls.py export-scale ./worker result "$result" ./scale.dml
python examples/recorded_calls.py stage-input ./origin returned ./scale.dml
python examples/recorded_calls.py inspect ./origin returned
python examples/recorded_calls.py publish-scale ./origin returned "$result" "$producer" 3 -
python examples/recorded_calls.py collect ./origin
python examples/recorded_calls.py inspect ./origin
```

`export-scale` checks the selected worker result and exports its immutable
commit and full producer closure. The file rules are the same as for `export-sum`.
Use a separate staging ref, not `main`. Staging reports the actual bundle root;
keep the selected result and producer IDs independently of that receipt.

`publish-scale` checks that the result's sole parent is the expected producer
commit and that its input links to that parent's exact sum DAG. It also checks
the recorded factor against the signed 64-bit factor from the original request
(`3` above). Supply that expectation independently; do not copy the factor from
the returned result. The last argument is `-` to require an absent `main`, or the
expected current commit ID if `main` already exists.

This is a conditional ref update, not a merge. Updating `main` and deleting
`returned` at its expected result ID commit together. A factor mismatch or stale
ref expectation leaves both refs unchanged. The source's other refs and all
worker refs are untouched.

After collection, `main` retains both calls. Publication checks what the result
records; it does not rerun the calls, verify the arithmetic, or authenticate the
worker. There is no automatic reuse.

#### Save a scale request before sending it

Use a fresh source and worker for this variant. Instead of passing the factor
again at publication, save the request and the current `main` expectation on
the source before dispatch:

```sh
producer=$(python examples/recorded_calls.py record-sum ./origin producer 7 5)
plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" pending 3)
request=$(python examples/recorded_calls.py export-request ./origin pending "$plan" ./request.dml)
python examples/recorded_calls.py stage-input ./worker incoming ./request.dml
result=$(python examples/recorded_calls.py work-scale ./worker incoming "$request" result)
python examples/recorded_calls.py export-scale ./worker result "$result" ./scale.dml
python examples/recorded_calls.py stage-input ./origin returned ./scale.dml
python examples/recorded_calls.py publish-requested-scale ./origin pending "$plan" returned "$result"
python examples/recorded_calls.py collect ./origin
python examples/recorded_calls.py inspect ./origin
```

`request-scale` checks the exact producer selection, records the implementation
(`example.scale.direct@1` by default) and the typed factor in a portable request commit,
and creates a new source-local plan ref. The request has the producer as its sole parent. The
plan points to the request and, if `main` exists, to the exact `main` commit at
request creation; one parent means `main` was absent. `inspect ./origin pending` shows the saved
expectations. `export-request` follows only the portable request's closure, not
the plan or its `main` edge. Keep request bundles under staging refs, not
`main`; planning rejects `main` already pointing to that exact request. The
same no-overwrite file rules apply as for `export-sum`.

Use the request ID from `export-request`, not the worker's staging receipt.
`work-scale` checks the pinned request and uses its stored factor and producer
result. Its new result commit has the request as its parent and a direct
sub-DAG edge to the producer's sum. The worker keeps its refs in this variant.

After staging on the source, publication needs only the repository, the two
ref names, the saved plan ID and the selected result ID from the worker. Keep
these IDs independently of the staging receipt if you resume in a new shell.
Publication checks the exact request, recorded implementation, factor, and
producer edge without rerunning either call, verifying arithmetic, or
authenticating the worker. The
three ref names must be distinct. If the saved `main` expectation and both pin
targets still match, one transaction sets `main` to the exact worker result and
deletes `pending` and `returned`. A rejection leaves all three refs unchanged. The comparison uses current IDs; it
does not detect a ref that moved away and back. After collection, `main` keeps
the request and both calls. The consumed plan no longer retains the old tip.
These are content IDs, not attempt IDs, and the example does not search for or
automatically reuse results.

#### Retry bundle-file publication if its acknowledgment was lost

For a publication you may need to retry, choose a fresh source-local receipt ref
before the first attempt. Save the ref name with the exact plan and result IDs
and their pin names. Use the following command **instead of** the one-shot
bundle-file publication above:

```sh
python examples/recorded_calls.py publish-requested-scale ./origin pending "$plan" returned "$result" \
  --receipt-ref scale-ack-001
```

The first successful call creates the receipt in the same transaction that
updates `main` and consumes both pins. If the process exits before you see its
output, rerun the same command. It prints the same result ID without changing
committed state, even if `main` has moved, the old pin names have been reused, or
collection has removed the result. Success acknowledges the prior publication;
it does not mean the result is still current. If the first transaction did not
commit, there is no receipt, and all the original publication guards still apply.

`inspect ./origin scale-ack-001` reports the saved IDs and pin names. The four
ref names (`main`, plan, staging, and receipt) must be distinct. An occupied
receipt ref with different names, IDs, or an invalid receipt rejects without
changes. Keep the receipt ref intact and use a fresh name for each new attempt.
Receipts record IDs as literals, so they do not keep the plan, old `main`, or
superseded result alive. They are not part of the worker bundles and are not
proof against someone who can write arbitrary refs or objects in the source.
Omitting `--receipt-ref` keeps one-shot behavior; you cannot add a receipt to
recover a publication that already committed without one.

#### Select a current scale implementation

Choose the implementation explicitly when creating the plan:

```sh
plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" next-plan 3 \
  --implementation example.scale.decomposed@1)
python examples/recorded_calls.py inspect ./origin next-plan
```

Both implementations are current v1 identities. Direct scale multiplies the
captured sum's returned scalar; decomposed scale splits the signed factor with
`(half, remainder) = divmod(factor, 2)` and computes
`value * half + value * (half + remainder)` from that same stored scalar.
Both require a final signed-I64 result.
Their requests and results have different commit IDs even for identical
producer, factor and output. `work-scale` uses the exact saved identity.
Publication and exact-request reuse cannot substitute the other implementation's
result, even if the output node agrees. Unsupported selectors reject without
fallback. See [current scale implementations](docs/spec/recorded-scale-transfer.md#current-scale-implementations)
for the identities and retained role shapes; the identity is not a code
fingerprint or proof of execution.

#### Hand off a saved scale request by filesystem path

With the installed package and the examples from this checkout, use two new
repository paths. The requester saves a plan with an unrelated `main`;
initialize the worker separately. Push only the plan's portable request and
run `work-scale` explicitly:

```sh
python examples/recorded_calls.py record ./path-origin 20 22 1
python examples/recorded_calls.py record-sum ./path-worker worker-seed 1 2
producer=$(python examples/recorded_calls.py record-sum ./path-origin producer 7 5)
plan=$(python examples/recorded_calls.py request-scale ./path-origin producer "$producer" pending 3 \
  --implementation example.scale.decomposed@1)
request=$(python examples/recorded_calls.py push-scale-request-path ./path-origin pending "$plan" \
  ./path-worker scale-incoming absent)
dml -R ./path-worker ref get scale-incoming
result=$(python examples/recorded_calls.py work-scale ./path-worker scale-incoming "$request" scale-result)
python examples/recorded_calls.py fetch-scale-result-path ./path-worker scale-result ./path-origin \
  worker "$result" absent
```

The final `absent` guards the requester's local tracking ref `(worker,
scale-result)`, not a worker head. No SSH session, configured remote, or bundle
file is needed. Fetch rejects a different worker result ID before importing.

Inspection and publication now need only `./path-origin`. Move the worker out
of the way to demonstrate this (use a fresh destination path). Check the
inspection report for `example.scale.decomposed@1`, value `36`, and the exact producer
and request. Keep a local receipt and repeat the same publication to retry:

```sh
mv ./path-worker ./path-worker-offline
python examples/recorded_calls.py inspect-tracked-scale ./path-origin pending "$plan" worker scale-result "$result"
python examples/recorded_calls.py publish-tracked-scale ./path-origin pending "$plan" worker scale-result "$result" \
  --receipt-ref tracked-ack-001
python examples/recorded_calls.py publish-tracked-scale ./path-origin pending "$plan" worker scale-result "$result" \
  --receipt-ref tracked-ack-001
python examples/recorded_calls.py inspect ./path-origin
```

The retry returns the same result ID without writing again. See the
[tracked scale contract](docs/spec/recorded-scale-transfer.md) for the
shared guards and how this differs from SSH and explicit bundle files.

#### Hand off a saved scale request over SSH

Use the Python package built from this checkout and its
`examples/recorded_calls.py` on both machines. On the worker, initialize a fresh
repository from a local shell; use its absolute path when setting up the
[restricted endpoint](docs/spec/incremental-sync.md#restricted-openssh-deployment-informative),
which needs read and write access to the repository:

```sh
worker_repo="$HOME/dml-scale-worker"
python examples/recorded_calls.py record-sum "$worker_repo" worker-seed 1 2
```

On the requester, configure `dml-worker` as the trusted SSH host alias. Create
an unrelated local `main`, record the sum, and save a plan for decomposed scale:

```sh
python examples/recorded_calls.py record ./origin 20 22 1
producer=$(python examples/recorded_calls.py record-sum ./origin producer 7 5)
plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" pending 3 \
  --implementation example.scale.decomposed@1)
request=$(python examples/recorded_calls.py push-scale-request ./origin pending "$plan" \
  dml-worker scale-incoming absent)
printf '%s\n' "$request"
```

The push stages the portable request, not the source-local plan or its saved
`main` edge. Keep the request ID after a successful push. If the push reports
`outcome_unknown`, use `inspect ./origin pending` and check that `commit` matches
`$plan` before taking `request_commit` from that report. Compare that request ID
using `dml tip` against the configured worker remote before proceeding.
Do not infer success from an unknown outcome or retry with a new expectation.

In the worker's **local shell**, set `request` to the request ID from the
requester and run the computation explicitly:

```sh
result=$(python examples/recorded_calls.py work-scale "$worker_repo" scale-incoming "$request" scale-result)
printf '%s\n' "$result"
```

Back on the requester, set `result` to the worker's printed ID. Fetch that
exact result into the local tracking ref `(worker, scale-result)`; `absent`
is the expected initial tracking tip. After fetch, the worker can go offline:

```sh
python examples/recorded_calls.py fetch-scale-result dml-worker scale-result ./origin worker "$result" absent
python examples/recorded_calls.py inspect-tracked-scale ./origin pending "$plan" worker scale-result "$result"
```

Check that the report shows `example.scale.decomposed@1`, value `36`, and the exact
producer and request. Then publish and inspect the new `main`:

```sh
python examples/recorded_calls.py publish-tracked-scale ./origin pending "$plan" worker scale-result "$result"
python examples/recorded_calls.py inspect ./origin
```

Publication checks current `main` against the saved expectation and rechecks the
exact plan, tracked tip, and lineage. Publication consumes
`pending` and leaves tracking in place. A same-valued result for the other
request implementation cannot substitute. See the
[tracked scale contract](docs/spec/recorded-scale-transfer.md)
for guards and retention, and the [loopback smoke](tests/README.md#installed-named-remote-cli-loopbacks-opt-in)
for a private end-to-end test without deploying a service.

#### Retry tracked publication if its acknowledgment was lost

If you may need to retry, use this command **instead of** the one-shot tracked
publication above. Choose a fresh source-local receipt ref before the first
attempt and save the exact arguments, including the remote label and result
head name:

```sh
python examples/recorded_calls.py publish-tracked-scale ./origin pending "$plan" worker scale-result "$result" \
  --receipt-ref tracked-ack-001
python examples/recorded_calls.py inspect ./origin tracked-ack-001
```

If you miss the output, rerun the same `publish-tracked-scale` command with
that receipt ref. A retained matching receipt returns the original result ID
without writing, even if the plan pin has been reused and `main` and tracking
have moved. It does not tell you what `main` currently points to. If the first
attempt did not commit, the original guards still apply. This acknowledges
local publication only, not an SSH push with an unknown outcome. See the
[tracked receipt contract](docs/spec/recorded-scale-transfer.md#tracked-scale-publication-receipts).

#### Abandon a scale request without publishing

Instead of publishing a request, you can abandon it using its saved
source-local plan name and commit ID:

```sh
python examples/recorded_calls.py abandon-scale-request ./origin pending "$plan"
```

The command prints the plan ID after removing only that ref in one transaction.
It requires a valid plan at the exact selected ID and rejects a missing or
changed ref, and `main` itself. It works even if `main` has moved. It leaves
`main`, staging refs, publication receipts, and bundles alone, and does not
stop workers or collect objects. A later `collect` can reclaim objects no
longer retained by any ref.

If abandonment wins, a late result cannot publish through the removed pin.
If publication wins, abandonment rejects; a retained publication receipt can
still acknowledge that success. Abandonment itself creates no receipt. Use
fresh plan names for new requests: recreating the same name at the same content
ID makes an old selection valid again.

#### Reuse an explicitly selected local scale result

If a result for the exact request is already pinned in the source repository,
you can skip dispatch, execution, and bundle transfer for the new plan. To
retain a result in the durable-request example, import `scale.dml` under
`saved-result` instead of `returned`, then stage it for publication like this:

```sh
python examples/recorded_calls.py stage-reused-scale ./origin pending "$plan" saved-result "$result" returned
python examples/recorded_calls.py publish-requested-scale ./origin pending "$plan" returned "$result"
```

Keep `saved-result` and the original result ID for later plans. The plan ID may
change when a new plan captures a different `main`; the portable request ID must
still match exactly. The command does not search for a result, match by numeric
value, rerun a call, verify arithmetic, or authenticate a worker.

Staging checks both pins at their supplied IDs and validates the result against
the plan's request in one transaction. It prints the existing result ID and
creates only the new staging ref. The plan, result, staging, and `main` names
must be distinct. An occupied staging ref is rejected even if it already
points to the result. Neither success nor rejection consumes the original
result pin.

Staging does not check or update `main`. Publication still uses the plan's
saved `main` expectation and removes the plan and staging pins, not the
retained result pin. A plan pin that is absent or changed after abandonment
blocks reuse and fresh publication of that selection. Abandonment does not
remove staging refs already created.

#### Save a result selection before publication

Once the [durable request's result](#save-a-scale-request-before-sending-it) is
staged locally under `returned`, you can save the choice without publishing it:

```sh
selection=$(python examples/recorded_calls.py select-scale-result ./origin pending "$plan" returned "$result" chosen)
python examples/recorded_calls.py inspect ./origin chosen
```

Creation checks the exact plan and result pins, including the request parent,
implementation, factor, and producer edge. It creates only the fresh `chosen`
ref and does not check or update `main` or consume either input pin. The new
commit has the portable request and selected result as ordered parents. Keeping
`chosen` retains both through collection; it adds no edge to the original plan
or its saved `main`. Inspection reports the saved request, implementation, and result
IDs and the historical result ref name; it does not resolve that name.

To publish from the saved selection, supply its exact ref and commit ID. The
original result pin need not exist. You can use a different plan for the same
exact portable request, for example after abandoning the original plan:

```sh
python examples/recorded_calls.py abandon-scale-request ./origin pending "$plan"
new_plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" next-plan 3)
python examples/recorded_calls.py publish-selected-scale ./origin next-plan "$new_plan" chosen "$selection" reuse-001
python examples/recorded_calls.py inspect ./origin reuse-001
```

This example uses the default implementation; keep that exact identity when
creating the new plan. Publication rechecks the exact selection, request and
implementation and the new plan's saved `main`. In one transaction it sets
`main` to the original result, consumes only the publishing plan, and creates a
fresh reuse record with that plan and the selection as ordered parents. A
stale pin, mismatched request or implementation, changed `main`, or occupied output ref
rejects without changes. For each command the three supplied ref names must be
distinct from one another and from `main`. Even an identical occupied output
rejects; neither command is a retry receipt.

Selections do not run work, verify arithmetic, search for alternatives, or
change automatically when a result is staged or published.

#### Distinguish two executions of the same request

Use the [saved request workflow](#save-a-scale-request-before-sending-it) through
`export-request`, then run it in two fresh worker repositories. Each worker
writes a result and an attempt commit together, but only the attempt gets a ref:

```sh
for worker in worker-a worker-b; do
  python examples/recorded_calls.py stage-input "./$worker" incoming ./request.dml
  attempt_id=$(python -c 'from uuid import uuid4; print(uuid4())')
  attempt=$(python examples/recorded_calls.py work-scale-attempt "./$worker" incoming "$request" attempt "$attempt_id")
  python examples/recorded_calls.py export-scale-attempt "./$worker" attempt "$attempt" "./$worker.dml"
  python examples/recorded_calls.py stage-input ./origin "$worker" "./$worker.dml"
  python examples/recorded_calls.py inspect ./origin "$worker"
  if [ "$worker" = worker-a ]; then first_attempt=$attempt; else second_attempt=$attempt; fi
done
```

`work-scale-attempt` takes a caller-supplied lowercase UUIDv4. Generate a fresh
one for each independent execution. An attempt's ordered parents are the
portable request and the unchanged `requested-scale-v1` result, so the two runs
can have the same `result_commit` but different attempt commit IDs. Reusing the
UUID with the same request and result yields the same attempt commit ID; there
is no UUID registry, retry protocol, or proof of execution. `export-scale-attempt`
exports the exact attempt with its full closure to a new file. Keep the attempt
commit ID from the worker independently of the staging receipt.

Choose the first attempt by its exact commit ID, then publish from the choice:

```sh
chosen=$(python examples/recorded_calls.py select-scale-attempt ./origin pending "$plan" worker-a "$first_attempt" chosen)
python examples/recorded_calls.py publish-selected-scale ./origin pending "$plan" chosen "$chosen" reuse-001
python examples/recorded_calls.py inspect ./origin reuse-001
```

The selection retains the request and the chosen attempt, not the plan or the
other attempt. Its `attempt_ref` is historical: the selection works after the
original attempt pin disappears and collection runs. When both attempt pins
are gone, retaining a shared result does not keep the unselected attempt alive.
As with result selections, selection does not check `main` or consume either
input pin. Publication checks the exact plan, selection, request, result and
implementation, and the plan's saved `main`. It publishes the original result
and consumes only the plan. The reuse record identifies the selected attempt;
publication neither runs work nor records another attempt. Work, selection and
publication require distinct refs (also distinct from `main`) and reject an
occupied output, even at the same ID.

#### Record a new version of an attempt selection

After [selecting the first attempt](#distinguish-two-executions-of-the-same-request),
keep `chosen` for the original choice. If you want to select the second attempt
instead on another branch, use its commit ID from the worker:

```sh
adopted=$(python examples/recorded_calls.py adopt-scale-attempt ./origin chosen "$chosen" worker-b "$second_attempt" adopted)
python examples/recorded_calls.py inspect ./origin adopted
next_plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" next-plan 3)
python examples/recorded_calls.py publish-selected-scale ./origin next-plan "$next_plan" adopted "$adopted" reuse-002
python examples/recorded_calls.py inspect ./origin reuse-002
```

The new selection commit has ordered parents `(previous selection, replacement
attempt)`. `inspect` shows its `previous_selection_commit` and the exact attempt
chosen now. The input pins are checked against the supplied IDs but are not
moved or consumed. The fresh output ref must differ from both input refs and
`main`, and it cannot already exist. The replacement must match the exact
portable request and differ from the current attempt commit; equal results are
allowed. You can explicitly reselect an older attempt if it differs from the
current choice. A result-only selection cannot be used as a basis.

These are named branches of a single selection history, not changes to `main`.
Adoption neither needs a plan nor runs work. Fresh work never adopts its own
result. Each branch keeps its own choice; publishing still takes an exact
selection ref and commit ID, revalidates its history, and consumes only the
publishing plan. An adopted version retains its predecessor versions and their
attempts through collection even without the original pins. A reuse record in
turn retains the exact version used, not whatever its old ref points to later.

#### Set a reuse default for the scale intent

Continue from [versioned attempt selection](#record-a-new-version-of-an-attempt-selection).
Create two policy versions under different refs. The second version retains the
first as its parent but does not replace it. The policy belongs to the example's
scale intent, not to an implementation version or a particular input.

```sh
reuse_policy=$(python examples/recorded_calls.py define-scale-policy ./origin reuse-default reuse-by-default)
execute_policy=$(python examples/recorded_calls.py define-scale-policy ./origin execute-default execute-by-default \
  --basis-ref reuse-default --basis-commit "$reuse_policy")

python examples/recorded_calls.py request-policy-scale ./origin producer "$producer" \
  reuse-default "$reuse_policy" unused-plan policy-hit 3 --selection adopted --selection-commit "$adopted"
python examples/recorded_calls.py inspect ./origin policy-hit

python examples/recorded_calls.py request-policy-scale ./origin producer "$producer" \
  execute-default "$execute_policy" pending-fresh policy-fresh 3
python examples/recorded_calls.py inspect ./origin policy-fresh
```

| Request override | Pinned default | Decision |
| --- | --- | --- |
| `default` (omitted) | `reuse-by-default` | Reuse the exact selected result, or prepare fresh work if the named slot is absent. |
| `default` (omitted) | `execute-by-default` | Prepare fresh work without reading a selection. |
| `fresh` | Either | Prepare fresh work without reading a selection. |
| `reuse-selected` | Either | Require and reuse the exact selected result. |

On a reuse path, give `--selection REF` and the exact `--selection-commit ID`.
For a default reuse request that expects the slot to be absent, give only
`--selection REF`. A moved, unexpectedly present or missing, malformed, or
wrong-request selection rejects; none is treated as an absent slot. The match
still requires the exact portable request (producer, implementation, and
factor). Fresh-only paths don't read any supplied selection slot.

The command prints a **decision commit ID** on both paths. Reuse publishes the
original result to `main` and retains the decision in one transaction. It does
not create a live plan or an attempt. Fresh work leaves `main` unchanged and
creates a normal plan at `pending-fresh`: use its `plan_commit` from `inspect`
with the [existing export and worker commands](#save-a-scale-request-before-sending-it).
The decision does not dispatch work or record what a later worker does. No
path automatically installs or changes a selection. All supplied refs must be
mutually distinct and different from `main`; both output names must be unused,
even on the reuse path where the plan name remains unused.

Each decision has its own UUID and retains the local plan (including its
saved `main`, if any), the exact policy version, and, on reuse, the exact
selection version. Inspection explains the route after the original refs are
gone, without executing or consulting current defaults. An absence decision
records the slot observed at request time, not a claim about its current
contents. Policy versions and decisions do not change the portable request or
result IDs. The legacy commands do not consult policies.

#### Choose an implementation from a pinned intent definition

Continue with the direct implementation's selection at `adopted` from
[versioned attempt selection](#record-a-new-version-of-an-attempt-selection).
An intent definition pins the reuse mode, a default scale implementation, and
one named selection slot per implementation. Publish a new version to change
the default without moving the old definition or changing either slot:

```sh
calls() { python examples/recorded_calls.py "$@"; }
intent_direct=$(calls define-scale-intent ./origin intent-direct example.scale.direct@1 \
  --reuse-default reuse-by-default --direct-selection adopted --decomposed-selection selected-decomposed)
intent_decomposed=$(calls define-scale-intent ./origin intent-decomposed example.scale.decomposed@1 \
  --basis-ref intent-direct --basis-commit "$intent_direct")

# Decomposed is the default. Its absent slot creates a fresh decomposed plan.
calls request-intent-scale ./origin producer "$producer" intent-decomposed "$intent_decomposed" plan-decomposed decision-decomposed 3
calls inspect ./origin decision-decomposed

# Explicitly choose direct without overriding the reuse mode.
calls request-intent-scale ./origin producer "$producer" intent-decomposed "$intent_decomposed" unused-direct decision-direct 3 \
  --implementation example.scale.direct@1 --selection-commit "$adopted"
calls inspect ./origin decision-direct
```

Pinning `intent-direct` and omitting `--implementation` still chooses direct. The
implementation override is independent of `--override default|fresh|reuse-selected`.
When the reuse path consults a slot, supply the exact `--selection-commit`, or
omit it to require absence. A direct selection in the decomposed slot is an error, even if
both implementations return the same value. Fresh-only paths read neither
slot, and a reuse path never reads the other implementation's slot.

The command prints a decision commit ID. Inspection explains the implementation
choice and the reuse decision from retained history, not live refs. The
[policy request rules](#set-a-reuse-default-for-the-scale-intent) still apply to
atomic publication and fresh plans; both declared slot names must also be
separate from the other refs in the request. Use the existing export and worker
commands for fresh work, and select its result explicitly if wanted. Neither
command dispatches work or changes a selection, and neither changes the IDs or
layouts of portable requests and results.

#### Record advisory implementation supersession

Continue from [the pinned intent example](#choose-an-implementation-from-a-pinned-intent-definition).
Record an operational replacement, using the earlier recorded attempt as
example evidence. Direct and decomposed scale implement the same arithmetic
contract through distinct compositions; this example does not claim a defect.

```sh
noted=$(calls declare-scale-supersession ./origin intent-direct "$intent_direct" noted \
  example.scale.direct@1 example.scale.decomposed@1 operational-replacement worker-a "$first_attempt")
calls inspect ./origin noted  # direct is still the default

# The earlier decision knew no declaration. Supply a separate knowledge view.
calls inspect ./origin decision-direct --knowledge-commit "$noted"

# Choose decomposed explicitly on the branch carrying the declaration.
promoted=$(calls define-scale-intent ./origin promoted example.scale.decomposed@1 \
  --basis-ref noted --basis-commit "$noted")
calls request-intent-scale ./origin producer "$producer" promoted "$promoted" next-decomposed decision-promoted 3
calls inspect ./origin decision-promoted
```

The declaration is an intent version with ordered parents `(exact basis,
exact evidence)`. The two input refs must match their supplied IDs, the IDs
must differ, and the output ref must be new. All three refs must differ from
each other, `main`, and both selection slots. The endpoints must be distinct current implementations; the
reason is `correctness-fix` or `operational-replacement`. Evidence is an ordinary
commit with a nonempty tree. Its link retains the evidence, but does not certify
its relevance or the recorded assessment. A branch inherits its declaration
and cannot add a second one; a sibling from an undeclared basis can record its
own. Declaring does not move existing refs, promote a default, execute work,
or affect which results are eligible for reuse. You can still explicitly select direct under
`promoted` and reuse a matching result from the direct slot.

Decision inspection reports `as_known_then` from the exact intent parent, not
from a current ref or a claim that the requester consulted the declaration.
`--knowledge-commit` adds a separate `knowledge_view` for an exact intent
version with the same initial definition, including a compatible sibling.
Each view relates the actual request implementation to the declaration as
`predecessor`, `successor`, or `none`. `none` means no declaration at that
snapshot, not that the implementation has no defects. Malformed declarations
and unrelated knowledge are errors, not absence.

#### Keep reusable results for multiple scale requests

Continue from [versioned attempt selection](#record-a-new-version-of-an-attempt-selection)
with `chosen` and `adopted` for factor `3` and an intent such as `intent-direct`
from [the pinned intent example](#choose-an-implementation-from-a-pinned-intent-definition).
A reuse table is separate from the intent's single-selection slots:

```sh
empty=$(calls define-scale-reuse-table ./origin intent-direct "$intent_direct" example.scale.direct@1 table-empty)
one=$(calls update-scale-reuse-table ./origin table-empty "$empty" chosen "$chosen" table-one insert)

# This exact request has no entry yet. The decision leaves a fresh plan.
calls request-table-scale ./origin producer "$producer" intent-direct "$intent_direct" plan-two miss-two 2 \
  --table table-one --table-commit "$one"
calls inspect ./origin miss-two
```

Use `plan_commit` from that inspection with the [request export and worker
steps](#distinguish-two-executions-of-the-same-request) to run and return one
attempt for factor `2`. Select it as `selected-two`, using the `plan-two` pin.
With its selection commit ID in `selected_two`:

```sh
two=$(calls update-scale-reuse-table ./origin table-one "$one" selected-two "$selected_two" table-two insert)
new=$(calls update-scale-reuse-table ./origin table-two "$two" adopted "$adopted" table-new adopt)

# Reuse the newer factor-3 attempt or the unchanged factor-2 attempt.
calls request-table-scale ./origin producer "$producer" intent-direct "$intent_direct" unused-three hit-three 3 \
  --table table-new --table-commit "$new"
calls request-table-scale ./origin producer "$producer" intent-direct "$intent_direct" unused-two hit-two 2 \
  --table table-new --table-commit "$new"
calls inspect ./origin hit-three
calls inspect ./origin table-two   # still selects the original factor-3 attempt
calls inspect ./origin table-new
```

The key is the exact **portable request commit** (producer commit,
implementation identity, and factor), not the caller's plan, result value, or
attempt ID. An empty table retains its defining intent version and is scoped to
that intent's lineage and one implementation. Each update retains the exact
previous table and an attempt selection as ordered parents. `insert` requires
an absent key; `adopt` requires a present key and a different attempt commit,
even if both attempts produced the same result. The 16-key limit bounds the
number of entries, not the number of updates; there is no eviction.
Result-only selections are not table entries. Updates neither
run work nor modify a previous table, an input pin, or `main`.

| Route | Effect |
| --- | --- |
| `default` with `reuse-by-default`, exact hit | Publish the existing result and retain a new decision, without leaving a live plan or recording another attempt. |
| `default` with `reuse-by-default`, valid miss or expected absent table | Retain a fresh plan and decision; leave `main` unchanged. |
| `reuse-selected` | Require an exact hit, regardless of the pinned reuse default. |
| `fresh` or `default` with `execute-by-default` | Retain a fresh plan and decision without looking up the supplied table ref. |

On paths that consult the table, give its expected commit, or omit
`--table-commit` to require that `--table` name an absent ref. A pin mismatch,
wrong lineage or implementation, or a malformed delta anywhere in the table
history is an error, not a miss. The other implementation's slot and any
other tables are never searched. `--implementation` is independent of the
reuse override. Refs in each operation must be distinct and not `main`;
only an explicit selection input to a table update can use a reserved
legacy slot. Both request output names must be unused even on a hit.
Each request is one transaction; it never updates a table or dispatches work.

The decision retains the plan, exact intent, and table when a present table
was consulted, even on a miss. `inspect` explains the choice from this history
without resolving old refs. It supports the same historical and supplied
supersession views as the single-slot intent decision. An absent-table decision
records the name with no table parent; it says nothing about the name today.
Portable requests and results, single-slot commands, and native record layouts
are unchanged.

#### Share selected scale results across implementations of one intent

An intent-scoped table lets you explicitly declare that a selected attempt is
reusable across implementations in that lineage. This is a policy choice, not
proof that the implementations are equivalent. The exact key is the producer
**commit** and signed factor. Matching output values do not make two producer
commits interchangeable.

Continue with `intent-direct`, `producer`, and the factor-3 direct attempt selection
`chosen` from the previous example:

```sh
intent_empty=$(calls define-scale-intent-reuse-table ./origin intent-direct "$intent_direct" shared-empty)
shared=$(calls update-scale-intent-reuse-table ./origin shared-empty "$intent_empty" shared insert \
  --selection chosen --selection-commit "$chosen")

calls request-intent-table-scale ./origin producer "$producer" intent-direct "$intent_direct" unused-decomposed shared-hit 3 \
  --implementation example.scale.decomposed@1 --table shared --table-commit "$shared"
calls inspect ./origin shared-hit
calls inspect ./origin main

removed=$(calls update-scale-intent-reuse-table ./origin shared "$shared" shared-removed remove \
  --producer-commit "$producer" --factor 3)
calls request-intent-table-scale ./origin producer "$producer" intent-direct "$intent_direct" next-decomposed shared-miss 3 \
  --implementation example.scale.decomposed@1 --table shared-removed --table-commit "$removed"
calls inspect ./origin shared-miss
calls inspect ./origin shared-hit  # still explains the original direct reuse
```

On the hit, the plan retained by the decision describes the requested decomposed
work; `main` points to the original direct result. `inspect` reports
`request_commit` and `request_implementation` separately from
`producing_request_commit` and `producing_implementation`. No decomposed attempt ran.
The exact intent, plan, and consulted table are retained, so inspection doesn't
need the original refs. Advisory supersession does not block reuse; the
historical and supplied knowledge views still describe the requested implementation.

Updates are create-only: `insert` requires an absent key, `adopt` requires a
present key and a different attempt, and `remove` requires a present key and
no selection argument. Adoption can change the producing implementation.
Removal affects only that key in the new table version. It frees a slot under
the 16-key cap and preserves previous versions, attempts, and old decisions.
It does not ban a result: you can deliberately insert its selection again.
`inspect` on a table lists the current keys, selections, and producing requests.
Requests never search other tables or automatically select newly produced results.

The route and pin rules are the same as for the
[implementation-scoped table](#keep-reusable-results-for-multiple-scale-requests), except that the
table must be intent-scoped and match the exact intent lineage; it need not
match the requested implementation. After removal, a reuse-by-default miss
leaves a fresh plan and `main` unchanged; `--override reuse-selected` fails.
Use unused output names as in the previous example. Existing single-slot and
implementation-scoped commands still require an exact implementation match.

For reuse across different derivations of the same typed value, see the separate
[recorded argument maps example](docs/recorded-argument-maps.md). It keeps both
constructions and distinguishes the new request from the attempt that ran.
For shipped built-in operations on recorded nodes, see the [current built-ins
walkthrough](docs/internal-builtins.md#example-pin-a-getter-and-reuse-an-ordinary-result).
The [composed node calls walkthrough](docs/composed-node-calls.md#walkthrough)
passes the recorded result of one call to the next and reuses downstream work
without losing the distinction between the requested and original producers.
The [closure-bound dependencies walkthrough](docs/closure-bound-dependencies.md#walkthrough)
pins current getter bindings and a scale-source origin before invocation, then reuses by
captured value without replacing the producer's capture.
The [captured ordinary calls walkthrough](docs/captured-ordinary-calls.md#walkthrough)
lets the callable itself invoke captured add and double, with separate reuse
and producer history at each level.

#### Publish reuse with a durable record

Continue from the [durable request handoff](#save-a-scale-request-before-sending-it).
Keep the original result pinned locally (skip `stage-input` if it is already
under `saved-result`), then make a new plan for the same producer and factor:

```sh
python examples/recorded_calls.py stage-input ./origin saved-result ./scale.dml
plan=$(python examples/recorded_calls.py request-scale ./origin producer "$producer" next-plan 3)
python examples/recorded_calls.py publish-reused-scale ./origin next-plan "$plan" saved-result "$result" reuse-001
python examples/recorded_calls.py inspect ./origin
python examples/recorded_calls.py inspect ./origin reuse-001
```

There is no new dispatch, execution, or staging step for the new plan. Supply
its exact ID and the original worker result ID, not the import receipt. In one
transaction, `publish-reused-scale` checks the exact plan and result pins, the
request and its producer edge and factor, and the plan's saved `main`. It sets
`main` to the same result commit, consumes only the plan pin, and creates a
fresh reuse ref. All four ref names must be distinct. A stale selection or
occupied reuse ref leaves committed state unchanged, even if the occupied ref
already holds the same record. This is not a retry acknowledgment.

`inspect ./origin` still reports the original result. `inspect ./origin reuse-001`
reports `publication_mode: "reuse"`, the original pin names, and the exact plan,
request, result, and captured `main`. The separate record is an ordinary commit
with the plan and result as its ordered parents. Keep its ref to retain those
commits, their dependencies, and the captured old `main` (if any) through
collection, even after the live refs move. This records how publication selected
the result; it does not prove the result's age, authenticate a worker, or verify
arithmetic. Ordinary staged publication does not create this record.

### Install and link the C library

For example, install the headers and static library under a local prefix:

```sh
meson setup build/release --buildtype=release --prefix="$PWD/build/install" --libdir=lib
meson compile -C build/release
meson install -C build/release
```

The archive includes the pinned vendor libraries and the pure bounded
[structured-data service](docs/spec/structured.md) for CPython-compatible canonical
JSON and remote descriptors. Private JSON/number-code provenance and licenses
are in the [vendor manifest](vendor/README.md); no vendor headers or symbols are
part of the structured API. Meson also installs `dml.pc`
for external discovery; consumers need only the public include directory, archive
and platform thread linkage, not vendor headers/libraries:

```sh
export PKG_CONFIG_PATH="$PWD/build/install/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --modversion dml
cc consumer.c $(pkg-config --cflags --libs --static dml) -o consumer
```

Use a build-system pkg-config dependency rather than shell word splitting for
prefixes containing spaces. The automated [installed-C checks](tests/README.md#installed-c-consumers)
exercise that case and failed discovery/missing artifacts. The
[provenance handoff](examples/provenance_handoff.c) below uses only the installed
public API; its caller-side helper assembles native record streams rather than
using a whole-stream exporter. Diagnose without mutation using the
[read-only integrity API](docs/spec/repository.md#snapshot-integrity-and-reachability);
[garbage collection](docs/spec/repository.md#explicit-garbage-collection) is explicit.

### Three-process provenance handoff

On a Unix compiler driver accepting `-pthread`, compile against the installed
headers/archive. The test-only fixture below initializes a fresh example source;
then run request, work and publish as separate processes:

```sh
run_dir=$(mktemp -d "$PWD/build/handoff-example.XXXXXX")
cc -std=c11 -Ibuild/install/include tests/handoff_fixture.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/handoff_fixture"
"$run_dir/handoff_fixture" seed "$run_dir/source" original
cc -std=c11 -Ibuild/install/include examples/provenance_handoff.c \
  build/install/lib/libdml.a -pthread -o "$run_dir/provenance_handoff"
"$run_dir/provenance_handoff" request "$run_dir/source" "$run_dir/request.dml" \
  example.add-one@1 snapshot value
"$run_dir/provenance_handoff" work "$run_dir/handoff-worker" "$run_dir/result.dml" "$run_dir/request.dml"
"$run_dir/provenance_handoff" publish "$run_dir/source" "$run_dir/result.dml"
"$run_dir/provenance_handoff" release-input "$run_dir/handoff-worker"
```

The request arguments are the versioned operation (`example.add-one@1` or
`example.subtract-one@1`), tree entry and DAG binding. The request commit records
all three and points back to the source snapshot. Only the bundle files cross
between roles.

The fourth command is optional worker cleanup. Use a fresh worker path when
supplying a request bundle. This example uses fixed ref names for one handoff
at a time; don't reuse or retarget those refs while that handoff is active.
Keep `request-pin` until publication succeeds and leave `result-pin` in place
to retain the worker's result, request and input snapshot.

- Run `request SOURCE NEW_REQUEST` without the operation and selector to export
  the existing `request-pin`, even if `main` has moved.
- Run `work WORKER NEW_RESULT` without the request path to resume from `incoming`
  or re-export an already committed `result-pin`.
- Run `stage-result SOURCE RESULT` to stop after staging. Run `publish SOURCE`
  without the result path to resume from the committed `returned` ref.

At any committed checkpoint, inspect either repository without rerunning the
operation or changing refs:

```sh
"$run_dir/provenance_handoff" inspect source "$run_dir/source"
"$run_dir/provenance_handoff" inspect worker "$run_dir/handoff-worker"
```

The source view reports why a staged result is blocked or whether it passes
publication checks in the current snapshot. See the
[inspection semantics](docs/spec/transfer.md#inspect-a-committed-checkpoint).

These are committed repository checkpoints, not arbitrary crash recovery or
idempotent retries of the entire workflow. Bundle paths are regular binary files.
Export never overwrites an existing file, but an interrupted write can leave a
partial file. Discard incomplete exports and retry to a fresh output path.

### Optional Nix development shell

On x86_64 and aarch64 Linux/macOS, `nix develop` supplies the compiler, Meson, and
Ninja. On Linux it also supplies Valgrind for manual memory checks. Use the
separate `.#quint` shell for [Quint behavior checks](#quint-behavior-checks).
Neither shell runs builds or checks automatically.

```sh
nix develop -c scripts/check.sh
```

## C editor setup

Run `scripts/setup-lsp.sh` in the build environment to generate an ignored
`compile_commands.json` for clangd from a separate build in `build/editor/`.
This optional tool uses Python 3 to assemble the database, including system-header
paths for Nix compiler wrappers. It does not compile or install anything.

## Count source lines

With `cloc` installed, run from the repository root to count Git-tracked source
files, including Quint (`.qnt`):

```sh
cloc --vcs=git --read-lang-def=scripts/cloc-quint.txt
```

## Contributing

See [AGENTS.md](AGENTS.md) for code and documentation conventions and
[the validation policy](docs/validation-policy.md) for reporting what was checked.

# Full-sync milestone 1 validation

## Authority boundary

This is an informative implementation/evidence record, not a protocol contract.
[Full sync](spec-next/full-sync.md) and [native transfer](spec-next/transfer.md#disk-backed-full-closure-transfer)
own behavior; [validation policy](validation-policy.md) owns the gate.

## Scope and independent review

Implemented additively from `origin/master` **73d6711**: versioned DMLL streams,
stable complete-record pieces, bounded streamed manifests, external staging,
new-process exact resume, guarded publication/receipts and tracking-only fetch
across filesystem, restricted OpenSSH and direct S3. Legacy DMLB-v1 APIs,
64-MiB cap, commands and receipt profiles remain separate.

Two peers independently cross-checked design, native/Python implementation,
models, replay rules, installed consumers and documentation. Review found and
fixed an uninitialized legacy receipt-profile field, malformed SSH success/error
acceptance, Windows temporary-file cleanup/map sizing, and vacuous S3 smoke
assertions. Resource review also found that ordinary LMDB overflow dirty pages
could accumulate a complete payload despite streaming wrappers. The final
implementation invokes the pinned engine's existing transactional spill path
after each new-file object insertion, without WRITEMAP, intermediate commits,
dummy objects or changing legacy receivers. Forced-spill map exhaustion,
rollback, reopening/retry and an older reader's snapshot were rechecked. The
adapter's private-interface/estimator and rollback review must be repeated when
upgrading the pinned LMDB version, even if compilation still succeeds.

A late scope review found that global piece availability, although separate
from live-object inventory, could optimize shared records across different
snapshots. The assigner confirmed strict milestone-1 scope: final completion
namespaces and requests use the **exact DMLL stream SHA-256**. New streams do
not inherit another stream's completions; capability and S3 metadata markers
refuse endpoints/layouts without this property. Stable piece hashes remain,
but cross-snapshot missing-piece optimization is not implemented.

## Design and replay

Before behavior implementation, Quint 0.34/TLC checked a finite two-mode,
three-piece publication/resume design. Independent review strengthened it with
per-piece send counters and rejected-state preservation. Final exploration:
**33,266 generated / 10,800 distinct states**, all **9 invariants**, all **9
observations** reached. The complementary existing S3 generation/CAS model
explored **7,844 / 4,678** states, all **9 invariants** and **9 observations**.
A preimplementation strict-scope supplement checks two captured streams with
a shared piece hash, one restart and lost piece acknowledgment: **474 generated /
162 distinct states**, all **7 invariants** and **7 observations** reached.
An independent negative control allowing cross-scope completion reuse produces
a counterexample, rather than falsely passing the scope invariant.
These models assume authenticated/hash-verified immutable content and atomic
native transactions/S3 CAS; they do not prove byte parsing, practical maxima
or liveness.

The final local `nix develop .#quint -c scripts/check.sh --quint` passed
**49/49 suites** on Linux ARM64, including:

- Single-C-call DMLL replay with independent typed/all-parent closure and exact
  LMDB inventory predictions; legacy transfer/ref/GC/interpreter regressions.
- Native malformed/truncated/duplicate/thin/unrelated frames, IDs and bounds,
  forced-spill `map_full` rollback/output sentinels, larger-map reopen/retry,
  same-tip validation, deep old-history damage and receipt-profile isolation.
- Separate new-process filesystem workflow replay: pause/resume after source
  retirement, no early refs, old read-snapshot isolation, tracking-only fetch,
  offline inspect/stale and second-parent apply, historical lookup/retry after
  head movement/collection without payload, changed-intent refusal.
- Fifteen real subprocess-pipe SSH reply-boundary scenarios: wrong IDs,
  unknown status, truncation, corrupt GET, close/trailing bytes, clean versus
  nonzero exit and conservative publication ambiguity, plus three nonnetwork
  S3 key-limit cases (877-byte prefix gives a 1024-byte key; 878 rejects before
  SDK setup). Quint judges outcomes; this suite is not an authentication test.

Native final boundary Valgrind: **0 errors**, **771 allocations/frees**, no
leaks. An installed public-header/static-archive C consumer exported/imported
DMLL and checked the returned root. The public Python wheel and optional Boto3
were installed into a separate consumer virtual environment.

## Real installed consumers

`tests/smoke_full_sync.py` ran with the installed package, without source-tree
Python imports, against all three backends. Each selected closure was
**75,500,636 encoded bytes**, **45 typed records**, **9 commits** with two parent
branches. Exact payload lengths/SHA-256 and every parent were independently
read after reopen. Legacy DMLB export refused this real over-64-MiB closure.

Evidence includes:

- Pause after three pieces, new-process resume, three unchanged completed push
  files; fetch reused two unchanged completed files after explicitly repairing
  one deliberately truncated file. No early head/tracking publication.
- Strict scope on **all three real backends**: a different captured stream has
  46 frames, **45 shared stable hashes**, but its three-piece budget still
  transfers three shared frames into its new namespace. New-process resume
  reuses exactly those three completions, then transfers every remaining frame;
  the old namespace is unchanged. S3 made exactly **46 scoped piece PUTs** and
  never queried the foreign stream's availability. The separate FS Quint replay
  checks the analogous 16-frame/15-shared case.
- Source-independent captured push after retiring the original repository;
  original fetch head moved after capture. Filesystem/SSH live selected history
  was collected before resume, while external pieces remained usable.
- Missing remote piece and truncated local completion reject before tracking
  publication. Caller repair/reacquisition permits an explicit resume.
- Fetch leaves the unrelated local head unchanged; offline inspection and
  guarded apply succeed without another remote request.
- Exact saved receipt lookup/retry after head movement/history collection
  without the original source path or the client's capture directory. The final
  real runs rename that directory out of the state before lookup/retry and
  compare receiving LMDB/metadata bytes unchanged. S3 has **no remote GC**:
  only fixture-owned remote objects were deliberately removed to check lookup's
  independence from them, and these calls made metadata GETs only.
- Real private OpenSSH forced-command push/fetch, and a server that commits
  then drops the final acknowledgment: `outcome_unknown`, then exact lookup.
- Actual installed Boto3/SigV4 through a disk-backed loopback HTTP server,
  dummy credentials and a transport guard forbidding egress. Conditional
  immutable PUT/checksum readback, full-object checksum HEAD, and **no GET/PUT
  body retransmission for completed push pieces** on resume were checked.
- S3 metadata remained absent while paused; stale rejection preserved exact
  metadata. An unrelated writer changed metadata between validation and final
  CAS: one losing conditional PUT, no automatic resubmission, no new receipt,
  and the unrelated head/old receipts preserved. A lost metadata reply remained
  outcome unknown and was resolved only by explicit receipt lookup.
- Capability refusal before the first staging mutation: missing native feature,
  unsupported SSH profile, existing legacy S3 metadata, and full-sync metadata
  missing the required exact-stream progress marker. The final installed SDK
  large consumer was repeated after centralizing the 877-byte scoped-key
  prefix guard, which rejects before SDK setup and leaves legacy limits intact.

The first hosted Windows run passed the new native/protocol suites but failed
its filesystem observation fixture: the harness held an old environment while
opening a second environment for the same file in the same process, and used
inconsistent map capacities. The fixture now uses one explicit capacity, retains
its old reader across the child commit, observes that old snapshot, then closes
it before current-view readbacks. The old-snapshot/new-publication Quint
assertions and Windows coverage are unchanged. Installed application paths were
independently inspected: they open source/destination handles sequentially and
do not reproduce the harness's dual-open lifetime violation. Windows concurrent
openers must coordinate capacity rather than resize an actively mapped file.
The failed job/log is preserved; hosted rerun conclusions belong to the PR.

The separate legacy installed OpenSSH and SDK loopbacks also passed. An initial
legacy SDK invocation used isolation mode that hid its test-fixture imports;
that harness invocation failed and was rerun successfully with its documented
`-EB` form. No failing result was counted as passing.

## Memory measurements

Linux process `/proc/self/status` VmHWM and an external 5-ms anonymous-RSS sampler
avoid treating inherited `ru_maxrss` as a new process's true peak. Python
`tracemalloc` starts before installed application imports. Sampling is diagnostic,
not an exact allocator maximum. The main comparison holds **8-MiB record size
constant** while doubling the selected closure:

| Filesystem installed receiver | 72 MiB payload / 45 records | 144 MiB payload / 90 records |
| --- | ---: | ---: |
| Encoded stream bytes | 75,500,636 | 151,001,240 |
| Resumed push VmHWM, KiB | 74,976 | 75,324 |
| Resumed push sampled anonymous peak, KiB | 62,476 | 62,816 |
| Resumed fetch VmHWM, KiB | 75,092 | 75,044 |
| Resumed fetch sampled anonymous peak, KiB | 62,484 | 62,436 |
| Resumed push Python traced peak, bytes | 2,405,672 | 2,821,075 |
| Resumed fetch Python traced peak, bytes | 2,406,959 | 2,822,289 |

The source capture VmHWM **grew from 138,216 to 212,072 KiB**, while sampled
anonymous peaks stayed about 51,948 KiB: mapped source pages are not a constant
RSS bound. Real SSH receiving servers measured about **71,948 KiB VmHWM** for
initial 72-MiB import, but **145,932 KiB** for the subsequent shared-history
snapshot, which reads existing mapped records. Client resumed push was about
**23,420 KiB**; client resumed fetch about **73,312 KiB**. The real SDK resumed
S3 push measured **140,556 KiB VmHWM**, **125,720 KiB sampled anonymous peak**,
**33,376,533 Python traced bytes**,
including SDK/service-model imports and scratch native validation. These numbers
are not a claim that total process memory is below payload size or constant.

The structural guarantee is bounded transfer/piece buffers, record-bounded
native decoding and dirty payload spill, with disk-backed closure/manifest
indices. LMDB spill-ID metadata still scales with object count; mapped page
cache, native/SDK allocators, concurrency and platform behavior are separate.
No 1-TiB/max-count, Windows/32-bit large-data or constant-total-RSS result is
claimed.

## Reproduction and preserved evidence

See [installed consumer commands](../tests/README.md#resumable-full-repository-sync).
The local raw evidence, fixture-owned repositories/pieces, model traces, logs,
installed consumers and per-command measurements are preserved **outside
`build/`** at:

```text
/home/micha.linux/dml-evidence/resumable-full-sync-20261203/
```

The original `measured-*` fixtures were relocated when preserving the evidence;
those identity-bearing paths are historical observations, not necessarily
resumable at their archived addresses. The final strict-scope `strict-installed/`
and `strict-measured-144/` runs were created directly at the preserved path and
retain original receiver identities. All three large backends passed with
exact-stream reuse, mandatory full different-stream transmission, absent client
capture paths and unchanged metadata during historical lookup/retry.

Key files/directories: `strict-installed/`, `strict-installed.log`,
`strict-measured-144/`, `strict-measured-144.log`, `strict-final-sdk/`,
`strict-final-sdk.log`, `scope-final-replay.log`,
`tlc-scope/`, `independent/scope/`, `final-gate.log`, `native-final-valgrind.log`,
`native-final-tests.log`, `independent/`, `c-consumer.log`, `measured-72/`,
`measured-144/`, `measured-ssh/`, `measured-s3/`, their corresponding `.log`
files, `legacy-openssh.log`, and `legacy-sdk-rerun.log`. Hosted required CI results
belong to the resulting PR/commit, not these local logs.

No real AWS requests, IAM, TLS, bucket/resource provisioning, lifecycle policy,
production SSH deployment, remote GC, named remotes, URI artifacts, incremental
inventory negotiation or scale-example expansion were exercised or added.

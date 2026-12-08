# Windows CI reliability handoff

Status: reliability-only implementation, [PR #103](https://github.com/micha/dml/pull/103).
Its delivery record owns exact final-head hosted outcomes and supported merge identity;
local evidence below is not a claim of hosted success.
This is an informative investigation/delivery record, not a runtime contract.
[Validation policy](validation-policy.md) owns gates and reporting;
[test orchestration](../tests/README.md#ci-orchestration-and-process-watchdog)
owns the implemented harness behavior. No storage, protocol, installed runtime,
binding, dependency or packaging contract changes.

## Diagnosis and preserved boundaries

The outer 30-second watchdog covered the **entire** destructive adapter checker,
including many healthy sessions and fresh workers before the late
`delete-head-lost-reply` fault. `--timeout 10` covers each Wire/session; the worker
watchdog is 30 seconds. Those are different scopes. The existing native Windows
fixture launcher already contained its child in a kill-on-close JobObject;
there is no evidence that the observed failure was a leaked adapter process.
Original killed-checker logs do not expose every internal timing, so complete
historical lifecycle attribution is not claimed.

Actual retained history:

- [M1 PR #100](https://github.com/micha/dml/pull/100): two Windows control/job
  failures, then an authorized unchanged third attempt passed in 15m38s.
- [M2 PR #101](https://github.com/micha/dml/pull/101): the same first failure,
  then one authorized unchanged retry passed in 15m53s. Its complete Windows
  artifact contains 77 suites, totaling 2,054 seconds of individual test duration.
- [M3 PR #102](https://github.com/micha/dml/pull/102), preserved head
  `57c7e5006f3f8ed376ff34e119ffc0f64c651327`, remains **OPEN / NOT MERGED**.
  [Run 48163262130](https://github.com/micha/dml/actions/runs/48163262130)
  initial and one authorized unchanged retry repeated the exact outer timeout
  and 20-minute cancellation (78/80 and 75/80 reported). Other seven jobs passed.
  The unrelated earlier macOS temporary-path fixture correction remains in M3.

Comparing M3's retained 75-entry Windows artifact with M2's complete green one
shows a median common-suite slowdown of 1.34x; individual durations total 2,516
seconds for only those 75 entries. CPU/resource variation supports timing
sensitivity, not exhaustive causation. A four-slot scheduling calculation using
those measured durations, completed missing-suite estimates from M2, and the
current reliability inventory predicts about 1,146 test seconds unsliced versus
673/695 for alternating Windows slices, before roughly 92 seconds of measured
setup. These are estimates, not hosted passing results.

## Narrow remedy

- The negative-control parent retains 30 seconds as a **semantic inactivity**
  watchdog, reset only by finite completed work (maximum 256 checkpoints), never
  timer heartbeats. Protocol assertions, all 18 negative configurations, their
  exact diagnostics, no-retry/mutation/lost-reply checks and Windows child/HANDLE/
  staging audits remain. Per-Wire/session 10 seconds, per-worker 30 seconds,
  Meson suite deadlines and all job budgets are unchanged.
- The original late-fault slot adds synthetic delay only **after** passed cases:
  its healthy prefix now necessarily exceeds aggregate 30 seconds even on a fast
  machine. The same exact `outcome_unknown` diagnostic must still be rejected.
  This is deterministic regression evidence, not a claim about baseline VM speed.
- Private capture files avoid inherited-pipe reader hangs. A test-only Windows
  suspended-child JobObject boundary or Unix process group contains the checker
  tree. Cancellation verifies termination and direct-child reaping under a
  separate bounded cleanup budget; failure to verify cannot report success.
  Normal orphaned descendants also fail. No installed runtime lifecycle changed.
- Windows C-core runs two required disjoint Meson slices, each within the existing
  20-minute job budget. Each independently audits the full configured inventory,
  Meson's actual selection and every selected result exactly once/OK. No filter,
  skipped test, reduced trial count or timeout multiplier is used. The original
  required `C core (windows-2022)` status is an aggregate that fails unless every
  core matrix leg succeeds and both Windows artifacts attest the identical full
  inventory and exact verified union. Artifacts and aggregate selection include
  the workflow attempt number, so old attempt results cannot substitute for a
  complete new Windows pair. No ruleset is changed or bypassed. Other OS
  and installed Packaging jobs remain complete; the local final command is unsliced.

Before implementation, finite TLC checked three checkpoints/two idle ticks,
one descendant and three tests/two shards. Both reviewers independently checked
pinned Quint 0.33.1 safety, weak-fair-scheduler termination and all five deliberate
mutation controls, including omitted/overlapping tests and false cleanup/timeout
success. This is not native OS/crash/resource-exhaustion proof. Review corrected
incomplete-success modeling, asynchronous Windows subtree cleanup, direct-child
verification, Python 3.10 compatibility, timestamp/deadline races, protected-branch
status continuity, attempt-scoped artifacts and exact checker exit-code rejection
of orphan-cleanup failures. Initial
Quint 0.34 checks and failed 0.33 keyword/setup invocations are not substituted for
the final pinned checks.

## Fresh validation and delivery

The final gate-input manifest covers 404 files, excluding only this informative
handoff. Its path-sorted JSON SHA-256 is
`840223385b114bd0beb0af30812434af3dad908e3b503f2abc9e70719d9edebf`.
Both reviewers checked every file and the complete set. Fresh final gates ran
**serially**, first invocation each on those frozen inputs:

- `nix develop .#quint -c ./scripts/check.sh --quint`: **80/80 suites OK**,
  zero failures; full exact-inventory audit passed. Includes all 18 original
  negative configurations, 16 real watchdog child configurations plus the
  queued-late-checkpoint control, and four inventory/aggregate unit tests.
- Pip-enabled CPython 3.13 under `nix develop .#quint` ran
  `python -B tests/check_packaging.py --build-dir
  build/windows-ci-reliability-final-packaging-check --log-dir
  build/windows-ci-reliability-final-packaging-logs`: both wheel audits and isolated
  installed checks passed, including **94 porcelain cases, six smokes, 27 binding
  histories, 36 named-remote modes**, CLI/maintenance/native/CAS workflows and
  real-SDK S3 loopback **28/28 each** target arrangement. Core runtime dependencies
  remain empty and no watchdog/launcher helper is installed. Existing explicit
  opaque-fixture ancestry skips are not new passing evidence; no external
  AWS/IAM/TLS result is claimed.
- The actual slow late-fault control completed in **37.945s**, with **100/256**
  checkpoints, **27 Wire children / 49 workers**, no Wire/worker expiration, and
  its exact original `outcome_unknown` rejection. Maximum Wire/session elapsed
  was **0.0491s**, worker elapsed **0.1603s**, Wire cleanup **0.00243s**; supervisor
  cleanup was **0.00620s**, verified clean. Captures were **20,007 stdout bytes /
  zero stderr**; the final mutation worker exited zero after observing its reaped
  adapter's intentional exit 7. These Linux timings are not Windows timings.
- Independent review covered runtime boundaries, every substantive fix, CI and
  protected status contexts. Both independently ran pinned TLC and adversarial
  process/inventory checks. All **693 local inline links / 42 documents**, shell
  syntax and `git diff --check` passed. After packaging, six owned generated
  adapter egg-info files were removed and the full frozen set matched again.
- A disposable detached worktree at preserved M3 head plus only this reliability
  patch configured **83 Unix suites**, audited both **42/41** slices, and passed
  six focused suites: native tag replay, all **32 filesystem + 36 restricted-SSH**
  tag workflow cases, tag smoke, watchdog, inventory and all 18 controls. The
  strengthened exit-code/aggregate checks were rechecked there afterward. This
  is integration assessment, not a full M3 gate or M3 delivery.

Earlier pre-final 80-suite gates also passed; later review strengthened normal
failure exit-code checking, preserved the required Windows status through the
aggregate, and isolated hosted-attempt artifacts, so the complete frozen gate
above was rerun fresh. Development model
syntax/setup failures and unpinned checks are disclosed above; none counts as
passing final evidence. Temporary logs include
`/tmp/dml-reliability-final-head-quint.log`,
`/tmp/dml-reliability-final-head-packaging.log`,
`/tmp/dml-reliability-liaison-model/` and
`/tmp/dml-ci-reliability-m3-tightened-focused.log`; build/temp paths are disposable.

[PR #103's delivery record](https://github.com/micha/dml/pull/103) owns all actual
hosted run/attempt outcomes, negative-control timings/headroom and the supported
rebase merge SHA/tree. The finite plan is two complete successful CI runs on the
same final head; any failed/canceled development attempt remains disclosed, never
counted green or retried blindly. Initial development
[run 48179488243](https://github.com/micha/dml/actions/runs/48179488243) used
`d62f11c8e00d03c66f199a796680eead66f15502` before attempt-scoped artifact names;
its actual outcome remains in the PR record, not final-head evidence. This external record avoids a self-referential
post-green source commit. Hosted success and merge must be verified there; no
local result substitutes for them.

## Preserved M3 and next team

Reliability starts from merged M2 `d426852e5c97b59aec67037745800c32edbee0dc`,
not unmerged M3. Local master remains
`e2d401ed0cf4614f7c9856557307b479d751688a`; M3's local/remote branch and PR #102
are preserved without close, rewrite or merge. No M3 feature enters reliability
history. Its [cumulative progress record](python-porcelain-spike2-progress.md)
remains historical evidence, not a claim M3 is delivered.

A **fresh team** must integrate/rebase PR #102 onto verified merged reliability,
resolve conflicts without losing either inventory or assertions, and run full
fresh serial M3 Quint/packaging/installed/OpenSSH/focused gates and complete hosted
checks on the resulting exact head. Earlier M3 or reliability results do not
substitute. Only after separately reviewed green M3 delivery may another fresh
team begin M4; M4 executable/CAS tags, M5 descriptors and M6 sync/audit remain
unimplemented scope. Stop this team after reliability delivery.

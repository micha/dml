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
pinned Quint 0.33.1 safety, weak-fair-scheduler termination and the initial five
mutation controls for omitted/overlapping tests and false cleanup/timeout success;
the platform extension below adds three further controls before those fixes.
This is not native OS/crash/resource-exhaustion proof. Review corrected
incomplete-success modeling, asynchronous Windows subtree cleanup, direct-child
verification, Python 3.10 compatibility, timestamp/deadline races, protected-branch
status continuity, attempt-scoped artifacts and exact checker exit-code rejection
of orphan-cleanup failures. Initial
Quint 0.34 checks and failed 0.33 keyword/setup invocations are not substituted for
the final pinned checks.

## Attributable hosted harness corrections

Candidate `d33590fc8dd1ff17698c3aac17aa2ecb2fcfe55f`
[run 48181613682](https://github.com/micha/dml/actions/runs/48181613682)
completed **seven successful / three failed jobs**: both Ubuntu cores and all
four Packaging jobs passed; Windows shard 1 was **40/40**, shard 2 **37/39** and
macOS **79/80**. The required aggregate correctly failed. Both Windows shards
completed in **672/677 seconds**, already below their unchanged 1,200-second
budgets, but the failed checks are not passing reliability evidence.

Two new, attributable supervisor defects were corrected, never waived/retried
unchanged:

- Windows first sampled job accounting as if every associated process were live,
  and retained the reaped root's handles while waiting for empty accounting.
  [Microsoft's accounting contract](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_accounting_information)
  explicitly describes decrement after termination/reference release. The fixed
  launcher checks signaled handles and exact job membership (including PID reuse),
  rejects any actually live orphan/access uncertainty, releases root references,
  then verifies empty accounting within the original cleanup budget. A deterministic
  API-stub replay of the **actual Windows C branch** makes the old code reject
  ordinary exit 7 and the correction preserve 0/1/7. Fourteen controls also reject
  modeled live-member/query/held-reference/cleanup faults; they are not OS emulation.
  The new native JSON audit retains pre/post accounting, live count and root exit.
- Darwin can return `killpg` EPERM for a zombie-only group: the
  [macOS 15 XNU implementation](https://github.com/apple-oss-distributions/xnu/blob/xnu-11215.81.4/bsd/kern/kern_sig.c)
  excludes zombies from signal iteration. The fixture can exit before its
  over-inventory progress is inspected. Only independently proven **no non-zombie
  members** qualifies this EPERM; the root is still reaped and the tree rechecked.
  Denied live groups still fail. A before/after EPERM boundary control and real
  exited-but-unreaped Unix child exercise the mechanism. Inspection failure also
  fails while still performing bounded cleanup.

Before these corrections both reviewers extended and independently reran the
finite model: **4,100 generated / 2,496 distinct states**, scheduler-conditional
termination, and all eight rejected mutation controls. Exit, reaping, reference
release and delayed accounting are distinct states. Thirteen portable native-JSON
boundary controls reject missing, malformed, false or unverified cleanup proof.
Initial development test import/setup errors were corrected and rechecked, not
counted as passing evidence.

The next candidate, `19b30b69368594040eb65150769a30484e2afd23`,
[run 48188917106](https://github.com/micha/dml/actions/runs/48188917106), completed
**eight successful / two failed jobs**. All three Unix cores passed **81/81**,
all Packaging jobs passed, and Windows shard 1 passed **40/40**, including all
18 original controls. Windows shard 2 was **39/40**: the POSIX-permission unit
mock used Windows' real `signal` module, which has no `SIGKILL`. This was another
attributable **test fixture** defect, not a real supervisor failure or passing
result. The one-line correction supplies `SIGKILL` to the already-mocked POSIX
branch; the same two empty/live permission assertions remain. Both reviewers
reproduced old failure and corrected success with a Windows-like signal module,
then reran full gates. No implementation/model/deadline/assertion changed for that
fixture correction. Final review additionally strengthened explicit verified-cleanup
assertions for late, stalled-tree and normal-orphan regression results.

That attempt supplied real Windows evidence for the substantive native fix:
`duplicate` and `runtime-identity` observed **ActiveBefore=1, live=0, root exit=1,
ActiveAfter=0**, with verified clean teardown; the old count-only orphan decision
would reject those observations. Its slow lost-reply control reached the original
exact diagnostic in **65.528s**, with 100 checkpoints, 27 Wire children / 49 workers,
maximum Wire **0.3714s**, worker **1.0546s**, and cleanup **0.00873s**. All 18
controls retained zero expired Wire sessions and released handles/staging.
Actual macOS zombie checks passed. These partial successes do not replace the
still-required complete corrected-head Windows lifecycle suite or all-green CI.
The added total-case timing metric excludes synthetic post-case delay, separating
actual checker work from artificial regression scheduling.

## Fresh validation and delivery

The final gate-input manifest covers 406 files, excluding only this informative
handoff. Its path-sorted JSON SHA-256 is
`a0d011dcf88aec629759748be8b85e5afca8b86c573c71c1241f0805140a8414`.
Both reviewers checked every file and the complete set. Fresh final gates ran
**serially**, first invocation each on those frozen inputs:

- `nix develop .#quint -c ./scripts/check.sh --quint`: **81/81 suites OK**,
  zero failures; full exact-inventory audit passed. Includes all 18 original
  negative configurations, 16 portable watchdog child configurations, Unix
  lifecycle and permission-boundary checks, the queued-late-checkpoint control,
  13 native-audit JSON configurations, 14 native-Windows-branch API-stub controls,
  and four inventory/aggregate unit tests.
- Pip-enabled CPython 3.13 under `nix develop .#quint` ran
  `python -B tests/check_packaging.py --build-dir
  build/windows-ci-reliability-verified-packaging-check --log-dir
  build/windows-ci-reliability-verified-packaging-logs`: both wheel audits and isolated
  installed checks passed, including **94 porcelain cases, six smokes, 27 binding
  histories, 36 named-remote modes**, CLI/maintenance/native/CAS workflows and
  real-SDK S3 loopback **28/28 each** target arrangement. Core runtime dependencies
  remain empty and no watchdog/launcher helper is installed. Existing explicit
  opaque-fixture ancestry skips are not new passing evidence; no external
  AWS/IAM/TLS result is claimed.
- The actual slow late-fault control completed in **37.875s**, with **100/256**
  checkpoints, **27 Wire children / 49 workers**, no Wire/worker expiration, and
  its exact original `outcome_unknown` rejection. Actual case work excluding the
  synthetic post-case sleeps totaled **6.0143s**. Maximum Wire/session elapsed
  was **0.0556s**, worker elapsed **0.1744s**, Wire cleanup **0.00232s**; supervisor
  cleanup was **0.01215s**, verified clean. Captures were **20,014 stdout bytes /
  zero stderr**; the final mutation worker exited zero after observing its reaped
  adapter's intentional exit 7. These Linux timings are not Windows timings.
- Independent review covered runtime boundaries, every substantive fix, CI and
  protected status contexts. Both independently ran pinned TLC and adversarial
  process/inventory checks. All **694 local inline links / 42 documents**, shell
  syntax and `git diff --check` passed. The final manifest generator initially
  counted six owned egg-info outputs from the prior packaging run: all 412 entries
  remained byte-identical throughout the final gates. Removing those six outputs
  and correcting the source-only manifest left the same frozen 406-file source
  subset and exact set; no gate input/source byte was changed. Current-source
  native-branch API-stub Valgrind passed **28 allocations/frees, zero exit blocks
  and zero errors**; this is Linux stub memory evidence, not a Windows OS proof.
- A disposable detached worktree at preserved M3 head plus only this reliability
  patch configured **84 Unix suites**, audited both **42/42** slices, and passed
  seven focused suites: native tag replay, all **32 filesystem + 36 restricted-SSH**
  tag workflow cases, tag smoke, watchdog, native Windows API-stub controls,
  inventory and all 18 controls. The platform fixes were included in this fresh
  assessment. Its expected Windows registration is 83 suites (the existing
  Unix-only wrapper is absent), but Windows itself was not locally emulated. This
  is integration assessment, not a full M3 gate or M3 delivery.

Earlier pre-final 80-suite gates also passed; later review strengthened normal
failure exit-code checking, preserved the required Windows status through the
aggregate, isolated hosted-attempt artifacts and corrected the new platform
supervisor defects above, so the complete frozen gate above was rerun fresh. Development model
syntax/setup failures and unpinned checks are disclosed above; none counts as
passing final evidence. Temporary logs include
`/tmp/dml-reliability-verified-final-quint.log`,
`/tmp/dml-reliability-verified-final-packaging.log`,
`/tmp/dml-reliability-liaison-platform-model/` and
`/tmp/dml-ci-reliability-platform-m3-focused.log`; build/temp paths are disposable.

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

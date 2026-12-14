# Incremental sync milestone 2 validation

## Authority boundary

This is an informative evidence/review record. [Incremental sync](spec/incremental-sync.md)
owns behavior; [native transfer](spec/transfer.md#native-incremental-inventory-and-receipt-isolation)
owns the C API; [validation policy](validation-policy.md) owns the gate.

This records earlier milestones, not fresh evidence for later legacy removal or
receipt-format cleanup. DMLB/M1 APIs mentioned below have since been removed.
Receipt profile numbers below describe the original measurements; the current
native receipt format accepts only [DMLP version 1](spec/repository.md#push-receipt-metadata).
Current entry points are described in the [as-built map](spec/README.md).
All CAS measurements/commands below are historical, including the adapter
follow-up: M04 replaces manifest caches, per-record objects/readback, retained
receipt closures and all-published HEAD preflight with [packed CAS](spec/cas.md).
They are not current request budgets or executable reproduction commands.
See [current installed tests](../tests/README.md#incremental-repository-sync).

## Scope and independent review

Implemented additively from fresh `origin/master` **1f8d1bb** in an isolated
worktree outside `build/`. The launching `authenticated-ssh-transfer` checkout,
its uncommitted design decisions and the historical S3 branch were not changed.
Legacy DMLB and M1 exact-stream behavior, native parser/spill/atomic transaction
boundaries and receipt profiles 1/2 remain separate.

Both peers independently reviewed the design/models, implementation, native API,
binding, application rules, final installed consumers, contracts and raw evidence.
Review found and resolved:

- Ordinary getters could allocate over-limit native records/dependencies before
  inventory size checking. The new bounded read-snapshot frame exporter validates
  one record before copying and does not recursively read its dependencies.
- Global S3 candidate uploads could recreate a missing previously published key
  before old-history validation. Preflight now checks **all heads and retained
  receipt manifests**, with disk-backed typed-identity dedup, before any PUT.
- Complete native receiver reuse could conceal damaged selected S3 source data.
  Fetch now checksum/size-checks every selected source frame before local publish.
- A filesystem fetch with an inapplicable manifest-cache option created state
  before rejecting. It now rejects before state creation.

The all-published S3 control scan and its linear processing/HEAD cost were
explicitly accepted instead of adding a publication registry. It promises
missing-only **record payload**, not sublinear control or constant memory/RSS.

## Design and gate

Before behavior implementation, the pair built and independently checked finite
Quint/TLC inventory, verified materialization, native GC/read-snapshot, corruption,
restart, stale guard, namespace, receipt and source-verification models. Final
common model: **10,550,130 generated / 2,213,152 distinct states**, all **10
invariants** and **15 observations**. S3 all-publication preflight/CAS supplement:
**790 / 297**, all **7 invariants** and **7 observations**. Negative controls
incorrectly trusting availability/previous probes, repairing old history,
uploading before preflight or omitting selected-source checks produce
counterexamples. These finite checks assume strong checked identity, native
atomicity, authenticated endpoints, and trusted immutable retained S3 storage;
they do not prove parsing, maxima, cryptography, malicious-service behavior or
liveness. Model supplements were rechecked before adopting the stronger predicates.

Final `nix develop .#quint -c scripts/check.sh --quint`: **54/54 passed** on Linux
ARM64. New suites cover single-C-call bounded frame export/profile-3 receipt
replay, native boundary/GC/corruption cases, separate process filesystem workflows,
adversarial manifest/SSH inventory framing, and 14 conditional/checksum S3
workflow cases. Existing M1, legacy transfer, native fault/spill/map-full rollback,
old-reader isolation, interpreter and application suites also passed.

Native incremental boundary Valgrind: **0 errors, 0 leaks, 425 allocations/frees**.
An installed public-header/static-archive C consumer checked typed frame export,
profile-3 complete import/lookup, profile-2 collision and historical lookup after
ref release/GC. The final public wheel was separately installed with Boto3
1.44.18/Botocore 1.44.18. Its 17-history public Python boundary replay passed.
An attempt to run private core histories directly against the public module
failed on the private status-result convention, then on its non-public integrity
operation; neither attempt is counted as passing. The installed public C consumer
and application consumers exercise the new public APIs, while the complete native
history remains covered by the passing gate.

## Installed large consumers and actual bodies

The measurements in this section are the original M2 evidence, before executable
adapters replaced the in-process S3 endpoint. See the [adapter follow-up](#installed-adapter-follow-up)
for the repaired current harness and its separately installed adapter boundary.

`tests/smoke_incremental_sync.py` ran against the **installed** package on
filesystem, real restricted private OpenSSH, and actual Boto3 SigV4 over a
conditional/checksum loopback HTTP store. Dummy credentials and an explicit SDK
egress guard were used; there were no real AWS requests.

Each initial selected closure was **75,500,636 DMLL bytes / 45 typed frames /
9 commits**, with two parent branches. Legacy DMLB correctly refused it above
64 MiB. A changed 1024-byte value plus another commit produced **75,502,088 bytes /
51 frames**: 45 shared frames and **6 new frames totaling 1452 bytes**. Every
parent and payload length/SHA-256 was independently read through the public
binding after reopen.

| Changed operation | Record bodies sent | Record bodies received | Unchanged historical record bodies |
| --- | ---: | ---: | ---: |
| Filesystem push | 1452 | 0 | **0** |
| Filesystem fetch | 0 | 1452 | **0** |
| Restricted SSH push | 1452 | 0 | **0** |
| Restricted SSH fetch | 0 | 1452 | **0** |
| S3 push | 1452 | 1452 new-record verification readback | **0** |
| S3 fetch | 0 | 1452 | **0** |

Initial push sent **75,500,604 frame bytes** on every backend; S3 independently
GET-read back those same bytes. First interrupted fetch received **75,500,668
frame bytes** including a deliberate corrupt-completion repair/reacquisition of
one 64-byte frame. These actual body counts are not inferred from PUT count.
FS/SSH counters wrap the actual frame read/write streams; S3 counts HTTP body
bytes at the loopback server, including hidden scratch-validation GETs and SDK
readbacks. SDK preliminary local reads are not mistaken for wire bytes.

The changed push fixture has **two heads and three receipts** sharing the old
closure. The focused Quint fixture independently verifies per-preflight dedup:
5 old records plus one manifest produce exactly **6 distinct HEADs, zero duplicate
HEADs**, despite those multiple metadata pointers. Installed whole-operation
counts below also include candidate/final validation and source checks:

| S3 operation | GET / HEAD / PUT | Distinct HEAD keys | Total bodies sent / received |
| --- | ---: | ---: | ---: |
| Changed push, explicit warm manifest cache | 11 / 197 / 8 | 53 | 9179 / 14286 |
| Changed fetch, fresh state/native reuse | 10 / 52 / 0 | 52 | 0 / 13781 |
| Same-tip publication, default cold control | 5 / 210 / 1 | 53 | 2750 / 14010 |
| Same-tip publication, explicit warm cache | 4 / 210 / 1 | 53 | 3209 / 11000 |

Changed push includes **5426 manifest bytes each direction**, **2301 metadata
bytes sent / 7408 received**, and the 1452 new record bytes each direction.
Changed fetch receives 5426 manifest + 6903 metadata + 1452 record bytes.
Cold same-tip downloads the **4806-byte historical manifest**; a fresh-state warm
operation using `--manifest-cache PATH` downloads **zero unchanged manifest
bytes**. Their metadata sizes differ because accepted receipts accumulate; the
reported totals are actual observations, not a normalized benchmark.

A deliberately cold **divergent rejected push** lacks local old payload. It
receives **75,503,412 record bytes**, including 1356 new-record readback bytes plus
75,502,056 old-frame bytes, and **75,523,894 total response-body bytes**. It makes
61 GET / 124 HEAD / 6 PUT calls and leaves metadata unchanged. This is explicitly
**not** a missing-only/fast-forward result. Control and validation cost is linear
in relevant published inventory; no listing, remote GC or cleanup is hidden.

## Safety and recovery evidence

- Pause/new-process resume after source retirement; no early head/tracking refs.
  Native external cache is deleted before changed push, and old fetch payload
  state is deleted before changed fetch, proving real native-record reuse.
- Fresh-process fetch retains its original captured selection after source-head
  movement. Damaged local completions reject, then explicit fixture repair permits
  reacquisition. Source missing/corrupt shared frames reject even with complete
  reusable native receiver bytes: zero record GET/PUT and no tracking change.
- Lying/stale inventory, missing/corrupt staging after probing, typed-manifest
  disagreement, thin closure despite native availability, second-parent ancestry,
  divergent/stale guards, wrong capabilities/profiles and cache applicability.
- Native old-reader frame export survives a committed GC writer; completed files
  survive read-snapshot close. Oversized own records reject before copying;
  oversized/missing children are not recursively traversed by record-local export.
  Corrupt own content IDs reject. Final import still validates full closure and
  cannot repair missing/damaged old native history.
- Missing/corrupt S3 old pieces, damage under another head, or missing receipt-only
  historical manifests reject **before every PUT**, without repair or receipt.
  Wrong/missing service checksum/size rejects. All protected histories remain
  immutable/retained by protocol; arbitrary post-check admin deletion is outside
  the existing trust boundary. Metadata CAS is not a cross-object transaction.
- Lost durable-piece ACK resumes without reuploading completed bytes. Lost final
  SSH/S3 ACK reports `outcome_unknown`; only explicit exact lookup acknowledges it.
  Concurrent unrelated S3 metadata publication loses one captured CAS without
  hidden retry and preserves the winning heads/receipts.
- Fetch never moves an existing local head. Offline public-core inspect/apply works
  without an endpoint. Historical lookup/retry after source/payload removal and
  native head movement/GC remains read-only; S3 uses metadata GETs only, no HEADs.
  Fixture-owned S3 payload removal for this test is not a remote GC feature.

## Resources, reproduction and preserved evidence

Final changed filesystem push/fetch VmHWM was **140,508 / 141,028 KiB**, with
Python traced peaks **2,447,243 / 2,454,889 bytes**. SSH client changed push was
**23,816 KiB**; changed fetch **140,892 KiB**. S3 changed push/fetch was
**183,164 / 207,124 KiB**, including SDK imports, native mapped pages and scratch
validation; Python traced peaks were **32,506,959 / 31,946,958 bytes**.
These are observations, **not constant-total-RSS or below-payload memory claims**.

Frame/control buffers remain bounded; source/destination mapped pages, SDK/native
allocators and LMDB spill bookkeeping are separate. Native/scratch map capacities
are explicit; manifests, capture/assembly spools, SQLite dedup, global pieces,
manifest cache and receipts grow with their described inventories. Multiple disk
copies can coexist during validation. There is no automatic growth, expiry or
unrelated cleanup. The unchanged pinned LMDB spill adapter must be re-reviewed
on upgrade. Max-count/1-TiB, Windows/32-bit large data and production concurrency
were not measured.

Reproduction commands are in [tests/README.md](../tests/README.md#incremental-repository-sync).
Raw evidence is preserved outside disposable `build/` at:

```text
/home/micha.linux/dml-evidence/incremental-sync-20261203/
```

Key artifacts: `final-gate.log`, `install-final.log`, `large-final/` and its
`summary.json`/`s3-wire.json`, `large-final.log`, `s3-observations.json`,
`s3-evidence.log`, `independent/{model-final,model-s3-final,model-old-repair}/`,
`tlc/` positive/negative logs, `independent/{native,s3,valgrind}.log`,
`c-installed.log`, `installed-consumer.c`, `c-install/`, and
`installed-python-replay.log`. Earlier failed fixture/invocation attempts remain
preserved and are not counted as passing. Required hosted CI and merge results
belong to the final PR commit, not these local checks.

No real AWS/IAM/TLS/provisioning/credentials, remote GC, named remotes, artifact
management, scale-example expansion, merge/force/delete/multi-ref or automatic
unrelated cleanup was added or claimed by that milestone.

## Installed adapter follow-up

The former incremental consumer patched Boto3 in its own process; after executable
adapters were introduced, that patch could not reach the adapter child. The
current harness instead places a test-only wrapper on PATH and imports the
installed adapter with the interpreter from its console-script shebang. The
shared `tests/s3_loopback_support.py` owns loopback signing/checksum verification,
conditional-store faults, race-free per-request body observations and deterministic
HEAD overlap. Neither installed package has endpoint or fault-injection hooks.
The main wheel still has no third-party runtime dependencies.

The independent `tests/smoke_cli_loopback.py` exercises named remotes through the
installed `dml` console script. Its SSH endpoint is real restricted OpenSSH running
installed `dml serve`, with a test-only byte relay for wire counts and deliberate
reply loss. Its S3 endpoint is the real installed adapter/SDK, not an in-process
consumer patch. This fixture uses 64-KiB values; the separate incremental consumer
retains the default 75-MiB case and its 1452-byte changed-record assertions.

Both peers cross-reviewed the fixture, wrapper, CLI, substantive race/signature
fixes and final evidence. The final Linux/aarch64
`nix develop .#quint -c ./scripts/check.sh --quint` gate passed **60/60**, including
five stdlib helper regressions; standalone adapter checks passed **13/13**.

Final Linux/aarch64 CPython 3.13 wheels were installed in two fresh external venvs:
A had only `daggerml`, no `Requires-Dist` and no Boto3; B had only the adapter and
its Boto3 1.44.19 dependencies, with no `daggerml`. B's actual long, space-containing
path forced pip's shell console-script trampoline. All installed runs started
outside the checkout with `PYTHONPATH` unset and used that selected adapter.

The default large incremental consumer passed filesystem, real OpenSSH and S3:
**75,500,636 bytes / 45 frames**, then **75,502,088 bytes / 51 frames**, with
**1452 changed frame bytes** sent on push and received on fetch, zero unchanged
frame bodies, and S3's additional 1452-byte new-piece verification readback.
Existing no-repair, lost-piece/final-ACK, unrelated CAS and cold/warm cache
assertions passed unchanged. The CLI separately passed 27 SSH and 47 loopback S3
commands plus its unexpected-command SSH negative. Actual gated HTTP HEAD peaks
were **8 / 16 / 32 / 1**, including the default worker count; child stderr was
empty on success, including no connection-pool warnings.

A supplementary Floci run passed 22 positive CLI commands against an externally
managed local Docker endpoint (`floci/floci`, image digest
`sha256:8e4febf54c41f18b68d7970e81143fea68ed5f50c54688fae0f23a122587a7b5`).
This checks that local service's positive storage interoperability only; it does
not establish its signature enforcement, body counts, concurrency or injected
fault behavior. The deterministic fixture remains the negative/fault authority.

Reproduction, split-venv setup and exact scenario scope are maintained in
[tests/README.md](../tests/README.md#installed-named-remote-cli-loopbacks-opt-in).
Raw logs, final wheels/checksums, isolation checks, wrapper audits and per-backend
summaries are preserved outside `build/` in
`/home/micha.linux/dml-evidence/remotes-loopback-item1/`. Earlier failed fixture
attempts are retained and are not counted as passing. The original M2 numerical
tables above remain historical measurements, not inferred results for current
CLI commands or a different SDK/service. This follow-up does not change the
wire/storage contract, add a black-box adapter conformance suite, or claim real
AWS/IAM/TLS, production concurrency or new platform coverage.

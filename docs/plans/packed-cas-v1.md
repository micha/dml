# Epic: native packed CAS remotes v1

Status: **Completed delivery record, M00–M06**. Planning baseline: `afa0e03`.
This post-M30 successor to [native-core-v1](native-core-v1.md) replaces that
epic's completed per-record CAS baseline. Acceptance evidence is reported against
its actual tested commit, not implied by this historical plan.

## Authority boundary

This document owns scope, dependencies and acceptance gates for M00–M06.
[Architecture](packed-cas-v1/architecture.md) preserves the frozen target C,
JSON, binary, wire and ownership design; [handoffs](packed-cas-v1/handoffs.md)
preserves bounded implementation packets. These are historical assignments, not
competing current contracts. The [as-built map](../spec/README.md) owns implemented
behavior, especially [packed CAS](../spec/cas.md), [transfer](../spec/transfer.md)
and [synchronization](../spec/sync.md). M00 itself changed no runtime contract. Follow the [documentation guidelines](../documentation-guidelines.md)
and [validation policy](../validation-policy.md).

## Completion ledger

| Packet | Completion commit |
| --- | --- |
| M00 design freeze and finite model | `14b4dd6` |
| M01 caller-transaction DMLF import | `5b65e35` |
| M02 private DMLK codec and verified cache | `000776e` |
| M03 additive range transport | `0b8c606` |
| M04 atomic packed cutover | `d203e4e` |
| M05 online native repack | `e1439ea` |
| M06 documentation and independent acceptance | This reconciliation; exact final SHA and gate results are in the completion report. |

## Outcome and exclusions

Replace `dml-cas-typed-refs-v1` outright with `dml-cas-packed-v1`: no dual reader,
migration, fallback, old layout coexistence or legacy CLI aliases. Keep filesystem
and restricted-SSH repository protocols unchanged. Native libdml owns DMLF/DMLK,
compression, verified index caching, metadata, delta traversal, publication,
repack and GC. Python owns host I/O, conversion and presentation; the standalone
S3 adapter remains SDK/I/O-only and independent of daggerml/libdml. The core wheel
has zero runtime dependencies and zero `sqlite3` imports.

The target preserves original semantic guards, atomic typed multi-ref changes,
create-only tags, guarded force, exact historical receipts, clean-close ACK and
post-ACK local tracking CAS. Packed receipts retain **no** objects. Online repack
never deletes remote objects. Explicit GC requires all users stopped. These are
not guarantees for hostile bucket writers, real AWS/IAM/TLS, or a check/delete
race without the operator's quiescence promise.

## Dependency and acceptance table

| ID | Deliverable | Dependencies | Acceptance gate |
| --- | --- | --- | --- |
| M00 | Freeze this plan, exact architecture and six handoffs; finite concurrent safety model | Post-M30 baseline `afa0e03` | Independent path/symbol/link/authority review; Quint 0.33.1 typecheck; exhaustive TLC `safety` with zero violations and zero queued states; six genuine invariant-failing mutations; no runtime or `docs/spec/` edits; clean commit |
| M01 | Caller-transaction DMLF delta import | M00 completion SHA | Direct/fault C tests, one-C-call replay, installed C and binding/packaging evidence; owning transfer/Python contracts |
| M02 | Private pinned miniz, native DMLK/index/cache codec, compact cache exclusion | M01 | Independent Python zlib interoperability, malformed/zip-bomb/fault/resource tests, Valgrind, installed notice/symbol/pkg-config audits |
| M03 | Additive range I/O protocol and real SDK loopback | M00; serialize shared build/endpoint files with M02 | Full and ranged GET positive/negative/fault conformance; repository protocol unchanged; old per-record runtime still passes until M04 |
| M04 | Atomic packed metadata/intent/driver/admin/GC cutover and thin consumers | M01, M02, M03 | No old-layout production reader/writer; native single/batch/tags/force/delta/recovery/GC replay, installed C, SDK request counts, packaging and full gate |
| M05 | Native online repack, porcelain and CLI | M04 | Reader survives old snapshot; original-ETag conflict/no delete/no refs or receipt changes; fault/resource/installed/CLI checks |
| M06 | Final contract/diagram/walkthrough reconciliation and independent acceptance | M01–M05 | Full `scripts/check.sh --quint`, `tests/check_packaging.py`, installed C, strict GCC/Clang, Valgrind and final model recheck on one frozen revision |

M02 and M03 are prerequisites, not transitional packed engines. Serialize edits
to `include/dml/cas.h`, `src/endpoint.c`, bindings, Meson and packaging inventories.
Record each prerequisite's actual completion SHA in the successor report; the
baseline is not evidence that a prerequisite has shipped.

## Common implementation completion gate

Each packet requires positive, negative, injected-failure and bounded-resource
evidence, an independent teammate review and recheck of substantive fixes.
Keep replay runners observational and one C API call per core step; application
workflows remain separate. Fault hooks stay out of installed libdml. New public
services grow `tests/check_installed_c.py`; binding/install changes update
`tests/check_packaging.py` and `tests/packaging_audit.py` immediately, not in M06.
Run `scripts/check.sh --quint` on final implementation sources and applicable
packaging/installed checks. Report unavailable Windows/macOS/real-cloud coverage
as unverified, not passing. No automatic map growth or Python-semantic fallback.

M00's mandatory gate is design verification, not implementation replay. A full
runtime gate is optional for this docs/model-only milestone; record actual gate
runs separately from this plan. TLC is a design check, not newly added CI policy.

## Handoff discipline

Start with the named [packet](packed-cas-v1/handoffs.md), frozen architecture and
exact prerequisite SHAs. Read only its file list plus directly required headers.
Do not reload the complete native-core epic or implement adjacent milestones.
A discovered mismatch requires an explicit architecture correction and model
recheck where behavioral; do not silently choose a new API, bound or format.
M06 removes documentary residue, not replaced implementations postponed by an
earlier milestone.

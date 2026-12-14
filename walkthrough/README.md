# Python walkthrough

Learn the public `daggerml` API by creating temporary repositories, authoring DAGs,
and synchronizing explicitly selected snapshots. Each Python block runs independently
with the [Python binding installed](../README.md#install-the-python-binding).

These lessons are informative; the [local Python porcelain specification](../docs/spec/python.md#local-python-porcelain)
is authoritative.

1. [Repositories, Branches, and DAGs](01-repositories-and-dags.md) — open repositories, publish results, and inspect bindings.
2. [Datums, Lossless Collections, and Provenance](02-datums-and-collections.md) — store exact values and retain Node dependencies.
3. [Error Values, Failed DAGs, and Durable WIP](03-errors-and-wip.md) — distinguish error data from failed results and inspect unfinished work.
4. [Branches, Commits, and Tags](04-branches-commits-and-tags.md) — select snapshots, compose DAGs, and name releases.
5. [Guarded Local Merging](05-local-merging.md) — fast-forward or merge whole DAG entries with explicit conflict policy.
6. [Remotes and Options](06-remotes-and-options.md) — save typed targets and select remote refs without contacting them.
7. [Sync and Tracking](07-sync-and-tracking.md) — push, fetch, pull, and inspect local tracking snapshots.
8. [Sync Recovery and Errors](08-sync-recovery-and-errors.md) — resume sealed operations and interpret typed failures.
9. [Atomic Batches and Guarded Force](09-batches-and-force.md) — publish mixed refs atomically and replace a diverged head under its tracking lease.
10. [Maintenance and Caller State](10-maintenance-and-state.md) — inspect frozen reports, distinguish online packed repack from quiescent default/deep GC, and explicitly clean staging, receipts and saved operations.

Lessons use temporary filesystem endpoints for executable examples. The CAS
notes explain `pack_cache`, nonretaining receipts and the separate S3 routine/GC
permission boundary; they do not require a cloud account or establish AWS/IAM/TLS
coverage. All Python blocks are independent and use the installed wheel, not
imports from the checkout.

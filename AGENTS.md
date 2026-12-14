# Agent Guide

## Validation

Follow the [validation policy](docs/validation-policy.md). The final gate is
`scripts/check.sh --quint`; without `--quint`, the script only builds the C core.
See the [README](README.md#build-and-validation) for setup.

Keep core replay to one C API call per step and application behavior in separate
workflow specs. Replay runners report observations; Quint decides whether they
satisfy the contract. Keep fault-injection state out of the installed library.
The historical [Python-to-Quint port ledger](docs/archive/python-to-quint-port.md)
records the completed migration of former Python checks; the current gate is
owned by the validation policy.

## Documentation

Read the [documentation guidelines](docs/documentation-guidelines.md) before
editing docs. Update the owning [as-built contract](docs/spec/README.md#concept-ownership)
when implemented behavior changes, and the [LMDB diagram](docs/lmdb-entity-diagram.html)
when its depicted storage or boundaries change.

## Build outputs

Treat `build/` as disposable and keep temporary Git worktrees outside it. Preserve
experiment evidence separately; see `git show archive/experiments:experiments/README.md`.

## Local virtual environments

Treat `.venv/` as a user-managed environment for manual testing,
not a project build or validation dependency. Its installed packages
and CLI may be stale. Do not modify or reinstall anything there
unless explicitly requested. Use the current checkout and project
build outputs when inspecting or validating behavior.

## Worktrees

Check out worktrees into the `worktrees` dir, at `worktrees/<owner>/<repository>`.

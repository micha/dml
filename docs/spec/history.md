# Bounded native history

Status: implemented read-only history service in `dml/history.h`, linked into
`libdml`.

## Authority boundary

This document owns native history traversal, cursor/results, service diagnostics
and resource bounds. [Repository transactions](repository.md) own snapshots and
storage; [commit objects](objects.md) own packed fields and parent order.
[Python maintenance](python.md#maintenance-and-history) and the
[CLI](cli.md#history-and-object-inspection) own host options and presentation.

## Snapshot and copied rows

`dml_history_open(read_txn, root, options, &cursor, &error)` MUST receive a live
caller-owned **read** transaction and explicit options. The caller MUST keep that
snapshot live on its creating thread until `dml_history_close(&cursor, &error)`; the
service never begins or ends the repository transaction. Root ID and options are
copied. Opening allocates scratch but does not dereference the root.

`options.mode` is `DML_HISTORY_FIRST_PARENT` or `DML_HISTORY_ALL_PARENTS`.
`options.limit` is zero, a finite value up to `DML_HISTORY_MAX_COUNT`, or
`DML_HISTORY_NO_LIMIT` (`UINT64_MAX`). Zero MUST return no rows and MUST NOT read
the root. The service MUST NOT pin objects, write repository data or change refs.

`dml_history_next(cursor, &row, &state, &error)` returns one of:

- `DML_HISTORY_ROW`: copied commit ID, Tree ID and **all** ordered parent IDs,
  including parents not selected by first-parent traversal.
- `DML_HISTORY_END`: selected traversal exhausted.
- `DML_HISTORY_LIMIT`: requested row limit reached. This check precedes pending
  work and parent expansion; even a limit equal to the complete closure size
  reports `LIMIT`, not a claim that unvisited history was validated.

Terminal states are repeatable and release scratch immediately. Each row owns its
parent array and survives cursor, transaction and repository close. Release it
with `dml_history_row_free(&row)`, which zeroes the row. Checked close is null-safe,
idempotent, nulls the cursor slot and releases only service-owned resources. It
reports filesystem cleanup refusal as `resource_error` while still closing all
handles and freeing memory.

The output cursor slot MUST initially be null; each row MUST be fully zeroed.
Required pointers MUST be non-null. Output, state, error and input storage MUST
not overlap each other or opaque handle storage. Invalid local arguments leave
outputs unchanged and do not advance the cursor; existing owned results MUST be
freed explicitly, never silently overwritten. With valid initially empty output
storage, failures leave it empty. Optional error storage is not modified when it
aliases another operand. Invalid/freed opaque pointers remain caller misuse.

## Traversal and integrity scope

Traversal is iterative depth-first preorder in packed parent order. First-parent
mode follows only the first parent; all-parent mode visits shared ancestors once.
An edge back into the active DFS path is an integrity error. Deduplication MUST
NOT suppress a visited active-path cycle.

Only visited commit records are validated, including their packed structure and
content identity. Reading a row copies parent IDs but MUST NOT dereference parent
or Tree targets. Reaching a finite limit MUST NOT read or claim validity of any
unvisited ancestor. This service is not a complete object-closure integrity scan.

## Service errors

`dml/service.h` defines shared `dml_service_code` and `dml_service_error`; it does
not extend the core-only `dml_status` enum. Errors carry service `code`, exact core
`cause`, native diagnostic code, stage and detail. Secondary `cleanup_native_code` and
`cleanup_detail` report cleanup refusal separately, without replacing a primary
traversal failure. History uses:

| Service code | Meaning |
| --- | --- |
| `invalid_argument` | Invalid pointers, aliases, dirty outputs, transaction mode or parent mode. |
| `invalid_bounds` | Finite limit or visited count/edge/pending/byte ceiling exceeded. |
| `not_found` | The requested root is missing. |
| `integrity_error` | A reached ancestor is missing, a visited commit is corrupt or exceeds the 16-MiB record ceiling, or a visited cycle exists. Missing ancestors retain core cause `DML_NOT_FOUND`. |
| `resource_error` | Allocation, scratch initialization/access, map, cursor or filesystem failure; map exhaustion retains `DML_MAP_FULL`. |
| `core_error` | Other core failures, retaining their exact status. |

Traversal failures release scratch, leave the current row/state unchanged and are
repeatable with the same diagnostic, including secondary cleanup diagnostics.
Earlier copied rows remain valid. An OS refusal to remove an owned artifact can
leave that private directory: terminal cleanup failure is a `resource_error`, and
cleanup after a traversal failure preserves that original error with separate
cleanup diagnostics. Checked close reports its cleanup error but still nulls the
handle. Close does not claim filesystem rollback or remove unrelated entries.
Implicit host finalization cannot return errors and is necessarily best-effort;
callers requiring a cleanup result MUST close explicitly.

## Resource and temporary-storage bounds

Visited/active states and pending DFS tasks use a newly created private ephemeral
LMDB index, **never the repository environment**. Its private commit-graph helper
is independent of the streaming cursor and is reusable by later native services.
No repository schema, key family, retention root or third-party runtime dependency
changes. Windows links the system `advapi32` library for private scratch ACLs;
Windows/macOS runtime behavior remains unverified by Linux-only validation.

The service bounds visited commits, traversed parent edges and pending tasks to
16,777,216 each, individual commit records to 16 MiB, and total visited commit
bytes to 1 TiB. In-process service state is fixed-size apart from one copied row
and bounded packed-record validation workspace; traversal depth/width does not
create an in-memory visited set or recursive call stack. Callers own any rows
they retain, so materializing a complete Python tuple uses memory proportional
to that requested report.

Scratch map capacity is 256 MiB on Windows or 32-bit platforms and 8 GiB on
64-bit POSIX. This is a virtual-address ceiling, not a resident-memory promise or
a guaranteed reachable row count. Scratch never auto-grows or falls back to an
unbounded in-memory walk. The exclusive temporary directory is created outside
the repository using the system temporary location, with owner-only permissions.
On POSIX, the helper resolves only this newly created default private directory
before passing its descendants to no-follow services, so system temporary aliases
such as macOS `/var` and `/tmp` work. Explicit caller-supplied scratch parents are
not resolved and retain the receiving service's no-follow checks.
Cleanup removes only the owned index and directory. Test-only allocation, LMDB
and reduced-bound hooks are compiled into separate test objects, never `libdml`.

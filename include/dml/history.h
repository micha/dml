#ifndef DML_HISTORY_H
#define DML_HISTORY_H

#include "dml/repo.h"
#include "dml/service.h"

#define DML_HISTORY_NO_LIMIT UINT64_MAX
#define DML_HISTORY_MAX_COUNT UINT64_C(16777216)
#define DML_HISTORY_MAX_RECORD (16u * 1024u * 1024u)

typedef enum {
  DML_HISTORY_FIRST_PARENT = 0,
  DML_HISTORY_ALL_PARENTS = 1
} dml_history_mode;
typedef struct {
  dml_history_mode mode;
  uint64_t limit; /* 0 yields nothing; NO_LIMIT walks to exhaustion. */
} dml_history_options;
typedef enum {
  DML_HISTORY_ROW = 0,
  DML_HISTORY_END,
  DML_HISTORY_LIMIT
} dml_history_state;
typedef struct {
  dml_object_id id, tree;
  dml_object_id *parents; /* All ordered parents, even in first-parent mode. */
  size_t parent_count;
} dml_history_row;
typedef struct dml_history_cursor dml_history_cursor;

/* Requires explicit options and a caller-owned READ transaction which must
 * remain live, on its creating thread, until close. Never starts/ends that
 * transaction, pins objects or writes repository data. Copies options/root.
 * *out must be NULL; failure leaves it NULL. Does not read the root yet.
 * Scratch uses a new private system-temporary directory, bounded to 8 GiB on
 * 64-bit POSIX or 256 MiB on Windows/32-bit. No fallback or automatic growth.
 * Inputs, output slot and optional error must be separate nonoverlapping objects.
 */
dml_service_code dml_history_open(dml_txn *txn, const dml_object_id *root,
    const dml_history_options *options, dml_history_cursor **out,
    dml_service_error *error);
/* Iterative DFS preorder, packed parent order, each commit once; active-path
 * cycles reject. Validates only visited commits, not trees or other objects.
 * The row must be fully zeroed; state is required. ROW returns owned copies,
 * released by row_free, which survive cursor/transaction/repository close.
 * END means the selected traversal is exhausted; LIMIT is conservative and
 * precedes any further ancestor access, even when the last row was a leaf.
 * Zero limit accesses no root. Both terminal states are repeatable. On failure
 * outputs are unchanged, scratch is closed, and the same failure is repeatable.
 * Invalid local output arguments do not advance or poison the cursor.
 * All outputs/error must be separate from each other and cursor state.
 * Malformed/oversized stored commits are integrity errors with the exact core
 * cause. Explicit option/count/edge/total-byte ceilings return invalid_bounds;
 * scratch and allocation failures return resource_error with a core cause.
 * Resource ceilings: 16 MiB per commit, MAX_COUNT visited commits and traversed
 * parent edges, MAX_COUNT pending tasks, and 1 TiB total visited commit bytes.
 * Resident service state is constant except one copied row (at most 16 MiB)
 * and bounded record-validation workspace; scratch bookkeeping is disk-backed.
 */
dml_service_code dml_history_next(dml_history_cursor *cursor,
    dml_history_row *row, dml_history_state *state, dml_service_error *error);
void dml_history_row_free(dml_history_row *row);
/* Null-safe and idempotent. Releases owned scratch only, never the transaction,
 * and nulls the cursor even on cleanup failure. Such failure returns resource_error
 * and records secondary cleanup diagnostics; only owned artifacts can remain.
 * Error storage must be separate from the handle, slot and borrowed snapshot.
 */
dml_service_code dml_history_close(dml_history_cursor **cursor, dml_service_error *error);

#endif

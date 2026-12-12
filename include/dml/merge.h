#ifndef DML_MERGE_H
#define DML_MERGE_H

#include "dml/repo.h"
#include "dml/service.h"

#define DML_MERGE_MAX_COUNT UINT64_C(16777216)
#define DML_MERGE_MAX_BASES 256u
#define DML_MERGE_MAX_RECORD (16u * 1024u * 1024u)

typedef struct { bool ff_only, strict; } dml_merge_options;
typedef enum { DML_MERGE_NOOP = 0, DML_MERGE_FAST_FORWARD, DML_MERGE_MERGED } dml_merge_outcome;
typedef struct {
  dml_merge_outcome outcome;
  dml_object_id old, new;
  dml_object_id *parents, *bases;
  size_t parent_count, base_count;
} dml_merge_result;
typedef struct dml_merge_plan dml_merge_plan;

/* Analyze fixed tips without repository mutation in a caller READ or unpoisoned
 * WRITE transaction. Requires HEAD/INDEX, a present original expected guard,
 * explicit options and an empty output slot. Ours is expected->id. Checks local
 * shapes, stored guard shape and original guard before dereferencing either tip.
 * Validates the complete union commit closure (cycles included), and tip direct
 * references even on no-op. Divergence uses genuine lowest common ancestors;
 * strict requires exactly one base and rejects conflicting per-name DAG edits;
 * otherwise ours wins conflicting edits, with theirs selected only when ours
 * equals every base (unrelated histories overlay ours over theirs).
 * Plans copy all names, guards, options, bases, records and result IDs; they
 * retain no transaction/repository or scratch resources and survive their close.
 * Bounds: MAX_COUNT nodes, edges, active depth and pending tasks, 1 TiB visited
 * commit bytes, MAX_RECORD per record/merged tree and MAX_BASES genuine LCAs.
 * Disk-backed private scratch: 8 GiB 64-bit POSIX, 256 MiB Windows/32-bit;
 * no automatic growth. Explicit ceilings return INVALID_BOUNDS, allocation/
 * scratch failures RESOURCE_ERROR, damaged required objects INTEGRITY_ERROR,
 * stale guards CONFLICT, and rejected ff/strict policy UNSUPPORTED_PROFILE
 * (stage merge.policy). Exact core causes are retained.
 * All input/output/error objects and input byte spans must be nonoverlapping.
 * Outputs must be empty and remain unchanged on failure. Analysis never poisons.
 */
dml_service_code dml_merge_plan_create(dml_txn *txn, dml_ref_kind kind,
    dml_bytes name, const dml_ref_expected *expected, const dml_object_id *theirs,
    const dml_merge_options *options, dml_merge_plan **out, dml_service_error *error);
/* Copies an owned result; out must be fully zeroed, with separate error storage. */
dml_service_code dml_merge_plan_get(const dml_merge_plan *plan,
    dml_merge_result *out, dml_service_error *error);
/* Requires a caller writer. Rechecks the original typed guard before any target
 * or ancestry access, revalidates the fixed closures and direct targets, then
 * applies the copied plan through the M02 guarded ref primitive. No nested
 * writer, commit, retry, guard refresh or I/O outside private scratch. No-op
 * still validates guards and targets. Success is provisional until caller commit.
 * Every failure with a valid writer poisons it; no partial result is returned.
 */
dml_service_code dml_merge_apply(dml_txn *txn, const dml_merge_plan *plan,
    dml_merge_result *out, dml_service_error *error);
void dml_merge_result_free(dml_merge_result *result);
void dml_merge_plan_free(dml_merge_plan *plan);

#endif

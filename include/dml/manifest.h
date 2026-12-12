#ifndef DML_MANIFEST_H
#define DML_MANIFEST_H

#include "dml/transfer.h"

typedef struct dml_manifest dml_manifest;
typedef struct {
  dml_record_type kind;
  dml_object_id id;
  uint8_t sha256[32];
  uint64_t size;
} dml_manifest_row;
typedef struct {
  dml_object_id roots[DML_REF_BATCH_MAX];
  size_t root_count;
  uint64_t record_count, total_bytes, manifest_bytes;
  uint8_t stream_sha256[32], manifest_sha256[32];
} dml_manifest_info;
typedef struct {
  dml_manifest_info union_manifest;
  dml_manifest_info per_root[DML_REF_BATCH_MAX];
  size_t per_root_count;
} dml_capture_result;

/* Sole canonical ASCII DMLM v1. Open owns its file, validates every bounded
 * line/count/total before success, and copies metadata. It does not certify
 * pieces or closure. Caller must keep the file unchanged until close. Outputs
 * start null/zero and remain unchanged on failure; error storage is separate.
 * Limits: 256 roots, 16,777,216 records, 2 GiB manifest, 1 TiB stream,
 * 16 MiB packed records; all copying uses at most 64 KiB blocks. */
dml_service_code dml_manifest_open(const char *path, const uint8_t *expected_sha256,
    dml_manifest **out, dml_service_error *error);
dml_service_code dml_manifest_get_info(const dml_manifest *manifest,
    dml_manifest_info *out, dml_service_error *error);
/* Copies one row. row must be zero initialized and *has=false on entry;
 * outputs, position and borrowed file state are disjoint. Failure leaves
 * outputs and cursor position unchanged. EOF is repeatable with row unchanged. */
dml_service_code dml_manifest_next(dml_manifest *manifest, bool *has,
    dml_manifest_row *row, dml_service_error *error);
void dml_manifest_close(dml_manifest *manifest);
/* Bounded host IO bridge, including already-open no-follow handles. Callback
 * fills at most capacity bytes, sets count (zero at EOF), and may fail with a
 * service error. No transaction is held; do not reenter this call. */
typedef dml_service_code (*dml_manifest_read_fn)(void *context, uint8_t *buffer,
    size_t capacity, size_t *count, dml_service_error *error);
dml_service_code dml_manifest_validate_reader(dml_manifest_read_fn read,
    void *context, const uint8_t *expected_sha256, dml_manifest_info *out,
    dml_service_error *error);
/* Validate complete frame digest/size/header and actual packed typed ID, without
 * consulting dependencies or certifying a closure. */
dml_service_code dml_manifest_check_piece(const char *path,
    const dml_manifest_row *row, dml_service_error *error);
/* Same validation through already-open host IO; computes copied typed row and
 * frame SHA-256. out must be zero initialized. No transaction or dependencies. */
dml_service_code dml_manifest_validate_piece_reader(dml_manifest_read_fn read,
    void *context, dml_manifest_row *out, dml_service_error *error);

/* Paths are trusted local UTF-8 paths. directory contains immutable digest-named
 * pieces/ and manifests/. Existing entries are checked, never replaced. Failed
 * work may retain valid staged content, but removes only owned temporary files
 * and fresh outputs. Scratch is private bounded LMDB outside the repository,
 * using the export map ceiling, with no growth/fallback. No network IO.
 * File contents and POSIX parent directories (where supported) are synced;
 * Windows directory durability is not guaranteed. Assemble and inventory
 * preserve the manifest cursor position, including on operation failure.
 * Split and assemble independently validate actual typed IDs, dependency order,
 * unique complete all-parent closure and roots, not merely SHA-256 claims.
 * path/manifest_path must be fresh. scratch_parent NULL selects system temp. */
dml_service_code dml_manifest_split(const char *path, const char *directory,
    const char *manifest_path, const char *scratch_parent,
    dml_manifest_info *out, dml_service_error *error);
dml_service_code dml_manifest_assemble(dml_manifest *manifest, const char *directory,
    const char *path, const char *scratch_parent, dml_service_error *error);
/* Missing local records remain missing hints. Present records must exactly
 * match the typed row, size and digest before being staged. Caller READ snapshot
 * stays open; no dependencies are traversed and no repository mutation occurs. */
dml_service_code dml_manifest_inventory(dml_txn *txn, dml_manifest *manifest,
    const char *directory, const char *scratch_parent, dml_service_error *error);
/* One caller READ snapshot; selection/reachable policy is the native exporter.
 * Produces union and optional sorted distinct per-root manifests without any
 * disposable repository. Results own inline copies, no destroy operation. */
dml_service_code dml_manifest_capture(dml_txn *txn, const char *directory,
    const char *scratch_parent, const dml_export_options *options, bool per_root,
    dml_capture_result *out, dml_service_error *error);
/* Validate 0..256 source manifests and their pieces, then deterministic native
 * dependency-first union of their roots. Zero sources yields the empty union.
 * No repository/import/receipt is created. Output is also staged by its digest. */
dml_service_code dml_manifest_union(const char *const *paths, size_t count,
    const char *directory, const char *manifest_path, const char *scratch_parent,
    dml_manifest_info *out, dml_service_error *error);

#endif

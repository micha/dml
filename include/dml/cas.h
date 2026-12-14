#ifndef DML_CAS_H
#define DML_CAS_H

#include "dml/manifest.h"

#define DML_CAS_METADATA_MAX_SIZE (1024u * 1024u)
#define DML_CAS_ETAG_MAX_SIZE 256u

/* Native DMLK v1 codec for the packed remote CAS layout.
 * Outputs start zero/NULL and remain unchanged on failure. Inputs, outputs and
 * optional error storage must be disjoint. Files/scratch never mutate a repo. */
typedef struct {
  uint8_t sha256[32], index_sha256[32];
  uint64_t size, index_offset;
  uint32_t records, chunks;
} dml_cas_pack_info;
typedef struct {
  dml_record_type type;
  dml_object_id id;
  uint64_t chunk_offset;
  uint32_t offset_in_chunk, frame_len;
} dml_cas_pack_entry;
typedef struct dml_cas_pack_index dml_cas_pack_index;
/* One nonempty dependency-ordered DMLF fitting one pack. Creates path exclusively,
 * flushes/fsyncs before success and removes only its own output on failure.
 * scratch_parent=NULL selects system temporary storage. */
dml_service_code dml_cas_pack_build(const char *frames_path, const char *path,
    const char *scratch_parent, dml_cas_pack_info *out, dml_service_error *error);
dml_service_code dml_cas_pack_validate(const char *path,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_service_error *error);
/* tail_path contains exactly the index header, stored index and footer. A valid
 * tail proves index syntax/identity, not the existence or integrity of a body.
 * expected is required; only index_open permits chunks=0 (footer supplies it). */
dml_service_code dml_cas_pack_index_open(const char *tail_path,
    const dml_cas_pack_info *expected, const char *scratch_parent,
    dml_cas_pack_index **out, dml_service_error *error);
/* Sorted numeric (type,raw ID) iteration; position advances only on a row.
 * EOF sets found=false without changing out or position. Rows are copied. */
dml_service_code dml_cas_pack_index_next(dml_cas_pack_index *index,
    uint64_t *position, dml_cas_pack_entry *out, bool *found,
    dml_service_error *error);
void dml_cas_pack_index_close(dml_cas_pack_index *index);

/* Validate selected all-parent closures in the caller's existing READ snapshot.
 * No mutation, hidden refs, DMLL/DMLF capture or transaction ownership transfer.
 * roots contains 0..256 unique commit IDs; zero is valid after operand checks. */
dml_service_code dml_cas_source_validate(dml_txn *txn,
    const dml_object_id *roots, size_t root_count, const char *scratch_parent,
    dml_service_error *error);

typedef struct dml_cas_snapshot dml_cas_snapshot;


/* Parse canonical dml-cas-packed-v1 metadata (<=1 MiB), copying the original
 * quoted ETag, canonical explicit target and complete state. Refs are raw commit
 * IDs; the pack catalog contains bounded descriptors. Receipts are complete
 * packed push intents with local=null, bound to this target and operation ID.
 * Absent metadata plus absent ETag yields the empty packed state. Unknown or
 * duplicate fields, old profiles and noncanonical bytes reject. No repository,
 * payload, cache or network IO. *out starts NULL and is unchanged on failure;
 * inputs, output and optional error storage must be disjoint. */
dml_service_code dml_cas_snapshot_open(dml_bytes metadata, dml_bytes etag,
    dml_bytes target, dml_cas_snapshot **out, dml_service_error *error);
void dml_cas_snapshot_close(dml_cas_snapshot *snapshot);

/* Owned copies, released with dml_buffer_free. out starts empty and remains
 * unchanged on failure. An absent original ETag copies as an empty buffer. */
dml_service_code dml_cas_snapshot_metadata(const dml_cas_snapshot *snapshot,
    dml_buffer *out, dml_service_error *error);
dml_service_code dml_cas_snapshot_etag(const dml_cas_snapshot *snapshot,
    dml_buffer *out, dml_service_error *error);
dml_service_code dml_cas_snapshot_target(const dml_cas_snapshot *snapshot,
    dml_buffer *out, dml_service_error *error);
size_t dml_cas_snapshot_pack_count(const dml_cas_snapshot *snapshot);
/* Copies one metadata descriptor in ascending SHA order, with chunks=0. */
dml_service_code dml_cas_snapshot_pack(const dml_cas_snapshot *snapshot,
    size_t index, dml_cas_pack_info *out, dml_service_error *error);

/* Host byte transport only: fully write and close the fresh native-owned
 * destination. size is always the exact whole-pack size. Full requests have
 * ranged=false,start=end=0; ranges are inclusive. Native verifies actual bytes
 * and removes owned partial outputs. Inputs borrow the callback only. No user
 * or scratch transaction spans a callback; callbacks cannot reenter handles. */
typedef dml_service_code (*dml_cas_fetch_fn)(void *context,
    const uint8_t sha256[32], uint64_t size, bool ranged,
    uint64_t start, uint64_t end, const char *destination,
    dml_service_error *error);

/* Default validates every descriptor-bound index and head/tag root presence.
 * deep additionally fetches every catalogued body and proves complete live
 * all-parent closure by native DMLF scratch import. Receipts retain no objects.
 * Scratch membership maps are fixed (8 GiB 64-bit POSIX; 256 MiB Windows/32-bit),
 * never grown or replaced by RAM indexes. import_map_size >=1 MiB is a separate
 * import capacity. NULL scratch_parent selects system temporary storage. No
 * user-repository mutation, PUT/list/delete, ETag refresh or hidden retry. */
dml_service_code dml_cas_snapshot_validate(dml_cas_snapshot *snapshot,
    bool deep, dml_cas_fetch_fn fetch, void *context, const char *scratch_parent,
    size_t import_map_size, dml_service_error *error);

/* Original-snapshot staging/publication authority. The copied plan owns no
 * repository transaction and never refreshes an ETag or retries a write.
 * Outputs start NULL/zero and are disjoint from inputs, handle and error.
 * Callbacks must not reenter the active plan. close accepts NULL and releases
 * only owned scratch; it does not cancel IO or delete caller staging. */
typedef struct dml_cas_publication dml_cas_publication;
typedef struct {
  bool prepared, historical, attempted, published, unknown, terminal;
} dml_cas_publication_info;
typedef dml_service_code (*dml_cas_available_fn)(void *context,
    const dml_cas_pack_info *packs, size_t count,
    bool *available, dml_service_error *error);
typedef dml_service_code (*dml_cas_attempt_fn)(void *context,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_put_fn)(void *context,
    const dml_cas_pack_info *pack, const char *path, bool *created,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_metadata_fn)(void *context, dml_bytes etag,
    dml_bytes metadata, bool *published, dml_service_error *error);

/* Copies snapshot, intent and runtime paths; repository is borrowed until
 * close. An exact retained receipt is historical success before any source,
 * data/cache, ref or payload work and permits directory=NULL. Otherwise directory
 * is existing trusted caller data; source or a complete verified plan is needed.
 * Prepare validates guards/ancestry, indexes, local bytes and bounded delta;
 * it never runs an all-old-payload availability preflight or repairs old packs. */
typedef struct {
  dml_repo *repository;
  const char *directory, *pack_cache, *scratch_parent;
  size_t import_map_size;
  uint64_t now_epoch_s;
} dml_cas_publication_options;
dml_service_code dml_cas_publication_open(const dml_cas_snapshot *snapshot,
    dml_bytes intent, const dml_cas_publication_options *options,
    dml_cas_publication **out, dml_service_error *error);
dml_service_code dml_cas_publication_prepare(dml_cas_publication *publication,
    dml_cas_fetch_fn fetch, void *context, dml_service_error *error);
/* NULL/unprepared/historical yields zero. pack copies one ascending-SHA row
 * and an owned path byte buffer without trailing NUL; free with dml_buffer_free.
 * Caller appends its private NUL before passing that path to stage. Unprepared
 * is CORE_ERROR/INVALID_STATE; out-of-range is INVALID_BOUNDS. Both outputs start
 * zero/empty and remain unchanged on failure. */
size_t dml_cas_publication_pack_count(const dml_cas_publication *publication);
dml_service_code dml_cas_publication_pack(const dml_cas_publication *publication,
    size_t index, dml_cas_pack_info *out, dml_buffer *path,
    dml_service_error *error);
/* Only native-planned exact descriptor/path pairs may stage. Fresh staging
 * goes directly to PUT after attempt; created=true needs no readback or HEAD.
 * created=false requires exactly one independent availability verification.
 * Resumed plans may first probe already-staged packs and skip their PUT. */
dml_service_code dml_cas_publication_stage(dml_cas_publication *publication,
    const dml_cas_pack_info *pack, const char *path,
    dml_cas_available_fn available, dml_cas_attempt_fn attempt,
    dml_cas_put_fn put, void *context, dml_service_error *error);
/* Requires all planned packs staged/verified, preserves untouched metadata,
 * and publishes refs+TTL+receipt in one bounded candidate using ONE ORIGINAL-
 * ETag CAS. attempt immediately precedes metadata_cas. False is conflict; a
 * callback failure after attempt is terminal unknown, never an automatic retry.
 * No post-candidate traversal. Host separately establishes clean final close. */
dml_service_code dml_cas_publication_publish(dml_cas_publication *publication,
    dml_cas_attempt_fn attempt, dml_cas_metadata_fn metadata_cas,
    void *context, uint64_t now_epoch_s, dml_service_error *error);
dml_service_code dml_cas_publication_inspect(const dml_cas_publication *publication,
    dml_cas_publication_info *out, dml_service_error *error);
void dml_cas_publication_close(dml_cas_publication *publication);

/* Online, one-shot catalog compaction. Old physical packs are never deleted;
 * readers holding old metadata may finish. Open copies the snapshot/ETag and
 * paths, creates bounded native scratch, and invokes no callbacks. NULL cache
 * is session-only; import_map_size=0 selects 64 MiB, otherwise at least 1 MiB.
 * No source repository, quiescence promise or delete permission is required. */
typedef struct dml_cas_repack dml_cas_repack;
typedef struct {
  uint64_t kept_packs, replaced_packs, new_packs;
  bool attempted, published, unknown, terminal, closed;
} dml_cas_repack_info;
dml_service_code dml_cas_repack_open(const dml_cas_snapshot *snapshot,
    const char *pack_cache, const char *scratch_parent, size_t import_map_size,
    dml_cas_repack **out, dml_service_error *error);
/* Exact head/tag all-parent closure, excluding receipts. Keep all-live packs
 * with >=8 MiB decoded frames and clean >=1 MiB-record singletons unchanged.
 * Rebuild other live records once, dependency first; duplicate typed IDs must
 * have identical bytes. Upload fresh packs, then replace only the packs map in
 * ONE original-ETag CAS. False is conflict; no retry/guard refresh. A catalog
 * identical to the original invokes neither PUT nor metadata CAS. */
dml_service_code dml_cas_repack_apply(dml_cas_repack *plan,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_attempt_fn attempt, dml_cas_put_fn put,
    dml_cas_metadata_fn metadata_cas, void *context,
    dml_service_error *error);
/* Finalize once after transport close. Failed close after attempted mutation
 * makes unknown sticky. Counts/published are observations, not clean-close ACK. */
dml_service_code dml_cas_repack_finish(dml_cas_repack *plan, bool clean_close,
    dml_service_error *error);
/* Output starts zero, remains unchanged on failure and copies numeric state. */
dml_service_code dml_cas_repack_inspect(const dml_cas_repack *plan,
    dml_cas_repack_info *out, dml_service_error *error);
void dml_cas_repack_close(dml_cas_repack *plan);

#define DML_CAS_RECEIPT_TOKEN_MAX_SIZE (512u * 1024u)
#define DML_CAS_RECEIPT_LIST_MAX_SIZE (10u * 1024u * 1024u)
/* Metadata-only receipt projections. Results are owned canonical JSON, freed
 * with dml_buffer_free. inspect/list do not expire receipts or inspect objects.
 * lookup compares the complete push intent with local=null, ignoring only the
 * stored creation time. Absence is NOT_FOUND; ID collision is CORE_ERROR with
 * cause INVALID_STATE. inspect_value accepts the complete canonical stored JSON
 * receipt, not hex; it validates the matching operation ID without a repository.
 * Tokens in projections are lowercase hex of those exact bytes (<=512 KiB).
 * list is sorted by operation ID and bounds the complete {"ok":[...]} envelope
 * to 10 MiB, never a truncated success. Outputs start empty and stay empty on
 * failure; inputs, snapshot, output and error storage must be disjoint. */
dml_service_code dml_cas_receipt_inspect(const dml_cas_snapshot *snapshot,
    dml_bytes operation_id, dml_buffer *out, dml_service_error *error);
dml_service_code dml_cas_receipt_inspect_value(dml_bytes operation_id,
    dml_bytes receipt, dml_buffer *out, dml_service_error *error);
dml_service_code dml_cas_receipt_list(const dml_cas_snapshot *snapshot,
    dml_buffer *out, dml_service_error *error);
dml_service_code dml_cas_receipt_lookup(const dml_cas_snapshot *snapshot,
    dml_bytes intent, dml_buffer *out, dml_service_error *error);
/* Validate a canonical complete push intent and explicit endpoint target before
 * metadata IO. No receipt lookup, expiry, repository or network access. */
dml_service_code dml_cas_receipt_lookup_validate(dml_bytes intent,
    dml_bytes target, dml_service_error *error);

typedef enum {
  DML_CAS_ADMIN_PRUNE_RECEIPT = 0,
  DML_CAS_ADMIN_PRUNE_OLDER_THAN = 1,
  DML_CAS_ADMIN_SET_TTL = 2,
  DML_CAS_ADMIN_DELETE_REF = 3
} dml_cas_admin_kind;
typedef struct {
  dml_cas_admin_kind kind;
  dml_bytes name; /* Receipt ID or ref name for exact prune/delete. */
  dml_bytes token; /* Exact complete lowercase hex token for PRUNE_RECEIPT. */
  dml_ref_kind ref_kind; /* HEAD or TAG for DELETE_REF. */
  dml_object_id expected; /* Required exact root for DELETE_REF. */
  uint64_t value; /* Inclusive epoch cutoff or positive TTL seconds. */
  bool enabled; /* SET_TTL: false removes policy; true requires value>0. */
} dml_cas_admin_request;
/* Validate complete local operands, including token grammar/receipt identity and
 * explicit target binding, before transport negotiation or metadata IO. No
 * repository, network or mutation. Inputs and error storage must be disjoint. */
dml_service_code dml_cas_admin_request_validate(const dml_cas_admin_request *request,
    dml_bytes target, dml_service_error *error);
typedef struct dml_cas_admin dml_cas_admin;
typedef struct {
  bool changed, attempted, published, unknown, terminal, closed;
  uint64_t removed; /* Planned removals; not proof that apply/close succeeded. */
} dml_cas_admin_info;
/* Copies the original metadata/ETag and builds an immutable one-shot mutation
 * plan. No closure read, TTL expiry, listing, object deletion or callback occurs
 * here. Exact prune validates the complete token and target before looking up
 * the stored row; a changed token/root is CORE_ERROR with INVALID_STATE cause.
 * Inclusive age pruning is distinct from publication's strict TTL policy.
 * SET_TTL never expires existing rows and preserves absent metadata until apply.
 * Unused request fields must be zero. Source snapshot may close after success.
 * out starts NULL and remains NULL on failure; all storage must be disjoint. */
dml_service_code dml_cas_admin_open(const dml_cas_snapshot *snapshot,
    const dml_cas_admin_request *request, dml_cas_admin **out,
    dml_service_error *error);
/* Exactly one ORIGINAL-ETag CAS when changed. attempt runs immediately before
 * metadata_cas; callback failure after attempt makes uncertainty sticky. False
 * CAS is a clean conflict only after finish(clean_close=true). Never retries or
 * refreshes guards. No-op age prune invokes neither callback. Callbacks cannot
 * reenter this plan and borrow payloads only for their call. */
dml_service_code dml_cas_admin_apply(dml_cas_admin *plan,
    dml_cas_attempt_fn attempt, dml_cas_metadata_fn metadata_cas, void *context,
    dml_service_error *error);
/* Finalize once after host EOF/exit/close. Failed close after an attempted write
 * overrides success or rejection as unknown; before a write it is not_attempted.
 * Failure never repairs or retries a mutation. inspect remains available after
 * finalization and copies numeric state; zero-initialize its output. */
dml_service_code dml_cas_admin_finish(dml_cas_admin *plan, bool clean_close,
    dml_service_error *error);
/* After a false CAS and clean finish, exact prune/delete may consume ONE latest
 * metadata-only snapshot to classify absence (NOT_FOUND), a changed exact guard
 * (CORE_ERROR/INVALID_STATE), or an unchanged guard (CONFLICT). Disappeared
 * initialized metadata is integrity damage. This never mutates, refreshes the
 * original ETag, authorizes another apply, or resolves an uncertain write. */
dml_service_code dml_cas_admin_recheck(dml_cas_admin *plan,
    const dml_cas_snapshot *latest, dml_service_error *error);
dml_service_code dml_cas_admin_inspect(const dml_cas_admin *plan,
    dml_cas_admin_info *out, dml_service_error *error);
void dml_cas_admin_close(dml_cas_admin *plan);

#define DML_CAS_GC_LIST_MAX 128u
#define DML_CAS_GC_KEY_MAX_SIZE 1024u
#define DML_CAS_GC_CONTINUATION_MAX_SIZE 2048u
#define DML_CAS_GC_PAGE_MAX_SIZE (1024u * 1024u)
typedef struct dml_cas_gc dml_cas_gc;
/* Host byte IO only. continuation is empty on the first page. list returns an
 * owned JSON page {"objects":[{"key":...,"size":...}],"continuation":...};
 * native validates its complete shape, global UTF-8 ordering and token cycles.
 * read_metadata returns owned original bytes and quoted ETag (empty if absent).
 * Native frees callback buffers even on failure. delete removes exactly one
 * supplied key, never a prefix/batch/version purge. No callback may reenter or
 * destroy the active plan. No LMDB transaction spans a callback. */
typedef dml_service_code (*dml_cas_gc_list_fn)(void *context,
    dml_bytes continuation, size_t limit, dml_buffer *page, dml_service_error *error);
typedef dml_service_code (*dml_cas_gc_read_fn)(void *context,
    dml_buffer *metadata, dml_buffer *etag, dml_service_error *error);
typedef dml_service_code (*dml_cas_gc_delete_fn)(void *context,
    dml_bytes key, dml_service_error *error);
typedef struct {
  uint64_t removed, removed_bytes;
  bool attempted, unknown, terminal, closed;
} dml_cas_gc_info;
/* Local-only validation before capability negotiation or IO. Expected is exactly
 * 64 lowercase hex bytes and quiescent must be true. */
dml_service_code dml_cas_gc_request_validate(dml_bytes expected, bool quiescent,
    dml_service_error *error);
/* Copies the initialized snapshot, target and scratch options. Owns a bounded
 * ephemeral LMDB inventory; fixed index limits match snapshot_validate. Namespace
 * entries/pages/tokens are bounded to 16,777,216 and listed bytes to 1 TiB.
 * Outputs start NULL/empty/zero and remain unchanged on failure. All input,
 * output, handle and error storage must be disjoint. No callback at open. */
dml_service_code dml_cas_gc_open(const dml_cas_snapshot *snapshot, bool deep,
    const char *scratch_parent, size_t import_map_size, dml_cas_gc **out,
    dml_service_error *error);
/* Read-only namespace/index/root audit and exact HEAD checks for all catalogued
 * packs; deep also independently verifies all bodies and complete live closure.
 * Receipts retain zero objects. Old families/foreign keys are bounded findings
 * blocking collection. Depth is part of the token. Report is owned canonical
 * JSON, released with dml_buffer_free. */
dml_service_code dml_cas_gc_inspect(dml_cas_gc *plan, dml_cas_gc_list_fn list,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_gc_read_fn read_metadata, void *context,
    dml_buffer *report, dml_service_error *error);
/* Repeats complete inspection, checks the exact expected token, optionally
 * expires receipts with created_at < now-ttl in ONE original-ETag CAS, then
 * independently reinspects the projected state before any sweep. Deletes only
 * unreachable recognized keys, in namespace order, with original metadata
 * rechecked before each key and after the sweep. Quiescence is an operator
 * promise; guards do not close the check/delete race. attempt immediately
 * precedes each write. One-shot, no retry/guard refresh after failure. */
dml_service_code dml_cas_gc_collect(dml_cas_gc *plan, dml_bytes expected,
    bool quiescent, uint64_t now_epoch_s, dml_cas_gc_list_fn list,
    dml_cas_fetch_fn fetch, dml_cas_available_fn available,
    dml_cas_gc_read_fn read_metadata,
    dml_cas_attempt_fn attempt, dml_cas_metadata_fn metadata_cas,
    dml_cas_gc_delete_fn delete_object, void *context, dml_buffer *result,
    dml_service_error *error);
/* Detached last complete report; NOT_FOUND until a full inspection completes.
 * Numeric partial observations remain available after failures. Acknowledged
 * removed keys are indexed in deterministic sweep order, not inferred after
 * an ambiguous delete. The disk-backed accessor avoids an unbounded array. */
dml_service_code dml_cas_gc_report(const dml_cas_gc *plan, dml_buffer *report,
    dml_service_error *error);
dml_service_code dml_cas_gc_get_info(const dml_cas_gc *plan, dml_cas_gc_info *info,
    dml_service_error *error);
dml_service_code dml_cas_gc_removed_key(dml_cas_gc *plan, uint64_t index,
    dml_buffer *key, dml_service_error *error);
/* Once after host EOF/exit/close. Failed close after any attempted mutation
 * makes uncertainty sticky, including a framed rejection. No rollback/retry. */
dml_service_code dml_cas_gc_finish(dml_cas_gc *plan, bool clean_close,
    dml_service_error *error);
void dml_cas_gc_close(dml_cas_gc *plan);

#endif

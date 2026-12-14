#ifndef DML_CAS_H
#define DML_CAS_H

#include "dml/manifest.h"

#define DML_CAS_METADATA_MAX_SIZE (1024u * 1024u)
#define DML_CAS_ETAG_MAX_SIZE 256u

/* Native DMLK v1 codec; independent of the current remote CAS layout.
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

typedef struct dml_cas_snapshot dml_cas_snapshot;
typedef struct {
  dml_ref_kind ref_kind;
  dml_object_id root;
  uint8_t manifest_sha256[32], stream_sha256[32];
} dml_cas_pointer;
typedef enum {
  DML_CAS_MANIFEST = 0,
  DML_CAS_PIECE = 1
} dml_cas_object;

/* Parse the sole canonical metadata v1 (<=1 MiB), retaining copied original
 * ETag, canonical target selector and complete metadata. target is JSON with
 * an explicit backend selector, validated by the current target codec. Stored
 * receipts must be current push receipts for exactly that target and map key.
 * Absent metadata is {NULL,0} with absent ETag, yielding the current empty state.
 * Present metadata requires the original quoted ASCII ETag (2..256 bytes).
 * Unknown fields, unsupported versions, implicit ref kinds, noncanonical JSON
 * and incomplete/foreign receipt pointers reject. Distinct typed pointer plans
 * are bounded to 256, including retained receipt-only roots. Inputs are borrowed
 * only during this call. *out starts NULL and stays unchanged on failure; input,
 * output and error storage must be disjoint. No repository or network IO. */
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
size_t dml_cas_snapshot_pointer_count(const dml_cas_snapshot *snapshot);
/* Copies one pointer in deterministic (kind,root,manifest,stream) order. out
 * starts zero initialized and remains unchanged on failure. */
dml_service_code dml_cas_snapshot_pointer(const dml_cas_snapshot *snapshot,
    size_t index, dml_cas_pointer *out, dml_service_error *error);

/* Read-only host transport bridge: stream the requested immutable object into
 * the fresh destination path and close it before returning. Native owns that
 * path and removes it on success/failure, including a partially written failure.
 * expected_size is zero for a manifest (bounded by 2 GiB), exact for a piece.
 * Inputs borrow this callback only. Do not reenter this snapshot; callbacks may
 * fail with a service error. No repository or scratch transaction spans a call.
 * SDKs, credentials, remote availability checks and byte transport stay in host
 * code; it must not stage, publish or repair the remote as part of this fetch. */
typedef dml_service_code (*dml_cas_fetch_fn)(void *context, dml_cas_object object,
    const uint8_t sha256[32], uint64_t expected_size, const char *destination,
    dml_service_error *error);

/* Optional availability probe for distinct immutable objects, in groups of at
 * most 256. Rows contain digest/size; piece rows also contain native typed IDs.
 * Manifest kind/ID are zero. A cache must not hide absent remote objects. */
typedef dml_service_code (*dml_cas_probe_fn)(void *context, dml_cas_object object,
    const dml_manifest_row *rows, size_t count, dml_service_error *error);

/* Validate every retained publication closure, including receipt-only roots
 * and all parents, through native manifest/piece checks, full typed assembly
 * and scratch import. Hashes alone are not a closure verdict. Cross-pointer
 * manifest identity conflicts reject before scratch creation or callbacks;
 * metadata-only parsing permits exact raw deletion without dereferencing them.
 * Uses private bounded LMDB indexes (8 GiB 64-bit POSIX; 256 MiB Windows/32-bit), no growth
 * or fallback; scratch_parent NULL selects system temp. import_map_size is an
 * explicit separate repository map size (>=1 MiB). Limits otherwise match
 * manifest/transfer. No user repository mutation, PUT, list or delete callback.
 * Only owned temporary files/directories are removed; cleanup diagnostics do
 * not replace the first failure. Snapshot/ETag never refresh or change. */
dml_service_code dml_cas_snapshot_validate(dml_cas_snapshot *snapshot,
    dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, void *context, const char *scratch_parent,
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
    dml_cas_object object, const dml_manifest_row *rows, size_t count,
    bool *available, dml_service_error *error);
typedef dml_service_code (*dml_cas_attempt_fn)(void *context,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_put_fn)(void *context, dml_cas_object object,
    const uint8_t sha256[32], uint64_t size, const char *path,
    dml_service_error *error);
typedef dml_service_code (*dml_cas_metadata_fn)(void *context, dml_bytes etag,
    dml_bytes metadata, bool *published, dml_service_error *error);

/* Inputs are copied; snapshot may subsequently be closed. now_epoch_s controls
 * strict TTL pruning in this original snapshot. Preparation validates every
 * remaining retained closure before any stage callback can execute a PUT.
 * Both fetch and independent exact-availability probe callbacks are mandatory
 * for prepare/publish, so caches cannot hide missing remote objects.
 * scratch/map limits are exactly those of snapshot_validate. */
dml_service_code dml_cas_publication_open(const dml_cas_snapshot *snapshot,
    dml_bytes intent, uint64_t now_epoch_s, const char *scratch_parent,
    size_t import_map_size, dml_cas_publication **out, dml_service_error *error);
dml_service_code dml_cas_publication_prepare(dml_cas_publication *publication,
    dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, void *context,
    dml_service_error *error);
/* manifest_path is the captured union manifest. Native builds a private bounded
 * disk membership index once, checks exact typed piece membership and permits
 * only captured union/per-root manifests. Caller keeps union bytes unchanged.
 * Native validates local immutable bytes, probes exact availability and invokes
 * attempt immediately before put, only when absent. No transaction spans IO.
 * A failed write is terminal and uncertain, never permission to retry. */
dml_service_code dml_cas_publication_stage(dml_cas_publication *publication,
    dml_cas_object object, const dml_manifest_row *row, const char *path,
    const char *manifest_path, dml_cas_available_fn available, dml_cas_attempt_fn attempt,
    dml_cas_put_fn put, void *context, dml_service_error *error);
/* Revalidates old closures independently before candidate insertion, verifies
 * exact union/per-root closures and target-specific native batch rules, then
 * atomically publishes refs+receipt+TTL with the ORIGINAL ETag exactly once.
 * attempt is mandatory immediately before metadata_cas. A false CAS is a
 * terminal conflict; callback errors after attempt are terminal unknown. An
 * exact retained receipt is historical success and never refreshes guards.
 * The host separately establishes clean transport close/EOF/exit. */
dml_service_code dml_cas_publication_publish(dml_cas_publication *publication,
    dml_cas_fetch_fn fetch, dml_cas_probe_fn probe, dml_cas_attempt_fn attempt,
    dml_cas_metadata_fn metadata_cas, void *context, uint64_t now_epoch_s,
    dml_service_error *error);
dml_service_code dml_cas_publication_inspect(const dml_cas_publication *publication,
    dml_cas_publication_info *out, dml_service_error *error);
void dml_cas_publication_close(dml_cas_publication *publication);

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
dml_service_code dml_cas_gc_open(const dml_cas_snapshot *snapshot,
    const char *scratch_parent, size_t import_map_size, dml_cas_gc **out,
    dml_service_error *error);
/* Full read-only inspection: every head/tag/receipt closure is independently
 * fetched (never hidden by a cache), checked against the namespace and imported
 * through the native validator. Foreign names are bounded report findings and
 * block collection, not inspection. Token bytes exactly preserve dml-cas-gc-v1.
 * Report is owned canonical JSON, released with dml_buffer_free. */
dml_service_code dml_cas_gc_inspect(dml_cas_gc *plan, dml_cas_gc_list_fn list,
    dml_cas_fetch_fn fetch, dml_cas_gc_read_fn read_metadata, void *context,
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
    dml_cas_fetch_fn fetch, dml_cas_gc_read_fn read_metadata,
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

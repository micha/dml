#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>

#include "dml/transfer.h"
#include "encoding.h"
#include "error_internal.h"
#include "object_internal.h"
#include "record_internal.h"
#include "repo_internal.h"

#ifdef _WIN32
#define file_seek _fseeki64
#define file_tell _ftelli64
#else
#define file_seek fseeko
#define file_tell ftello
#endif

#define FILE_HEADER 32u
#define FRAME_HEADER 24u
#define MAX_RECORD (16u * 1024u * 1024u)
#define MAX_COUNT UINT64_C(16777216)
#define MAX_TOTAL (UINT64_C(1) << 40)
/* Windows extends LMDB files to map capacity on open; avoid an 8-GiB
 * scratch allocation for tiny transfers there. Capacity failure is explicit. */
#if defined(_WIN32) || SIZE_MAX <= UINT32_MAX
#define SCRATCH_MAP UINT64_C(268435456)
#else
#define SCRATCH_MAP UINT64_C(8589934592)
#endif

/* The scratch database is private to one call and never installed repository
 * state. Only fixed-size index/stack entries live here. Validated record bytes
 * are kept in a private temporary spool, not borrowed from a mutable input. */
typedef struct { MDB_env *env; MDB_txn *txn; MDB_dbi dbi; bool owned; const char *path; } disk_index;
typedef struct {
  uint64_t order, offset;
  uint32_t length;
  uint8_t state, reachable, must_exist;
} object_meta;
typedef struct {
  dml_record_type type;
  dml_object_id id;
  dml_bytes record;
  dml_object_refs refs;
} disk_frame;
typedef struct {
  disk_index index;
  FILE *spool;
  uint8_t *buffer;
  uint64_t count, total;
  dml_object_id root;
  uint8_t digest[DML_SHA256_SIZE];
} file_input;

static dml_status fail(dml_error *e, dml_status s, const char *detail) {
  return dml_set_error(e, s, 0, detail);
}
static dml_status io_error(dml_error *e, const char *detail) {
  return dml_set_error(e, DML_STORAGE_ERROR, errno, detail);
}
static dml_status disk_error(dml_error *e, int code) {
  return dml_set_error(e, code == MDB_MAP_FULL ? DML_MAP_FULL : DML_STORAGE_ERROR,
                       code, "transfer scratch database operation failed");
}
static bool equal_id(const dml_object_id *a, const dml_object_id *b) {
  return memcmp(a->bytes, b->bytes, DML_OBJECT_ID_SIZE) == 0;
}
static void object_key(uint8_t key[19], dml_record_type type, const dml_object_id *id) {
  key[0] = 'o'; dml_write_u16_le(key + 1, type); memcpy(key + 3, id->bytes, 16);
}
static void sequence_key(uint8_t key[9], uint8_t family, uint64_t n) {
  key[0] = family; dml_write_u64_le(key + 1, n);
}
static dml_status disk_get(disk_index *d, const void *key, size_t keylen,
                            void *out, size_t len, bool *found, dml_error *e) {
  MDB_val k = {keylen, (void *)key}, v;
  int code = mdb_get(d->txn, d->dbi, &k, &v);
  *found = code == MDB_SUCCESS;
  if (code == MDB_NOTFOUND) return DML_OK;
  if (code != MDB_SUCCESS) return disk_error(e, code);
  if (v.mv_size != len) return fail(e, DML_INTEGRITY_ERROR, "invalid private transfer scratch entry");
  memcpy(out, v.mv_data, len);
  return DML_OK;
}
static dml_status disk_put(disk_index *d, const void *key, size_t keylen,
                            const void *data, size_t len, dml_error *e) {
  MDB_val k = {keylen, (void *)key}, v = {len, (void *)data};
  int code = mdb_put(d->txn, d->dbi, &k, &v, 0);
  return code == MDB_SUCCESS ? DML_OK : disk_error(e, code);
}
static dml_status disk_flush(disk_index *d, dml_error *e) {
  int code = mdb_txn_commit(d->txn);
  d->txn = NULL;
  if (code == MDB_SUCCESS) code = mdb_txn_begin(d->env, NULL, 0, &d->txn);
  return code == MDB_SUCCESS ? DML_OK : disk_error(e, code);
}
static dml_status disk_open(disk_index *d, const char *path, dml_error *e) {
  if (path == NULL || path[0] == '\0') return fail(e, DML_INVALID_ARGUMENT, "fresh scratch path required");
  d->path = path;
  FILE *reserved = fopen(path, "wbx");
  if (reserved == NULL) return io_error(e, "scratch path must not exist");
  d->owned = true;
  if (fclose(reserved) != 0) return io_error(e, "closing scratch reservation failed");
  int code = mdb_env_create(&d->env);
  if (code == MDB_SUCCESS) code = mdb_env_set_mapsize(d->env, (size_t)SCRATCH_MAP);
  if (code == MDB_SUCCESS) code = mdb_env_open(d->env, path, MDB_NOSUBDIR | MDB_NOLOCK | MDB_NOSYNC, 0600);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(d->env, NULL, 0, &d->txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(d->txn, NULL, 0, &d->dbi);
  return code == MDB_SUCCESS ? DML_OK : disk_error(e, code);
}
static void disk_close(disk_index *d) {
  if (d->txn != NULL) mdb_txn_abort(d->txn);
  if (d->env != NULL) mdb_env_close(d->env);
  if (d->owned) (void)remove(d->path);
}
static dml_status meta_get(disk_index *d, dml_record_type type, const dml_object_id *id,
                            object_meta *m, bool *found, dml_error *e) {
  uint8_t key[19]; object_key(key, type, id);
  return disk_get(d, key, sizeof(key), m, sizeof(*m), found, e);
}
static dml_status meta_put(disk_index *d, dml_record_type type, const dml_object_id *id,
                            const object_meta *m, dml_error *e) {
  uint8_t key[19]; object_key(key, type, id);
  return disk_put(d, key, sizeof(key), m, sizeof(*m), e);
}
static dml_status write_bytes(FILE *f, const void *data, size_t len, dml_error *e) {
  return fwrite(data, 1, len, f) == len ? DML_OK : io_error(e, "writing transfer file failed");
}
static dml_status read_bytes(FILE *f, void *data, size_t len, dml_error *e) {
  if (fread(data, 1, len, f) == len) return DML_OK;
  return ferror(f) ? io_error(e, "reading transfer file failed") : fail(e, DML_INVALID_BOUNDS, "truncated transfer file");
}
dml_status dml_txn_export_record_file(dml_txn *txn, dml_record_type type,
                                       const dml_object_id *id, const char *path,
                                       dml_error *e) {
  if (txn == NULL || id == NULL || path == NULL || path[0] == '\0')
    return fail(e, DML_INVALID_ARGUMENT, "record export requires transaction, ID and fresh path");
  if (!dml_txn_is_read(txn))
    return fail(e, DML_INVALID_STATE, "record export requires a read transaction");
  if (type < DML_REC_DATUM || type > DML_REC_COMMIT)
    return fail(e, DML_INVALID_KIND, "unsupported transfer record type");
  dml_bytes record;
  dml_status s = dml_txn_borrow_object(txn, type, id, MAX_RECORD, &record, e);
  if (s != DML_OK) return s;
  FILE *file = fopen(path, "wbx");
  if (file == NULL) return io_error(e, "record export path must not exist");
  uint8_t wire[FRAME_HEADER] = {0};
  dml_write_u16_le(wire, type); dml_write_u32_le(wire + 4, (uint32_t)record.len);
  memcpy(wire + 8, id->bytes, DML_OBJECT_ID_SIZE);
  s = write_bytes(file, wire, sizeof(wire), e);
  if (s == DML_OK) s = write_bytes(file, record.data, record.len, e);
  if (fclose(file) != 0 && s == DML_OK) s = io_error(e, "closing record export failed");
  if (s != DML_OK) (void)remove(path);
  else dml_error_clear(e);
  return s;
}
static dml_status push_source(dml_txn *txn, disk_index *d, uint64_t *depth, uint64_t *count,
                               uint64_t *total, dml_record_type type, const dml_object_id *id,
                               dml_error *e) {
  object_meta meta = {0}; bool found;
  dml_status s = meta_get(d, type, id, &meta, &found, e);
  if (s != DML_OK) return s;
  if (found) return meta.state == 2 ? DML_OK : fail(e, DML_INTEGRITY_ERROR, "cycle in selected closure");
  if (*count >= MAX_COUNT) return fail(e, DML_INVALID_BOUNDS, "transfer record count limit");
  disk_frame frame = {.type = type, .id = *id};
  s = dml_txn_borrow_object(txn, type, id, MAX_RECORD, &frame.record, e);
  if (s != DML_OK) return s;
  if (frame.record.len + FRAME_HEADER > MAX_TOTAL - *total) return fail(e, DML_INVALID_BOUNDS, "transfer byte limit");
  dml_object_refs_init(&frame.refs, frame.record.data, type);
  meta.state = 1;
  s = meta_put(d, type, id, &meta, e);
  uint8_t key[9]; sequence_key(key, 's', *depth);
  if (s == DML_OK) s = disk_put(d, key, sizeof(key), &frame, sizeof(frame), e);
  if (s == DML_OK) { ++*depth; ++*count; *total += frame.record.len + FRAME_HEADER; }
  return s;
}
static dml_status export_file(dml_repo *repo, const dml_object_id *root, const dml_bytes *name,
                               const char *path, const char *scratch, dml_object_id *out,
                               dml_error *e) {
  if (path == NULL || out == NULL || (root == NULL && name == NULL))
    return fail(e, DML_INVALID_ARGUMENT, "export file requires root/ref, fresh path and output");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK && name != NULL) s = dml_name_validate(*name, e);
  if (s != DML_OK) return s;
  disk_index disk = {0}; dml_txn *txn = NULL; FILE *file = NULL;
  dml_object_id selected; bool selected_ref = false;
  s = dml_txn_begin(repo, DML_TXN_READ, &txn, e);
  if (s == DML_OK && name != NULL) {
    s = dml_txn_read_ref_id(txn, NULL, *name, &selected, e);
    if (s == DML_OK) { root = &selected; selected_ref = true; }
  }
  if (s == DML_OK) s = disk_open(&disk, scratch, e);
  if (s == DML_OK) { file = fopen(path, "wbx"); if (file == NULL) s = io_error(e, "export path must not exist"); }
  uint8_t header[FILE_HEADER] = {'D', 'M', 'L', 'L'};
  if (s == DML_OK) {
    dml_write_u32_le(header + 4, 1); memcpy(header + 8, root->bytes, 16);
    s = write_bytes(file, header, sizeof(header), e);
  }
  uint64_t depth = 0, count = 0, total = FILE_HEADER;
  if (s == DML_OK) s = push_source(txn, &disk, &depth, &count, &total, DML_REC_COMMIT, root, e);
  while (s == DML_OK && depth != 0) {
    uint8_t key[9]; sequence_key(key, 's', depth - 1);
    disk_frame frame; bool found;
    s = disk_get(&disk, key, sizeof(key), &frame, sizeof(frame), &found, e);
    if (s != DML_OK) break;
    if (!found) { s = fail(e, DML_INTEGRITY_ERROR, "missing scratch traversal frame"); break; }
    dml_record_type type; dml_object_id id;
    if (dml_object_refs_next(&frame.refs, &type, &id)) {
      s = disk_put(&disk, key, sizeof(key), &frame, sizeof(frame), e);
      if (s == DML_OK) s = push_source(txn, &disk, &depth, &count, &total, type, &id, e);
    } else {
      uint8_t wire[FRAME_HEADER] = {0};
      dml_write_u16_le(wire, frame.type); dml_write_u32_le(wire + 4, (uint32_t)frame.record.len);
      memcpy(wire + 8, frame.id.bytes, 16);
      s = write_bytes(file, wire, sizeof(wire), e);
      if (s == DML_OK) s = write_bytes(file, frame.record.data, frame.record.len, e);
      object_meta meta = {.state = 2};
      if (s == DML_OK) s = meta_put(&disk, frame.type, &frame.id, &meta, e);
      --depth;
    }
    if (s == DML_OK) s = disk_flush(&disk, e);
  }
  if (s == DML_OK) {
    dml_write_u64_le(header + 24, count);
    if (file_seek(file, 0, SEEK_SET) != 0) s = io_error(e, "seeking export header failed");
    if (s == DML_OK) s = write_bytes(file, header, sizeof(header), e);
  }
  if (file != NULL) {
    if (fclose(file) != 0 && s == DML_OK) s = io_error(e, "closing export failed");
    if (s != DML_OK) (void)remove(path);
  }
  disk_close(&disk); dml_txn_abort(&txn);
  if (s == DML_NOT_FOUND && selected_ref)
    s = fail(e, DML_INTEGRITY_ERROR, "selected source closure is missing an object");
  if (s == DML_OK) { *out = *root; dml_error_clear(e); }
  return s;
}
dml_status dml_repo_export_commit_file(dml_repo *repo, const dml_object_id *root,
                                        const char *path, const char *scratch,
                                        dml_object_id *out, dml_error *e) {
  return export_file(repo, root, NULL, path, scratch, out, e);
}
dml_status dml_repo_export_ref_file(dml_repo *repo, dml_bytes name, const char *path,
                                     const char *scratch, dml_object_id *out, dml_error *e) {
  return export_file(repo, NULL, &name, path, scratch, out, e);
}

static dml_status indexed_record(file_input *in, uint64_t order, dml_record_type *type,
                                  dml_object_id *id, object_meta *meta, dml_error *e) {
  uint8_t key[9], object[19]; bool found;
  sequence_key(key, 'i', order);
  dml_status s = disk_get(&in->index, key, sizeof(key), object, sizeof(object), &found, e);
  if (s != DML_OK) return s;
  if (!found) return fail(e, DML_INTEGRITY_ERROR, "missing scratch object order");
  *type = (dml_record_type)dml_read_u16_le(object + 1); memcpy(id->bytes, object + 3, 16);
  s = meta_get(&in->index, *type, id, meta, &found, e);
  if (s != DML_OK) return s;
  if (!found) return fail(e, DML_INTEGRITY_ERROR, "missing scratch object metadata");
  if (file_seek(in->spool, meta->offset, SEEK_SET) != 0) return io_error(e, "seeking validated spool failed");
  return read_bytes(in->spool, in->buffer, meta->length, e);
}
static dml_status mark_dependencies(file_input *in, dml_record_type type, uint64_t order,
                                     bool old, dml_error *e) {
  dml_object_refs refs; dml_object_id id; dml_record_type target;
  dml_object_refs_init(&refs, in->buffer, type);
  while (dml_object_refs_next(&refs, &target, &id)) {
    object_meta meta; bool found;
    dml_status s = meta_get(&in->index, target, &id, &meta, &found, e);
    if (s != DML_OK) return s;
    if (!found || meta.order >= order) return fail(e, DML_INVALID_PAYLOAD, "missing or misordered typed dependency");
    if (old) meta.must_exist = 1; else meta.reachable = 1;
    s = meta_put(&in->index, target, &id, &meta, e);
    if (s != DML_OK) return s;
  }
  return DML_OK;
}
static dml_status parse_file(file_input *in, const char *path, const char *scratch, dml_error *e) {
  FILE *file = fopen(path, "rb");
  if (file == NULL) return io_error(e, "opening transfer input failed");
  uint8_t header[FILE_HEADER];
  dml_status s = read_bytes(file, header, sizeof(header), e);
  if (s == DML_OK && (memcmp(header, "DMLL", 4) != 0 || dml_read_u32_le(header + 4) != 1))
    s = fail(e, DML_INVALID_HEADER, "unsupported transfer file magic/version");
  if (s == DML_OK) {
    memcpy(in->root.bytes, header + 8, 16); in->count = dml_read_u64_le(header + 24);
    if (in->count == 0 || in->count > MAX_COUNT) s = fail(e, DML_INVALID_BOUNDS, "invalid transfer record count");
  }
  if (s == DML_OK) s = disk_open(&in->index, scratch, e);
  if (s == DML_OK) {
    in->spool = tmpfile();
    if (in->spool == NULL) s = io_error(e, "opening validated transfer spool failed");
    else { in->buffer = malloc(MAX_RECORD); if (in->buffer == NULL) s = fail(e, DML_OUT_OF_MEMORY, "allocating transfer record buffer"); }
  }
  dml_sha256_context hash; dml_sha256_init(&hash);
  if (s == DML_OK) dml_sha256_update(&hash, header, sizeof(header));
  in->total = FILE_HEADER;
  for (uint64_t i = 0; s == DML_OK && i < in->count; ++i) {
    uint8_t wire[FRAME_HEADER]; s = read_bytes(file, wire, sizeof(wire), e);
    if (s != DML_OK) break;
    dml_record_type type = (dml_record_type)dml_read_u16_le(wire);
    uint32_t length = dml_read_u32_le(wire + 4);
    if (type < DML_REC_DATUM || type > DML_REC_COMMIT) { s = fail(e, DML_INVALID_KIND, "unsupported transfer frame type"); break; }
    if (dml_read_u16_le(wire + 2) != 0) { s = fail(e, DML_INVALID_HEADER, "nonzero transfer frame reserved field"); break; }
    if (length < DML_HEADER_SIZE || length > MAX_RECORD || length + FRAME_HEADER > MAX_TOTAL - in->total) {
      s = fail(e, DML_INVALID_BOUNDS, "transfer record/total byte limit"); break;
    }
    s = read_bytes(file, in->buffer, length, e);
    if (s != DML_OK) break;
    dml_object_id actual, id; memcpy(id.bytes, wire + 8, 16);
    s = dml_object_id_compute(in->buffer, length, &actual, e);
    if (s != DML_OK) break;
    if (dml_read_u16_le(in->buffer + 6) != type) { s = fail(e, DML_INVALID_KIND, "frame and packed record type differ"); break; }
    if (!equal_id(&id, &actual)) { s = fail(e, DML_INTEGRITY_ERROR, "frame and packed record ID differ"); break; }
    object_meta meta; bool found;
    s = meta_get(&in->index, type, &id, &meta, &found, e);
    if (s != DML_OK) break;
    if (found) { s = fail(e, DML_INVALID_PAYLOAD, "duplicate transfer object"); break; }
    /* Validate every direct edge now, including in eventual unrelated frames. */
    dml_object_refs refs; dml_record_type target; dml_object_id dependency;
    dml_object_refs_init(&refs, in->buffer, type);
    while (s == DML_OK && dml_object_refs_next(&refs, &target, &dependency)) {
      s = meta_get(&in->index, target, &dependency, &meta, &found, e);
      if (s == DML_OK && !found) s = fail(e, DML_INVALID_PAYLOAD, "transfer dependency is not earlier");
    }
    if (s != DML_OK) break;
    if (i + 1 == in->count && (type != DML_REC_COMMIT || !equal_id(&id, &in->root))) {
      s = fail(e, type == DML_REC_COMMIT ? DML_INTEGRITY_ERROR : DML_INVALID_PAYLOAD, "final frame is not the selected commit"); break;
    }
    meta = (object_meta){.order = i, .offset = in->total - FILE_HEADER - i * FRAME_HEADER,
      .length = length, .reachable = i + 1 == in->count};
    s = write_bytes(in->spool, in->buffer, length, e);
    if (s == DML_OK) s = meta_put(&in->index, type, &id, &meta, e);
    uint8_t key[9], object[19]; sequence_key(key, 'i', i); object_key(object, type, &id);
    if (s == DML_OK) s = disk_put(&in->index, key, sizeof(key), object, sizeof(object), e);
    if (s == DML_OK) s = disk_flush(&in->index, e);
    dml_sha256_update(&hash, wire, sizeof(wire)); dml_sha256_update(&hash, in->buffer, length);
    in->total += FRAME_HEADER + length;
  }
  if (s == DML_OK) {
    int trailing = fgetc(file);
    if (ferror(file)) s = io_error(e, "checking transfer end failed");
    else if (trailing != EOF) s = fail(e, DML_INVALID_BOUNDS, "trailing transfer bytes");
  }
  if (fclose(file) != 0 && s == DML_OK) s = io_error(e, "closing transfer input failed");
  if (s == DML_OK) dml_sha256_final(&hash, in->digest);
  for (uint64_t i = in->count; s == DML_OK && i != 0;) {
    --i; dml_record_type type; dml_object_id id; object_meta meta;
    s = indexed_record(in, i, &type, &id, &meta, e);
    if (s == DML_OK && !meta.reachable) s = fail(e, DML_INVALID_PAYLOAD, "object outside selected closure");
    if (s == DML_OK) s = mark_dependencies(in, type, i, false, e);
    if (s == DML_OK) s = disk_flush(&in->index, e);
  }
  return s;
}
static dml_status require_old(file_input *in, dml_txn *txn, const dml_object_id *old,
                               bool tracking, dml_error *e) {
  object_meta root; bool found;
  dml_status s = meta_get(&in->index, DML_REC_COMMIT, old, &root, &found, e);
  if (s != DML_OK) return s;
  if (!found) {
    if (!tracking) return fail(e, DML_INVALID_STATE, "head would not fast-forward");
    s = dml_txn_validate_ref_target(txn, old, e);
    return s == DML_NOT_FOUND ? fail(e, DML_INTEGRITY_ERROR, "tracking target/dependency missing") : s;
  }
  root.must_exist = 1;
  s = meta_put(&in->index, DML_REC_COMMIT, old, &root, e);
  for (uint64_t i = root.order + 1; s == DML_OK && i != 0;) {
    --i; dml_record_type type; dml_object_id id; object_meta meta;
    s = indexed_record(in, i, &type, &id, &meta, e);
    if (s != DML_OK || !meta.must_exist) continue;
    s = dml_txn_require_stored_object(txn, type, &id, (dml_bytes){in->buffer, meta.length}, e);
    if (s == DML_OK) s = mark_dependencies(in, type, i, true, e);
    if (s == DML_OK) s = disk_flush(&in->index, e);
  }
  return s;
}
static dml_status import_file(dml_repo *repo, const char *path, const char *scratch,
                               const dml_bytes *remote, dml_bytes name, const dml_object_id *expected,
                               const dml_bytes *operation, uint8_t receipt_profile,
                               dml_object_id *out, dml_error *e) {
  if (path == NULL || out == NULL) return fail(e, DML_INVALID_ARGUMENT, "import file requires path and output");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK) s = dml_name_validate(name, e);
  if (s == DML_OK && remote != NULL) s = dml_name_validate(*remote, e);
  if (s == DML_OK && operation != NULL) s = dml_name_validate(*operation, e);
  if (s != DML_OK) return s;
  file_input in = {0};
  s = parse_file(&in, path, scratch, e);
  dml_push_intent intent = {.head = name, .expected = expected, .root = &in.root, .profile = receipt_profile};
  memcpy(intent.bundle_hash, in.digest, DML_SHA256_SIZE);
  dml_txn *txn = NULL; bool matched = false;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_WRITE, &txn, e);
  if (s == DML_OK && operation != NULL) s = dml_txn_match_push_receipt(txn, *operation, &intent, &matched, e);
  dml_object_id actual;
  if (s == DML_OK && !matched) {
    s = dml_txn_read_ref_id(txn, remote, name, &actual, e);
    if (s == DML_NOT_FOUND && expected == NULL) { s = DML_OK; dml_error_clear(e); }
    else if (s == DML_NOT_FOUND || (s == DML_OK && (expected == NULL || !equal_id(&actual, expected))))
      s = fail(e, DML_INVALID_STATE, "destination differs from saved expectation");
    else if (s == DML_OK) s = require_old(&in, txn, expected, remote != NULL, e);
  }
  bool same = expected != NULL && equal_id(expected, &in.root);
  for (uint64_t i = 0; s == DML_OK && !matched && !same && i < in.count; ++i) {
    dml_record_type type; dml_object_id id; object_meta meta;
    s = indexed_record(&in, i, &type, &id, &meta, e);
    if (s == DML_OK && !meta.must_exist) {
      s = dml_txn_store_validated_object(txn, type, &id, (dml_bytes){in.buffer, meta.length}, e);
      if (s == DML_OK) s = dml_txn_spill_transfer(txn, e);
    }
  }
  if (s == DML_OK && !matched && !same) s = dml_txn_write_ref(txn, remote, name, &in.root, expected == NULL, e);
  if (s == DML_OK && !matched && operation != NULL) s = dml_txn_create_push_receipt(txn, *operation, &intent, e);
  if (s == DML_OK && !matched && (!same || operation != NULL)) s = dml_txn_commit(&txn, e);
  dml_txn_abort(&txn);
  disk_close(&in.index); if (in.spool != NULL) fclose(in.spool); free(in.buffer);
  if (s == DML_OK) { *out = in.root; dml_error_clear(e); }
  return s;
}
dml_status dml_repo_import_file_expected(dml_repo *repo, const char *path, const char *scratch,
                                         dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, NULL, 2, out, e);
}
dml_status dml_repo_import_file_expected_receipt(dml_repo *repo, const char *path, const char *scratch,
                                                 dml_bytes name, const dml_object_id *expected,
                                                 dml_bytes operation, dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, &operation, 2, out, e);
}
dml_status dml_repo_import_incremental_file_expected_receipt(dml_repo *repo, const char *path,
                                                             const char *scratch, dml_bytes name,
                                                             const dml_object_id *expected,
                                                             dml_bytes operation, dml_object_id *out,
                                                             dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, &operation, 3, out, e);
}
dml_status dml_repo_import_file_tracking(dml_repo *repo, const char *path, const char *scratch,
                                         dml_bytes remote, dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, &remote, name, expected, NULL, 2, out, e);
}
static dml_status lookup_file_receipt(dml_repo *repo, dml_bytes operation, dml_bytes name,
                                      const dml_object_id *expected, const dml_object_id *root,
                                      dml_bytes hash, uint8_t profile, dml_object_id *out, dml_error *e) {
  if (root == NULL || out == NULL || hash.data == NULL || hash.len != DML_SHA256_SIZE)
    return fail(e, DML_INVALID_ARGUMENT, "file receipt lookup requires root, digest and output");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK) s = dml_name_validate(operation, e);
  if (s == DML_OK) s = dml_name_validate(name, e);
  dml_push_intent intent = {.head = name, .expected = expected, .root = root, .profile = profile};
  memcpy(intent.bundle_hash, hash.data, DML_SHA256_SIZE);
  dml_txn *txn = NULL; bool matches = false;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_READ, &txn, e);
  if (s == DML_OK) s = dml_txn_match_push_receipt(txn, operation, &intent, &matches, e);
  dml_txn_abort(&txn);
  if (s == DML_OK && !matches) s = fail(e, DML_NOT_FOUND, "file push receipt not found as of read");
  if (s == DML_OK) { *out = *root; dml_error_clear(e); }
  return s;
}
dml_status dml_repo_lookup_file_push_receipt(dml_repo *repo, dml_bytes operation, dml_bytes name,
                                            const dml_object_id *expected, const dml_object_id *root,
                                            dml_bytes hash, dml_object_id *out, dml_error *e) {
  return lookup_file_receipt(repo, operation, name, expected, root, hash, 2, out, e);
}
dml_status dml_repo_lookup_incremental_file_push_receipt(dml_repo *repo, dml_bytes operation,
                                                        dml_bytes name, const dml_object_id *expected,
                                                        const dml_object_id *root, dml_bytes hash,
                                                        dml_object_id *out, dml_error *e) {
  return lookup_file_receipt(repo, operation, name, expected, root, hash, 3, out, e);
}

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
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

#define FILE_HEADER 24u
#define FRAME_HEADER 24u
#define MAX_RECORD (16u * 1024u * 1024u)
#define MAX_COUNT UINT64_C(16777216)
#define MAX_TOTAL (UINT64_C(1) << 40)

/* A reduced aggregate bound exercises checked total arithmetic in the test
 * copy without constructing a 1-TiB input. No installed runtime fault state. */
#ifdef DML_TEST_FRAMES_MAX_TOTAL
#define FRAMES_MAX_TOTAL DML_TEST_FRAMES_MAX_TOTAL
#else
#define FRAMES_MAX_TOTAL MAX_TOTAL
#endif

/* Compile-time test interception only; installed builds use stdio directly. */
#ifndef DML_TEST_FOPEN
#define DML_TEST_FOPEN fopen
#endif
#ifndef DML_TEST_FCLOSE
#define DML_TEST_FCLOSE fclose
#endif
#ifndef DML_TEST_FERROR
#define DML_TEST_FERROR ferror
#endif
#ifndef DML_TEST_FGETC
#define DML_TEST_FGETC fgetc
#endif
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
  uint8_t reachable, must_exist;
  uint16_t ancestor;
  uint8_t is_error_datum : 1;
} object_meta;
typedef struct {
  disk_index index;
  FILE *spool;
  uint8_t *buffer;
  uint64_t count, total;
  dml_object_id root, roots[DML_REF_BATCH_MAX];
  uint32_t root_count;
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
dml_status dml_txn_import_frames_file(dml_txn *txn, const char *path, dml_error *e) {
  /* Establish the usable writer before inspecting any other operand or doing
   * IO. Every subsequent failure makes the caller's whole writer abort-only. */
  if (!dml_txn_is_writable(txn))
    return fail(e, DML_INVALID_STATE, "frame import requires a usable write transaction");
  if (path == NULL || path[0] == '\0') {
    dml_txn_poison(txn);
    return fail(e, DML_INVALID_ARGUMENT, "frame import requires a nonempty path");
  }
  FILE *file = DML_TEST_FOPEN(path, "rb");
  if (file == NULL) {
    dml_txn_poison(txn);
    return io_error(e, "opening frame input failed");
  }
  uint8_t header[16], *buffer = NULL;
  uint64_t count = 0, total = sizeof(header);
  dml_status s = DML_OK;
  if (fread(header, 1, sizeof(header), file) != sizeof(header))
    s = DML_TEST_FERROR(file) ? io_error(e, "reading frame input failed")
                            : fail(e, DML_INVALID_BOUNDS, "truncated frame file header");
  if (s == DML_OK) {
    if (memcmp(header, "DMLF", 4) != 0 || dml_read_u32_le(header + 4) != 1)
      s = fail(e, DML_INVALID_HEADER, "unsupported frame file magic/version");
    else {
      count = dml_read_u64_le(header + 8);
      if (count > MAX_COUNT) s = fail(e, DML_INVALID_BOUNDS, "frame count limit");
    }
  }
  if (s == DML_OK && count != 0) {
    buffer = malloc(MAX_RECORD);
    if (buffer == NULL) s = fail(e, DML_OUT_OF_MEMORY, "allocating frame record buffer");
  }
  for (uint64_t i = 0; s == DML_OK && i < count; ++i) {
    uint8_t wire[FRAME_HEADER];
    if (fread(wire, 1, sizeof(wire), file) != sizeof(wire)) {
      s = DML_TEST_FERROR(file) ? io_error(e, "reading frame header failed")
                              : fail(e, DML_INVALID_BOUNDS, "truncated frame header");
      break;
    }
    dml_record_type type = (dml_record_type)dml_read_u16_le(wire);
    uint32_t length = dml_read_u32_le(wire + 4);
    if (dml_read_u16_le(wire + 2) != 0)
      s = fail(e, DML_INVALID_HEADER, "nonzero frame reserved field");
    else if (type < DML_REC_DATUM || type > DML_REC_COMMIT)
      s = fail(e, DML_INVALID_KIND, "unsupported frame record type");
    else if (length < DML_HEADER_SIZE || length > MAX_RECORD ||
             FRAME_HEADER + (uint64_t)length > FRAMES_MAX_TOTAL - total)
      s = fail(e, DML_INVALID_BOUNDS, "frame record/total byte limit");
    if (s != DML_OK) break;
    if (fread(buffer, 1, length, file) != length) {
      s = DML_TEST_FERROR(file) ? io_error(e, "reading frame record failed")
                              : fail(e, DML_INVALID_BOUNDS, "truncated frame record");
      break;
    }
    dml_object_id id, actual;
    memcpy(id.bytes, wire + 8, sizeof(id.bytes));
    s = dml_object_id_compute(buffer, length, &actual, e);
    if (s == DML_OK && dml_read_u16_le(buffer + 6) != type)
      s = fail(e, DML_INVALID_KIND, "frame and packed record type differ");
    if (s == DML_OK && !equal_id(&id, &actual))
      s = fail(e, DML_INTEGRITY_ERROR, "frame and packed record ID differ");
    dml_bytes packed = {buffer, length};
    if (s == DML_OK) s = dml_txn_validate_frame_dependencies(txn, packed, e);
    if (s == DML_OK) s = dml_txn_store_validated_object(txn, type, &id, packed, e);
    if (s == DML_OK) s = dml_txn_spill_transfer(txn, e);
    total += FRAME_HEADER + (uint64_t)length;
  }
  if (s == DML_OK) {
    int trailing = DML_TEST_FGETC(file);
    if (DML_TEST_FERROR(file)) s = io_error(e, "checking frame file end failed");
    else if (trailing != EOF) s = fail(e, DML_INVALID_BOUNDS, "trailing frame file bytes");
  }
  if (DML_TEST_FCLOSE(file) != 0 && s == DML_OK)
    s = io_error(e, "closing frame input failed");
  free(buffer);
  if (s != DML_OK) dml_txn_poison(txn);
  else dml_error_clear(e);
  return s;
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
  dml_sha256_context hash; dml_sha256_init(&hash);
  size_t header_size = FILE_HEADER;
  if (s == DML_OK) {
    if (memcmp(header, "DMLL", 4) != 0 || dml_read_u32_le(header + 4) != 1)
      s = fail(e, DML_INVALID_HEADER, "unsupported transfer file magic/version");
    else if (dml_read_u32_le(header + 12) != 0)
      s = fail(e, DML_INVALID_HEADER, "nonzero transfer reserved field");
    in->root_count = dml_read_u32_le(header + 8);
    in->count = dml_read_u64_le(header + 16);
    if (s == DML_OK && (in->root_count > DML_REF_BATCH_MAX || in->count > MAX_COUNT ||
        ((in->root_count == 0) != (in->count == 0))))
      s = fail(e, DML_INVALID_BOUNDS, "invalid transfer root/record count");
    if (s == DML_OK) dml_sha256_update(&hash, header, sizeof(header));
    for (uint32_t i = 0; s == DML_OK && i < in->root_count; ++i) {
      s = read_bytes(file, in->roots[i].bytes, DML_OBJECT_ID_SIZE, e);
      if (s == DML_OK && i > 0 && memcmp(in->roots[i - 1].bytes, in->roots[i].bytes,
          DML_OBJECT_ID_SIZE) >= 0)
        s = fail(e, DML_INVALID_PAYLOAD, "transfer roots must be sorted and unique");
      if (s == DML_OK) dml_sha256_update(&hash, in->roots[i].bytes, DML_OBJECT_ID_SIZE);
    }
    header_size += (size_t)in->root_count * DML_OBJECT_ID_SIZE;
    if (in->root_count > 0 && s == DML_OK) in->root = in->roots[0];
  }
  if (s == DML_OK) s = disk_open(&in->index, scratch, e);
  if (s == DML_OK) {
    in->spool = tmpfile();
    if (in->spool == NULL) s = io_error(e, "opening validated transfer spool failed");
    else { in->buffer = malloc(MAX_RECORD); if (in->buffer == NULL) s = fail(e, DML_OUT_OF_MEMORY, "allocating transfer record buffer"); }
  }
  in->total = header_size;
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
      if (s == DML_OK && type == DML_REC_NODE &&
          dml_read_u32_le(in->buffer + 20) == DML_NODE_ERROR && !meta.is_error_datum)
        s = fail(e, DML_INVALID_KIND, "error node target is not an error datum");
    }
    if (s != DML_OK) break;
    bool is_root = false;
    for (uint32_t j = 0; type == DML_REC_COMMIT && j < in->root_count; ++j)
      if (equal_id(&id, &in->roots[j])) is_root = true;
    meta = (object_meta){.order = i, .offset = in->total - header_size - i * FRAME_HEADER,
      .length = length, .reachable = is_root,
      .is_error_datum = type == DML_REC_DATUM && dml_read_u32_le(in->buffer + 20) == DML_DATUM_ERROR};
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
  for (uint32_t i = 0; s == DML_OK && i < in->root_count; ++i) {
    object_meta meta; bool found;
    s = meta_get(&in->index, DML_REC_COMMIT, &in->roots[i], &meta, &found, e);
    if (s == DML_OK && !found) s = fail(e, DML_INVALID_PAYLOAD, "listed root commit is missing");
  }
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
                               bool allow_non_ff, dml_error *e) {
  object_meta root; bool found;
  dml_status s = meta_get(&in->index, DML_REC_COMMIT, old, &root, &found, e);
  if (s != DML_OK) return s;
  if (!found) {
    if (!allow_non_ff) return fail(e, DML_INVALID_STATE, "head would not fast-forward");
    s = dml_txn_validate_ref_target(txn, old, e);
    return s == DML_NOT_FOUND ? fail(e, DML_INTEGRITY_ERROR, "replaced target/dependency missing") : s;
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
                               const dml_bytes *operation, bool staged, bool unpinned, bool tag,
                               bool force, uint64_t now, uint64_t ttl,
                               const dml_bytes *backend, const dml_bytes *target,
                               dml_object_id *out, dml_error *e) {
  if (path == NULL || out == NULL) return fail(e, DML_INVALID_ARGUMENT, "import file requires path and output");
  if (force && (tag || expected == NULL || remote != NULL || unpinned || staged))
    return fail(e, DML_INVALID_ARGUMENT, "force requires a guarded head update");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK && !unpinned) s = dml_name_validate(name, e);
  if (s == DML_OK && remote != NULL) s = dml_name_validate(*remote, e);
  if (s == DML_OK && operation != NULL) s = dml_name_validate(*operation, e);
  if (s == DML_OK && backend != NULL) s = dml_name_validate(*backend, e);
  if (s == DML_OK && target != NULL) s = dml_validate_remote_target(*target, e);
  if (s != DML_OK) return s;
  file_input in = {0};
  s = parse_file(&in, path, scratch, e);
  if (s == DML_OK && in.root_count != 1)
    s = fail(e, DML_INVALID_ARGUMENT, "single-ref import requires exactly one root");
  dml_buffer receipt = {0};
  dml_ref_update update = {tag ? DML_REF_TAG : DML_REF_HEAD, name,
    force ? DML_REF_FORCE_PUT : DML_REF_PUT, expected, &in.root};
  if (s == DML_OK && operation != NULL)
    s = dml_push_receipt_encode(&update, 1, (dml_bytes){in.digest, 32}, now, &receipt, e);
  dml_txn *txn = NULL; bool matched = false; size_t pruned = 0;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_WRITE, &txn, e);
  /* Inclusive administrative cutoff implements strictly older automatic TTL.
   * Guard subtraction; zero timestamps are valid and must not underflow. */
  if (s == DML_OK && operation != NULL && ttl > 0 && now > ttl)
    s = dml_txn_push_receipt_prune_older_than(txn, now - ttl - 1, &pruned, e);
  if (s == DML_OK && backend != NULL) {
    dml_buffer actual_backend = {0}, actual_target = {0};
    s = dml_txn_remote_get(txn, *remote, &actual_backend, &actual_target, e);
    if (s == DML_NOT_FOUND) s = fail(e, DML_INVALID_STATE, "pinned remote definition was deleted");
    else if (s == DML_OK && (actual_backend.len != backend->len || actual_target.len != target->len ||
        memcmp(actual_backend.data, backend->data, backend->len) != 0 ||
        memcmp(actual_target.data, target->data, target->len) != 0))
      s = fail(e, DML_INVALID_STATE, "pinned remote definition changed");
    dml_buffer_free(&actual_backend); dml_buffer_free(&actual_target);
  }
  if (s == DML_OK && operation != NULL)
    s = dml_txn_match_push_receipt(txn, *operation, (dml_bytes){receipt.data, receipt.len}, &matched, e);
  dml_object_id actual;
  if (s == DML_OK && !matched && !unpinned) {
    s = dml_txn_read_typed_ref_id(txn, remote, tag, name, &actual, e);
    if (s == DML_NOT_FOUND && expected == NULL) { s = DML_OK; dml_error_clear(e); }
    else if (staged && s == DML_OK)
      s = dml_set_error(e, DML_INVALID_STATE, MDB_KEYEXIST, "ref already exists");
    else if (s == DML_NOT_FOUND || (s == DML_OK && (expected == NULL || !equal_id(&actual, expected))))
      s = fail(e, DML_INVALID_STATE, "destination differs from saved expectation");
    else if (s == DML_OK) s = require_old(&in, txn, expected, remote != NULL || force, e);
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
  if (s == DML_OK && !matched && !same && !unpinned) {
    if (!tag) s = dml_txn_write_ref(txn, remote, name, &in.root, expected == NULL, e);
    else if (remote == NULL) s = dml_txn_tag_create(txn, name, &in.root, e);
    else s = dml_txn_tracking_tag_advance_expected(txn, *remote, name, &in.root, expected, e);
  }
  if (s == DML_OK && !matched && operation != NULL)
    s = dml_txn_create_push_receipt(txn, *operation, (dml_bytes){receipt.data, receipt.len}, e);
  if (s == DML_OK && (pruned != 0 || (!matched && (!same || operation != NULL))))
    s = dml_txn_commit(&txn, e);
  dml_txn_abort(&txn); dml_buffer_free(&receipt);
  disk_close(&in.index); if (in.spool != NULL) fclose(in.spool); free(in.buffer);
  if (s == DML_OK) { *out = in.root; dml_error_clear(e); }
  return s;
}
dml_status dml_repo_import_file(dml_repo *repo, const char *path, const char *scratch,
                                 dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, (dml_bytes){0}, NULL, NULL, false, true, false, false, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_staged(dml_repo *repo, const char *path, const char *scratch,
                                        dml_bytes name, dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, NULL, NULL, true, false, false, false, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_expected(dml_repo *repo, const char *path, const char *scratch,
                                         dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, NULL, false, false, false, false, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_expected_force(dml_repo *repo, const char *path, const char *scratch,
    dml_bytes name, const dml_object_id *expected, dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, NULL, false, false, false, true, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_incremental_file_expected_receipt(dml_repo *repo, const char *path,
                                                             const char *scratch, dml_bytes name,
                                                             const dml_object_id *expected,
                                                             dml_bytes operation, bool force,
                                                             uint64_t now, uint64_t ttl,
                                                             dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, expected, &operation, false, false, false, force, now, ttl, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_tracking(dml_repo *repo, const char *path, const char *scratch,
                                         dml_bytes remote, dml_bytes name, const dml_object_id *expected,
                                         dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, &remote, name, expected, NULL, false, false, false, false, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_tracking_tag(dml_repo *repo, const char *path, const char *scratch,
                                             dml_bytes remote, dml_bytes name, const dml_object_id *expected,
                                             dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, &remote, name, expected, NULL, false, false, true, false, 0, 0, NULL, NULL, out, e);
}
dml_status dml_repo_import_file_tracking_remote_expected(dml_repo *repo, const char *path,
    const char *scratch, dml_bytes remote, dml_bytes name, const dml_object_id *expected,
    dml_bytes backend, dml_bytes target, dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, &remote, name, expected, NULL, false, false, false, false, 0, 0,
                     &backend, &target, out, e);
}
dml_status dml_repo_import_file_tracking_tag_remote_expected(dml_repo *repo, const char *path,
    const char *scratch, dml_bytes remote, dml_bytes name, const dml_object_id *expected,
    dml_bytes backend, dml_bytes target, dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, &remote, name, expected, NULL, false, false, true, false, 0, 0,
                     &backend, &target, out, e);
}
dml_status dml_repo_import_incremental_file_tag_receipt(dml_repo *repo, const char *path,
                                                        const char *scratch, dml_bytes name,
                                                        dml_bytes operation, uint64_t now, uint64_t ttl,
                                                        dml_object_id *out, dml_error *e) {
  return import_file(repo, path, scratch, NULL, name, NULL, &operation, true, false, true, false, now, ttl, NULL, NULL, out, e);
}
/* Root-specific commit-parent reachability. Membership in the multi-root
 * object union is NOT an ancestry proof for a particular head update. */
static dml_status require_ancestor(file_input *in, const dml_object_id *target,
    const dml_object_id *old, uint16_t generation, dml_error *e) {
  object_meta meta; bool found;
  dml_status s = meta_get(&in->index, DML_REC_COMMIT, target, &meta, &found, e);
  if (s != DML_OK) return s;
  if (!found) return fail(e, DML_INVALID_PAYLOAD, "batch target is not a stream root");
  uint64_t order = meta.order;
  meta.ancestor = generation;
  s = meta_put(&in->index, DML_REC_COMMIT, target, &meta, e);
  for (uint64_t i = order + 1; s == DML_OK && i != 0;) {
    --i; dml_record_type type; dml_object_id id;
    s = indexed_record(in, i, &type, &id, &meta, e);
    if (s != DML_OK || type != DML_REC_COMMIT || meta.ancestor != generation) continue;
    if (equal_id(&id, old)) return DML_OK;
    dml_object_refs refs; dml_object_id parent; dml_record_type dependency;
    dml_object_refs_init(&refs, in->buffer, type);
    while (s == DML_OK && dml_object_refs_next(&refs, &dependency, &parent)) {
      if (dependency != DML_REC_COMMIT) continue;
      s = meta_get(&in->index, dependency, &parent, &meta, &found, e);
      if (s == DML_OK && !found) s = fail(e, DML_INTEGRITY_ERROR, "missing indexed parent");
      if (s == DML_OK) { meta.ancestor = generation; s = meta_put(&in->index, dependency, &parent, &meta, e); }
    }
    if (s == DML_OK) s = disk_flush(&in->index, e);
  }
  return s != DML_OK ? s : fail(e, DML_INVALID_STATE, "batch head would not fast-forward");
}
static dml_status batch_roots(file_input *in, const dml_ref_update *updates, size_t count, dml_error *e) {
  bool used[DML_REF_BATCH_MAX] = {0};
  for (size_t i = 0; i < count; ++i) {
    if (updates[i].target == NULL) continue;
    bool found = false;
    for (uint32_t j = 0; j < in->root_count; ++j)
      if (equal_id(updates[i].target, &in->roots[j])) { used[j] = true; found = true; }
    if (!found) return fail(e, DML_INVALID_PAYLOAD, "batch target missing from stream roots");
  }
  for (uint32_t j = 0; j < in->root_count; ++j)
    if (!used[j]) return fail(e, DML_INVALID_PAYLOAD, "stream root not targeted by batch");
  return DML_OK;
}
static dml_status batch_file(dml_repo *repo, const char *path, const char *scratch,
    const dml_bytes *remote, const dml_ref_update *updates, size_t count,
    const dml_bytes *operation, uint64_t now, uint64_t ttl,
    const dml_bytes *backend, const dml_bytes *target, dml_error *e) {
  if (path == NULL) return fail(e, DML_INVALID_ARGUMENT, "batch stream path required");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK) s = dml_ref_updates_validate(updates, count, remote == NULL, e);
  if (s == DML_OK && remote != NULL && count == 0)
    s = fail(e, DML_INVALID_ARGUMENT, "tracking receive requires at least one update");
  for (size_t i = 0; s == DML_OK && remote != NULL && i < count; ++i)
    if (updates[i].op != DML_REF_PUT) s = fail(e, DML_INVALID_ARGUMENT, "tracking batch permits PUT only");
  if (s == DML_OK && operation != NULL) s = dml_name_validate(*operation, e);
  if (s == DML_OK && remote != NULL) s = dml_name_validate(*remote, e);
  if (s == DML_OK && backend != NULL) s = dml_name_validate(*backend, e);
  if (s == DML_OK && target != NULL) s = dml_validate_remote_target(*target, e);
  if (s != DML_OK) return s;
  file_input in = {0};
  s = parse_file(&in, path, scratch, e);
  if (s == DML_OK) s = batch_roots(&in, updates, count, e);
  dml_buffer receipt = {0};
  if (s == DML_OK && operation != NULL)
    s = dml_push_receipt_encode(updates, count, (dml_bytes){in.digest, 32}, now, &receipt, e);
  dml_txn *txn = NULL; bool matched = false; size_t pruned = 0;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_WRITE, &txn, e);
  if (s == DML_OK && operation != NULL && ttl > 0 && now > ttl)
    s = dml_txn_push_receipt_prune_older_than(txn, now - ttl - 1, &pruned, e);
  if (s == DML_OK && backend != NULL) {
    dml_buffer actual_backend = {0}, actual_target = {0};
    s = dml_txn_remote_get(txn, *remote, &actual_backend, &actual_target, e);
    if (s == DML_NOT_FOUND) s = fail(e, DML_INVALID_STATE, "pinned remote definition was deleted");
    else if (s == DML_OK && (actual_backend.len != backend->len || actual_target.len != target->len ||
        memcmp(actual_backend.data, backend->data, backend->len) != 0 ||
        memcmp(actual_target.data, target->data, target->len) != 0))
      s = fail(e, DML_INVALID_STATE, "pinned remote definition changed");
    dml_buffer_free(&actual_backend); dml_buffer_free(&actual_target);
  }
  if (s == DML_OK && operation != NULL)
    s = dml_txn_match_push_receipt(txn, *operation, (dml_bytes){receipt.data, receipt.len}, &matched, e);
  /* Complete ALL guards and no-repair checks before any repository insertion. */
  for (size_t i = 0; s == DML_OK && !matched && i < count; ++i) {
    const dml_ref_update *u = &updates[i]; dml_object_id actual;
    s = dml_txn_read_typed_ref_id(txn, remote, u->kind == DML_REF_TAG, u->name, &actual, e);
    if (s == DML_NOT_FOUND && u->expected == NULL) { s = DML_OK; dml_error_clear(e); }
    else if (s == DML_NOT_FOUND || (s == DML_OK &&
        (u->expected == NULL || !equal_id(&actual, u->expected))))
      s = fail(e, DML_INVALID_STATE, "batch ref differs from saved expectation");
  }
  for (size_t i = 0; s == DML_OK && !matched && i < count; ++i) {
    const dml_ref_update *u = &updates[i];
    if (u->expected == NULL || u->op == DML_REF_DELETE) continue;
    s = require_old(&in, txn, u->expected, true, e);
    if (s == DML_OK && remote == NULL && u->op == DML_REF_PUT && u->kind == DML_REF_HEAD)
      s = require_ancestor(&in, u->target, u->expected, (uint16_t)(i + 1), e);
  }
  for (uint64_t i = 0; s == DML_OK && !matched && i < in.count; ++i) {
    dml_record_type type; dml_object_id id; object_meta meta;
    s = indexed_record(&in, i, &type, &id, &meta, e);
    if (s == DML_OK && !meta.must_exist) {
      s = dml_txn_store_validated_object(txn, type, &id, (dml_bytes){in.buffer, meta.length}, e);
      if (s == DML_OK) s = dml_txn_spill_transfer(txn, e);
    }
  }
  for (size_t i = 0; s == DML_OK && !matched && i < count; ++i) {
    const dml_ref_update *u = &updates[i];
    if (u->op == DML_REF_DELETE) {
      s = u->kind == DML_REF_TAG ? dml_txn_tag_delete_expected(txn, u->name, u->expected, e)
        : dml_txn_ref_delete_expected(txn, u->name, u->expected, e);
    } else if (u->expected == NULL || !equal_id(u->expected, u->target)) {
      if (remote != NULL) s = u->kind == DML_REF_TAG
        ? dml_txn_tracking_tag_advance_expected(txn, *remote, u->name, u->target, u->expected, e)
        : dml_txn_tracking_ref_advance_expected(txn, *remote, u->name, u->target, u->expected, e);
      else if (u->kind == DML_REF_TAG) s = dml_txn_tag_create(txn, u->name, u->target, e);
      else s = dml_txn_write_ref(txn, NULL, u->name, u->target, u->expected == NULL, e);
    }
  }
  if (s == DML_OK && !matched && operation != NULL)
    s = dml_txn_create_push_receipt(txn, *operation, (dml_bytes){receipt.data, receipt.len}, e);
  if (s == DML_OK && (pruned != 0 || !matched)) s = dml_txn_commit(&txn, e);
  dml_txn_abort(&txn); dml_buffer_free(&receipt);
  disk_close(&in.index); if (in.spool != NULL) fclose(in.spool); free(in.buffer);
  if (s == DML_OK) dml_error_clear(e);
  return s;
}
dml_status dml_repo_apply_batch_file_receipt(dml_repo *repo, const char *path,
    const char *scratch, const dml_ref_update *updates, size_t count, dml_bytes operation,
    uint64_t now, uint64_t ttl, dml_error *e) {
  return batch_file(repo, path, scratch, NULL, updates, count, &operation, now, ttl, NULL, NULL, e);
}
dml_status dml_repo_import_file_tracking_batch_remote_expected(dml_repo *repo,
    const char *path, const char *scratch, dml_bytes remote, const dml_ref_update *updates,
    size_t count, dml_bytes backend, dml_bytes target, dml_error *e) {
  return batch_file(repo, path, scratch, &remote, updates, count, NULL, 0, 0, &backend, &target, e);
}
dml_status dml_repo_lookup_batch_push_receipt(dml_repo *repo, dml_bytes operation,
    const dml_ref_update *updates, size_t count, dml_bytes stream_hash, dml_error *e) {
  if (stream_hash.data == NULL || stream_hash.len != DML_SHA256_SIZE)
    return fail(e, DML_INVALID_ARGUMENT, "batch lookup requires SHA256 digest");
  dml_status s = dml_repo_transfer_ready(repo, e);
  dml_buffer receipt = {0};
  if (s == DML_OK) s = dml_push_receipt_encode(updates, count, stream_hash, 0, &receipt, e);
  if (s == DML_OK) s = dml_name_validate(operation, e);
  dml_txn *txn = NULL; bool matched = false;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_READ, &txn, e);
  if (s == DML_OK) s = dml_txn_match_push_receipt(txn, operation, (dml_bytes){receipt.data, receipt.len}, &matched, e);
  dml_txn_abort(&txn); dml_buffer_free(&receipt);
  if (s == DML_OK && !matched) s = fail(e, DML_NOT_FOUND, "batch receipt not found as of read");
  if (s == DML_OK) dml_error_clear(e);
  return s;
}

static dml_status lookup_file_push_receipt(dml_repo *repo, dml_bytes operation,
                                           dml_bytes name, const dml_object_id *expected,
                                           const dml_object_id *root, dml_bytes hash, bool tag, bool force,
                                           dml_object_id *out, dml_error *e) {
  if (root == NULL || out == NULL || hash.data == NULL || hash.len != DML_SHA256_SIZE)
    return fail(e, DML_INVALID_ARGUMENT, "file receipt lookup requires root, digest and output");
  if (force && (tag || expected == NULL))
    return fail(e, DML_INVALID_ARGUMENT, "force requires a guarded head update");
  dml_status s = dml_repo_transfer_ready(repo, e);
  if (s == DML_OK) s = dml_name_validate(operation, e);
  if (s == DML_OK) s = dml_name_validate(name, e);
  dml_ref_update update = {tag ? DML_REF_TAG : DML_REF_HEAD, name,
    force ? DML_REF_FORCE_PUT : DML_REF_PUT, expected, root};
  dml_buffer receipt = {0};
  if (s == DML_OK) s = dml_push_receipt_encode(&update, 1, hash, 0, &receipt, e);
  dml_txn *txn = NULL; bool matches = false;
  if (s == DML_OK) s = dml_txn_begin(repo, DML_TXN_READ, &txn, e);
  if (s == DML_OK) s = dml_txn_match_push_receipt(txn, operation, (dml_bytes){receipt.data, receipt.len}, &matches, e);
  dml_txn_abort(&txn); dml_buffer_free(&receipt);
  if (s == DML_OK && !matches) s = fail(e, DML_NOT_FOUND, "file push receipt not found as of read");
  if (s == DML_OK) { *out = *root; dml_error_clear(e); }
  return s;
}
dml_status dml_repo_lookup_incremental_file_push_receipt(dml_repo *repo, dml_bytes operation,
                                                        dml_bytes name, const dml_object_id *expected,
                                                        const dml_object_id *root, dml_bytes hash, bool force,
                                                        dml_object_id *out, dml_error *e) {
  return lookup_file_push_receipt(repo, operation, name, expected, root, hash, false, force, out, e);
}
dml_status dml_repo_lookup_incremental_file_tag_push_receipt(dml_repo *repo, dml_bytes operation,
                                                            dml_bytes name, const dml_object_id *root,
                                                            dml_bytes hash, dml_object_id *out, dml_error *e) {
  return lookup_file_push_receipt(repo, operation, name, NULL, root, hash, true, false, out, e);
}

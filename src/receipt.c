#include <stdlib.h>
#include <string.h>

#include "dml/repo.h"
#include "encoding.h"
#include "error_internal.h"
#include "repo_internal.h"
#include "repo_storage.h"

#define RECEIPT_HEADER 80u
#define DESCRIPTOR_FIXED 38u
#define RECEIPT_MAX (RECEIPT_HEADER + DML_REF_BATCH_MAX * (DESCRIPTOR_FIXED + DML_NAME_MAX_SIZE))
static const char receipt_prefix[] = "meta/push-receipts/";
#define RECEIPT_KEY_MAX (sizeof(receipt_prefix) - 1 + DML_NAME_MAX_SIZE)

struct dml_push_receipt_view {
  dml_bytes bytes;
  size_t offsets[DML_REF_BATCH_MAX];
  dml_push_receipt_info info;
};

static dml_status invalid(dml_error *e, const char *message) {
  return dml_set_error(e, DML_INVALID_ARGUMENT, 0, message);
}
static bool overlaps(const void *a, size_t alen, const void *b, size_t blen) {
  if (alen == 0 || blen == 0) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < alen : x - y < blen;
}
static bool aliases_updates(const dml_ref_update *updates, size_t count, const void *out, size_t size) {
  if (overlaps(updates, count * sizeof(*updates), out, size)) return true;
  for (size_t i = 0; i < count; ++i) {
    const dml_ref_update *u = &updates[i];
    if (overlaps(u->name.data, u->name.len, out, size) ||
        (u->expected != NULL && overlaps(u->expected, sizeof(*u->expected), out, size)) ||
        (u->target != NULL && overlaps(u->target, sizeof(*u->target), out, size))) return true;
  }
  return false;
}
static int compare_updates(const void *a, const void *b) {
  const dml_ref_update *x = *(const dml_ref_update *const *)a;
  const dml_ref_update *y = *(const dml_ref_update *const *)b;
  if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
  size_t n = x->name.len < y->name.len ? x->name.len : y->name.len;
  int order = memcmp(x->name.data, y->name.data, n);
  return order != 0 ? order : x->name.len < y->name.len ? -1 : x->name.len > y->name.len;
}
static dml_status sort_updates(const dml_ref_update *updates, size_t count, bool publication,
    const dml_ref_update **sorted, dml_error *e) {
  if (count > DML_REF_BATCH_MAX || (count != 0 && updates == NULL) || (publication && count == 0))
    return invalid(e, "descriptor count must be 1..256 (tracking permits empty)");
  for (size_t i = 0; i < count; ++i) {
    const dml_ref_update *u = &updates[i]; sorted[i] = u;
    dml_status s = dml_name_validate(u->name, e);
    if (s != DML_OK) return s;
    if ((u->kind != DML_REF_HEAD && u->kind != DML_REF_TAG) ||
        (u->op != DML_REF_PUT && u->op != DML_REF_FORCE_PUT && u->op != DML_REF_DELETE) ||
        (u->op == DML_REF_DELETE ? u->expected == NULL || u->target != NULL : u->target == NULL) ||
        (u->op == DML_REF_FORCE_PUT && (u->kind != DML_REF_HEAD || u->expected == NULL)) ||
        (publication && u->kind == DML_REF_TAG && u->op == DML_REF_PUT && u->expected != NULL))
      return invalid(e, "invalid ref descriptor");
  }
  qsort(sorted, count, sizeof(*sorted), compare_updates);
  for (size_t i = 1; i < count; ++i)
    if (compare_updates(&sorted[i - 1], &sorted[i]) == 0) return invalid(e, "duplicate ref descriptor");
  return DML_OK;
}
dml_status dml_ref_updates_validate(const dml_ref_update *updates, size_t count,
                                    bool publication, dml_error *e) {
  const dml_ref_update *sorted[DML_REF_BATCH_MAX];
  dml_status s = sort_updates(updates, count, publication, sorted, e);
  if (s == DML_OK) dml_error_clear(e);
  return s;
}
static size_t encode_descriptor(const dml_ref_update *u, uint8_t *p) {
  p[0] = (uint8_t)u->kind; p[1] = (uint8_t)u->op;
  dml_write_u16_le(p + 2, (uint16_t)u->name.len);
  memcpy(p + 4, u->name.data, u->name.len);
  uint8_t *ids = p + 4 + u->name.len;
  memset(ids, 0, 34); ids[0] = u->expected != NULL; ids[17] = u->target != NULL;
  if (u->expected != NULL) memcpy(ids + 1, u->expected->bytes, 16);
  if (u->target != NULL) memcpy(ids + 18, u->target->bytes, 16);
  return DESCRIPTOR_FIXED + u->name.len;
}
dml_status dml_ref_updates_digest(const dml_ref_update *updates, size_t count,
                                   uint8_t digest[32], dml_error *e) {
  if (digest == NULL) return invalid(e, "descriptor digest requires output");
  const dml_ref_update *sorted[DML_REF_BATCH_MAX];
  dml_status s = sort_updates(updates, count, false, sorted, e);
  if (s != DML_OK) return s;
  if (aliases_updates(updates, count, digest, 32)) return invalid(e, "descriptor digest output overlaps input");
  dml_sha256_context hash; dml_sha256_init(&hash);
  uint8_t descriptor[DESCRIPTOR_FIXED + DML_NAME_MAX_SIZE], result[32];
  for (size_t i = 0; i < count; ++i)
    dml_sha256_update(&hash, descriptor, encode_descriptor(sorted[i], descriptor));
  dml_sha256_final(&hash, result); memcpy(digest, result, 32);
  dml_error_clear(e); return DML_OK;
}
dml_status dml_push_receipt_encode(const dml_ref_update *updates, size_t count,
    dml_bytes stream_hash, uint64_t created_at, dml_buffer *out, dml_error *e) {
  if (out == NULL || stream_hash.data == NULL || stream_hash.len != 32)
    return invalid(e, "receipt encode requires digest and empty output buffer");
  const dml_ref_update *sorted[DML_REF_BATCH_MAX];
  dml_status s = sort_updates(updates, count, true, sorted, e);
  if (s != DML_OK) return s;
  if (aliases_updates(updates, count, out, sizeof(*out)) ||
      overlaps(stream_hash.data, stream_hash.len, out, sizeof(*out)))
    return invalid(e, "receipt output overlaps input");
  if (out->data != NULL || out->len != 0) return invalid(e, "receipt encode requires empty output buffer");
  size_t size = RECEIPT_HEADER;
  for (size_t i = 0; i < count; ++i) size += DESCRIPTOR_FIXED + sorted[i]->name.len;
  uint8_t *bytes = malloc(size);
  if (bytes == NULL) return dml_set_error(e, DML_OUT_OF_MEMORY, 0, "allocating receipt bytes");
  memcpy(bytes, "DMLP\1\1", 6); dml_write_u16_le(bytes + 6, (uint16_t)count);
  dml_write_u64_le(bytes + 8, created_at); memcpy(bytes + 48, stream_hash.data, 32);
  size_t offset = RECEIPT_HEADER;
  for (size_t i = 0; i < count; ++i) offset += encode_descriptor(sorted[i], bytes + offset);
  dml_sha256(bytes + RECEIPT_HEADER, size - RECEIPT_HEADER, bytes + 16);
  *out = (dml_buffer){bytes, size}; dml_error_clear(e); return DML_OK;
}

static void decode_descriptor(const uint8_t *p, dml_push_receipt_update *u) {
  memset(u, 0, sizeof(*u));
  u->kind = (dml_ref_kind)p[0]; u->op = (dml_ref_update_op)p[1];
  u->name = (dml_bytes){p + 4, dml_read_u16_le(p + 2)};
  const uint8_t *ids = p + 4 + u->name.len;
  u->expected_present = ids[0] != 0; u->target_present = ids[17] != 0;
  memcpy(u->expected.bytes, ids + 1, 16); memcpy(u->target.bytes, ids + 18, 16);
}
static bool validate_receipt(dml_bytes bytes, dml_push_receipt_view *view) {
  if (bytes.data == NULL || bytes.len < RECEIPT_HEADER || bytes.len > RECEIPT_MAX ||
      memcmp(bytes.data, "DMLP\1\1", 6) != 0) return false;
  size_t count = dml_read_u16_le(bytes.data + 6);
  if (count == 0 || count > DML_REF_BATCH_MAX) return false;
  uint8_t digest[32]; dml_sha256(bytes.data + 80, bytes.len - 80, digest);
  if (memcmp(digest, bytes.data + 16, 32) != 0) return false;
  size_t offset = RECEIPT_HEADER; dml_push_receipt_update previous = {0};
  static const uint8_t absent[16] = {0};
  for (size_t i = 0; i < count; ++i) {
    if (bytes.len - offset < DESCRIPTOR_FIXED) return false;
    const uint8_t *p = bytes.data + offset;
    size_t name_len = dml_read_u16_le(p + 2);
    if (name_len > bytes.len - offset - DESCRIPTOR_FIXED) return false;
    dml_push_receipt_update u; decode_descriptor(p, &u);
    const uint8_t *ids = p + 4 + name_len;
    if (ids[0] > 1 || ids[17] > 1 ||
        (!u.expected_present && memcmp(ids + 1, absent, 16) != 0) ||
        (!u.target_present && memcmp(ids + 18, absent, 16) != 0)) return false;
    dml_ref_update descriptor = {u.kind, u.name, u.op,
      u.expected_present ? &u.expected : NULL, u.target_present ? &u.target : NULL};
    if (dml_ref_updates_validate(&descriptor, 1, true, NULL) != DML_OK) return false;
    if (i != 0) {
      dml_ref_update old = {.kind = previous.kind, .name = previous.name};
      const dml_ref_update *a = &old, *b = &descriptor;
      if (compare_updates(&a, &b) >= 0) return false;
    }
    if (view != NULL) {
      view->offsets[i] = offset;
      if (u.target_present) {
        size_t j = 0;
        while (j < view->info.root_count && memcmp(view->info.roots[j].bytes, u.target.bytes, 16) < 0) ++j;
        if (j == view->info.root_count || memcmp(view->info.roots[j].bytes, u.target.bytes, 16) != 0) {
          memmove(&view->info.roots[j + 1], &view->info.roots[j],
            (view->info.root_count - j) * sizeof(dml_object_id));
          view->info.roots[j] = u.target; ++view->info.root_count;
        }
      }
    }
    offset += DESCRIPTOR_FIXED + name_len; previous = u;
  }
  if (offset != bytes.len) return false;
  if (view != NULL) {
    view->bytes = bytes; view->info.created_at = dml_read_u64_le(bytes.data + 8);
    view->info.update_count = count;
    memcpy(view->info.updates_sha256, bytes.data + 16, 32);
    memcpy(view->info.stream_sha256, bytes.data + 48, 32);
  }
  return true;
}
bool dml_push_receipt_valid(dml_bytes bytes) { return validate_receipt(bytes, NULL); }
dml_status dml_push_receipt_view_open(dml_bytes bytes, dml_push_receipt_view **out, dml_error *e) {
  if (out == NULL || overlaps(bytes.data, bytes.len, out, sizeof(*out)) || *out != NULL)
    return invalid(e, "receipt view requires distinct empty output handle");
  if (!validate_receipt(bytes, NULL)) return invalid(e, "receipt must be complete valid DMLP v1 bytes");
  dml_push_receipt_view *view = calloc(1, sizeof(*view));
  if (view == NULL) return dml_set_error(e, DML_OUT_OF_MEMORY, 0, "allocating receipt view");
  (void)validate_receipt(bytes, view); *out = view; dml_error_clear(e); return DML_OK;
}
void dml_push_receipt_view_close(dml_push_receipt_view **view) {
  if (view != NULL) { free(*view); *view = NULL; }
}
static bool overlaps_view(const dml_push_receipt_view *view, const void *out, size_t size) {
  return overlaps(view, sizeof(*view), out, size) || overlaps(view->bytes.data, view->bytes.len, out, size);
}
dml_status dml_push_receipt_view_info(const dml_push_receipt_view *view,
    dml_push_receipt_info *out, dml_error *e) {
  if (view == NULL || out == NULL || overlaps_view(view, out, sizeof(*out)))
    return invalid(e, "receipt info requires distinct valid output");
  *out = view->info; dml_error_clear(e); return DML_OK;
}
dml_status dml_push_receipt_view_next(const dml_push_receipt_view *view,
    size_t *position, dml_push_receipt_update *out, bool *found, dml_error *e) {
  if (view == NULL || position == NULL || out == NULL || found == NULL ||
      overlaps_view(view, position, sizeof(*position)) || overlaps_view(view, out, sizeof(*out)) ||
      overlaps_view(view, found, sizeof(*found)) || overlaps(position, sizeof(*position), out, sizeof(*out)) ||
      overlaps(position, sizeof(*position), found, sizeof(*found)) || overlaps(out, sizeof(*out), found, sizeof(*found)) ||
      *position > view->info.update_count) return invalid(e, "invalid receipt descriptor cursor outputs");
  if (*position == view->info.update_count) *found = false;
  else { decode_descriptor(view->bytes.data + view->offsets[*position], out); ++*position; *found = true; }
  dml_error_clear(e); return DML_OK;
}

static MDB_val receipt_key(dml_bytes id, uint8_t key[RECEIPT_KEY_MAX]) {
  size_t prefix = sizeof(receipt_prefix) - 1;
  memcpy(key, receipt_prefix, prefix); memcpy(key + prefix, id.data, id.len);
  return (MDB_val){prefix + id.len, key};
}
static dml_status check_flags(dml_txn *txn, dml_error *e) {
  unsigned flags; int code = mdb_dbi_flags(txn->native, txn->repo->dbi, &flags);
  if (code != MDB_SUCCESS) return dml_storage_error(e, code, "reading receipt database flags");
  if (flags != 0) return dml_set_error(e, DML_INTEGRITY_ERROR, 0, "unsupported receipt database flags");
  return DML_OK;
}
static dml_status read_receipt(dml_txn *txn, MDB_val *key, MDB_val *value, dml_error *e) {
  dml_status s = check_flags(txn, e); if (s != DML_OK) return s;
  int code = mdb_get(txn->native, txn->repo->dbi, key, value);
  if (code == MDB_NOTFOUND) return dml_set_error(e, DML_NOT_FOUND, code, "push receipt was not found");
  if (code != MDB_SUCCESS) return dml_storage_error(e, code, "reading push receipt");
  if (!dml_push_receipt_valid((dml_bytes){value->mv_data, value->mv_size}))
    return dml_set_error(e, DML_INTEGRITY_ERROR, 0, "malformed push receipt");
  return DML_OK;
}
dml_status dml_txn_push_receipt_get(dml_txn *txn, dml_bytes id, dml_buffer *out, dml_error *e) {
  if (txn == NULL || out == NULL || out->data != NULL || out->len != 0)
    return invalid(e, "receipt get requires an empty output buffer");
  dml_status s = dml_name_validate(id, e); if (s != DML_OK) return s;
  uint8_t key_data[RECEIPT_KEY_MAX]; MDB_val key = receipt_key(id, key_data), value;
  s = read_receipt(txn, &key, &value, e); if (s != DML_OK) return s;
  uint8_t *copy = malloc(value.mv_size);
  if (copy == NULL) return dml_set_error(e, DML_OUT_OF_MEMORY, 0, "copying push receipt");
  memcpy(copy, value.mv_data, value.mv_size); *out = (dml_buffer){copy, value.mv_size};
  dml_error_clear(e); return DML_OK;
}
dml_status dml_txn_push_receipt_list(dml_txn *txn, dml_push_receipt_visitor visitor,
                                      void *context, dml_error *e) {
  if (txn == NULL || visitor == NULL) return invalid(e, "invalid receipt list arguments");
  dml_status s = check_flags(txn, e); if (s != DML_OK) return s;
  MDB_cursor *cursor = NULL; int code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
  if (code != MDB_SUCCESS) return dml_storage_error(e, code, "opening receipt list cursor");
  size_t prefix = sizeof(receipt_prefix) - 1;
  MDB_val key = {prefix, (void *)receipt_prefix}, value;
  for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
       code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
    if (key.mv_size < prefix || memcmp(key.mv_data, receipt_prefix, prefix) != 0) break;
    dml_bytes id = {(const uint8_t *)key.mv_data + prefix, key.mv_size - prefix};
    dml_bytes bytes = {value.mv_data, value.mv_size};
    if (dml_name_validate(id, NULL) != DML_OK || !dml_push_receipt_valid(bytes)) {
      s = dml_set_error(e, DML_INTEGRITY_ERROR, 0, "malformed push receipt key or value"); break;
    }
    s = visitor(context, id, bytes, e); if (s != DML_OK) break;
  }
  mdb_cursor_close(cursor);
  if (s == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND)
    s = dml_storage_error(e, code, "listing push receipts");
  if (s == DML_OK) dml_error_clear(e);
  return s;
}
dml_status dml_txn_push_receipt_delete_expected(dml_txn *txn, dml_bytes id,
                                                 dml_bytes expected, dml_error *e) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(e, DML_INVALID_STATE, 0, "transaction is not writable");
  dml_status s = dml_name_validate(id, e);
  if (s == DML_OK && !dml_push_receipt_valid(expected)) s = invalid(e, "expected receipt must be valid DMLP v1 bytes");
  uint8_t key_data[RECEIPT_KEY_MAX]; MDB_val key, value;
  if (s == DML_OK) { key = receipt_key(id, key_data); s = read_receipt(txn, &key, &value, e); }
  if (s == DML_OK && (value.mv_size != expected.len || memcmp(value.mv_data, expected.data, expected.len) != 0))
    s = dml_set_error(e, DML_INVALID_STATE, 0, "push receipt differs from expected bytes");
  if (s == DML_OK) {
    int code = mdb_del(txn->native, txn->repo->dbi, &key, NULL);
    if (code != MDB_SUCCESS) s = dml_storage_error(e, code, "deleting push receipt");
  }
  if (s != DML_OK) txn->poisoned = 1; else dml_error_clear(e);
  return s;
}
dml_status dml_txn_push_receipt_prune_older_than(dml_txn *txn, uint64_t cutoff,
                                                size_t *removed, dml_error *e) {
  if (txn == NULL || txn->mode != DML_TXN_WRITE || txn->poisoned)
    return dml_set_error(e, DML_INVALID_STATE, 0, "transaction is not writable");
  dml_status s = removed == NULL ? invalid(e, "prune requires removed output") : check_flags(txn, e);
  MDB_cursor *cursor = NULL; int code = MDB_SUCCESS;
  if (s == DML_OK) {
    code = mdb_cursor_open(txn->native, txn->repo->dbi, &cursor);
    if (code != MDB_SUCCESS) s = dml_storage_error(e, code, "opening receipt pruning cursor");
  }
  size_t count = 0, prefix = sizeof(receipt_prefix) - 1;
  MDB_val key = {prefix, (void *)receipt_prefix}, value;
  if (s == DML_OK) {
    for (code = mdb_cursor_get(cursor, &key, &value, MDB_SET_RANGE); code == MDB_SUCCESS;
         code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT)) {
      if (key.mv_size < prefix || memcmp(key.mv_data, receipt_prefix, prefix) != 0) break;
      dml_bytes id = {(const uint8_t *)key.mv_data + prefix, key.mv_size - prefix};
      if (dml_name_validate(id, NULL) != DML_OK || !dml_push_receipt_valid((dml_bytes){value.mv_data, value.mv_size})) {
        s = dml_set_error(e, DML_INTEGRITY_ERROR, 0, "malformed push receipt key or value"); break;
      }
      if (dml_read_u64_le((const uint8_t *)value.mv_data + 8) <= cutoff) {
        code = mdb_cursor_del(cursor, 0);
        if (code != MDB_SUCCESS) { s = dml_storage_error(e, code, "pruning push receipt"); break; }
        ++count;
      }
    }
    if (s == DML_OK && code != MDB_SUCCESS && code != MDB_NOTFOUND)
      s = dml_storage_error(e, code, "scanning push receipts");
  }
  if (cursor != NULL) mdb_cursor_close(cursor);
  if (s != DML_OK) txn->poisoned = 1; else { *removed = count; dml_error_clear(e); }
  return s;
}
dml_status dml_txn_match_push_receipt(dml_txn *txn, dml_bytes id, dml_bytes receipt,
                                      bool *matches, dml_error *e) {
  uint8_t key_data[RECEIPT_KEY_MAX]; MDB_val key = receipt_key(id, key_data), actual;
  dml_status s = read_receipt(txn, &key, &actual, e);
  if (s == DML_NOT_FOUND) { *matches = false; dml_error_clear(e); return DML_OK; }
  if (s != DML_OK) return s;
  if (actual.mv_size != receipt.len || memcmp(actual.mv_data, receipt.data, 8) != 0 ||
      memcmp((const uint8_t *)actual.mv_data + 16, receipt.data + 16, receipt.len - 16) != 0)
    return dml_set_error(e, DML_INVALID_STATE, 0, "push operation ID is already bound to another intent");
  *matches = true; dml_error_clear(e); return DML_OK;
}
dml_status dml_txn_create_push_receipt(dml_txn *txn, dml_bytes id, dml_bytes receipt, dml_error *e) {
  uint8_t key_data[RECEIPT_KEY_MAX]; MDB_val key = receipt_key(id, key_data), value = {receipt.len, (void *)receipt.data};
  int code = mdb_put(txn->native, txn->repo->dbi, &key, &value, MDB_NOOVERWRITE);
  return code == MDB_SUCCESS ? DML_OK : dml_storage_error(e, code, "creating push receipt");
}

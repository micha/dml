/* Public installed-header/archive consumer; independent DMLP v1 golden bytes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dml/dml.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "installed_receipts:%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) CHECK((x) == DML_OK)
static const uint8_t golden_hash[32] = {
  0x0a,0x9e,0x56,0x24,0x41,0xd6,0x49,0x1d,0xcb,0xa9,0x2d,0x21,0xe2,0x09,0xc8,0xa7,
  0x0f,0x09,0x2e,0x82,0xc0,0xff,0xad,0xa6,0xfb,0x87,0xf9,0xe4,0xe0,0x23,0x3b,0x70
};
static void hash_hex(uint8_t *out, const char *hex) {
  for (size_t i = 0; i < 32; ++i) {
    unsigned byte; CHECK(sscanf(hex + i * 2, "%2x", &byte) == 1); out[i] = (uint8_t)byte;
  }
}
static void rejected(dml_bytes bytes) {
  dml_push_receipt_view *view = NULL;
  CHECK(dml_push_receipt_view_open(bytes, &view, NULL) == DML_INVALID_ARGUMENT && view == NULL);
}
int main(void) {
  dml_object_id root, old; memset(root.bytes, 0x11, 16); memset(old.bytes, 0x22, 16);
  uint8_t stream[32]; memset(stream, 0x33, sizeof(stream));
  dml_bytes name = {(const uint8_t *)"a", 1}, digest = {stream, 32};
  dml_ref_update update = {DML_REF_HEAD, name, DML_REF_PUT, NULL, &root};
  uint8_t golden[119] = {'D','M','L','P',1,1,1};
  memset(golden + 8, 0xff, 8); memcpy(golden + 16, golden_hash, 32); memcpy(golden + 48, stream, 32);
  golden[82] = 1; golden[84] = 'a'; golden[102] = 1; memcpy(golden + 103, root.bytes, 16);
  dml_buffer bytes = {0}; OK(dml_push_receipt_encode(&update, 1, digest, UINT64_MAX, &bytes, NULL));
  CHECK(bytes.len == sizeof(golden) && memcmp(bytes.data, golden, sizeof(golden)) == 0);
  uint8_t hash[32]; OK(dml_ref_updates_digest(&update, 1, hash, NULL)); CHECK(memcmp(hash, golden_hash, 32) == 0);
  CHECK(dml_ref_updates_digest(NULL, 1, hash, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_ref_updates_digest(&update, 257, hash, NULL) == DML_INVALID_ARGUMENT);
  OK(dml_ref_updates_digest(NULL, 0, hash, NULL));
  CHECK(dml_ref_updates_digest(&update, 1, NULL, NULL) == DML_INVALID_ARGUMENT);
  dml_ref_update saved_input = update;
  CHECK(dml_ref_updates_digest(&update, 1, (uint8_t *)&update, NULL) == DML_INVALID_ARGUMENT);
  CHECK(saved_input.kind == update.kind && saved_input.op == update.op &&
    saved_input.name.data == update.name.data && saved_input.name.len == update.name.len &&
    saved_input.expected == update.expected && saved_input.target == update.target);
  union { dml_object_id id; uint8_t storage[32]; dml_buffer slot; } alias = {0};
  dml_ref_update aliased = update; aliased.target = &alias.id;
  CHECK(dml_ref_updates_digest(&aliased, 1, alias.storage, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_push_receipt_encode(&aliased, 1, digest, 0, &alias.slot, NULL) == DML_INVALID_ARGUMENT);
  CHECK(alias.slot.data == NULL && alias.slot.len == 0);
  uint8_t name_storage[32]; memset(name_storage, 'a', sizeof(name_storage));
  aliased = update; aliased.name = (dml_bytes){name_storage, sizeof(name_storage)};
  CHECK(dml_ref_updates_digest(&aliased, 1, name_storage, NULL) == DML_INVALID_ARGUMENT && name_storage[0] == 'a');
  CHECK(dml_push_receipt_encode(&update, 1, (dml_bytes){alias.storage, 32}, 0, &alias.slot, NULL) == DML_INVALID_ARGUMENT);
  dml_buffer occupied = {(uint8_t *)"x", 1};
  CHECK(dml_push_receipt_encode(&update, 1, digest, 0, &occupied, NULL) == DML_INVALID_ARGUMENT);
  CHECK(occupied.len == 1 && occupied.data[0] == 'x');
  dml_buffer empty = {0};
  CHECK(dml_push_receipt_encode(NULL, 0, digest, 0, &empty, NULL) == DML_INVALID_ARGUMENT && empty.data == NULL);
  CHECK(dml_push_receipt_encode(&update, 1, (dml_bytes){stream, 31}, 0, &empty, NULL) == DML_INVALID_ARGUMENT);
  dml_push_receipt_view *view = NULL;
  CHECK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len},
    (dml_push_receipt_view **)(void *)(bytes.data + 88), NULL) == DML_INVALID_ARGUMENT);
  CHECK(memcmp(bytes.data, golden, bytes.len) == 0);
  OK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL));
  CHECK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL) == DML_INVALID_ARGUMENT);
  dml_push_receipt_info info; OK(dml_push_receipt_view_info(view, &info, NULL));
  CHECK(info.created_at == UINT64_MAX && info.update_count == 1 && info.root_count == 1);
  CHECK(memcmp(info.updates_sha256, golden_hash, 32) == 0 && memcmp(info.stream_sha256, stream, 32) == 0);
  CHECK(memcmp(info.roots[0].bytes, root.bytes, 16) == 0);
  size_t position = 0; bool found = false; dml_push_receipt_update row;
  OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL));
  CHECK(found && position == 1 && row.kind == DML_REF_HEAD && row.op == DML_REF_PUT);
  CHECK(row.name.len == 1 && row.name.data[0] == 'a' && !row.expected_present && row.target_present);
  CHECK(row.name.data >= bytes.data && row.name.data < bytes.data + bytes.len);
  CHECK(memcmp(row.target.bytes, root.bytes, 16) == 0);
  dml_push_receipt_update saved = row;
  OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL));
  CHECK(!found && memcmp(&row, &saved, sizeof(row)) == 0 && position == 1);
  position = 2; found = true;
  CHECK(dml_push_receipt_view_next(view, &position, &row, &found, NULL) == DML_INVALID_ARGUMENT && found && position == 2);
  position = 0;
  CHECK(dml_push_receipt_view_next(view, &position, &row, (bool *)&position, NULL) == DML_INVALID_ARGUMENT && position == 0);
  CHECK(dml_push_receipt_view_next(view, &position, (dml_push_receipt_update *)bytes.data, &found, NULL) == DML_INVALID_ARGUMENT);
  CHECK(memcmp(bytes.data, golden, bytes.len) == 0);
  CHECK(dml_push_receipt_view_info(NULL, &info, NULL) == DML_INVALID_ARGUMENT && info.created_at == UINT64_MAX);
  dml_push_receipt_view_close(&view); CHECK(view == NULL); dml_push_receipt_view_close(&view); dml_push_receipt_view_close(NULL);
  CHECK(info.created_at == UINT64_MAX && memcmp(saved.target.bytes, root.bytes, 16) == 0);
  for (size_t n = 0; n < bytes.len; ++n) rejected((dml_bytes){bytes.data, n});
  const size_t damage[] = {0, 4, 5, 6, 7, 16, 80, 81, 82, 85, 86, 102};
  for (size_t i = 0; i < sizeof(damage) / sizeof(*damage); ++i) {
    bytes.data[damage[i]] ^= 0xff; rejected((dml_bytes){bytes.data, bytes.len}); bytes.data[damage[i]] ^= 0xff;
  }
  bytes.data[4] = 5; rejected((dml_bytes){bytes.data, bytes.len});
  bytes.data[4] = 6; rejected((dml_bytes){bytes.data, bytes.len}); bytes.data[4] = 1;
  uint8_t extra[159]; memcpy(extra, golden, sizeof(golden)); extra[119] = 0; rejected((dml_bytes){extra, 120});
  /* Valid digest over an invalid publication descriptor: tag with expectation. */
  memcpy(extra, golden, sizeof(golden)); extra[80] = 1; extra[85] = 1; memset(extra + 86, 0x22, 16);
  hash_hex(extra + 16, "d636e887d4bc82fdf6a182c7a4221f9eee97f34ea4cfe78d9235ba14ef64780b");
  rejected((dml_bytes){extra, 119});
  /* Correct digests for duplicate and reverse-sorted descriptors, independently calculated. */
  memcpy(extra, golden, sizeof(golden)); extra[6] = 2; memcpy(extra + 119, golden + 80, 39);
  hash_hex(extra + 16, "6f2012dc1ef5b5369acbeb372981c8536f4e4151f8e1c2d8ec95bca3e74e65a7");
  rejected((dml_bytes){extra, 158}); extra[84] = 'b';
  hash_hex(extra + 16, "efd2510ea56ad2a544c508a2edc1183d59d5ed3fc9c8705b53390fc4371d226a");
  rejected((dml_bytes){extra, 158}); dml_buffer_free(&bytes);
  /* Mixed operations, canonical ordering and deduplicated sorted put roots. */
  dml_ref_update mixed[] = {
    {DML_REF_TAG, name, DML_REF_DELETE, &old, NULL},
    {DML_REF_HEAD, {(const uint8_t *)"z", 1}, DML_REF_FORCE_PUT, &old, &root},
    {DML_REF_HEAD, name, DML_REF_PUT, NULL, &old}
  };
  OK(dml_push_receipt_encode(mixed, 3, digest, 0, &bytes, NULL));
  OK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL));
  OK(dml_push_receipt_view_info(view, &info, NULL)); CHECK(info.root_count == 2 && info.roots[0].bytes[0] == 0x11 && info.roots[1].bytes[0] == 0x22);
  position = 0; OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL)); CHECK(row.kind == DML_REF_HEAD && row.name.data[0] == 'a');
  OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL)); CHECK(row.op == DML_REF_FORCE_PUT && row.expected_present);
  OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL)); CHECK(row.kind == DML_REF_TAG && row.op == DML_REF_DELETE && !row.target_present);
  dml_push_receipt_view_close(&view); dml_buffer_free(&bytes);
  OK(dml_push_receipt_encode(mixed, 1, digest, 0, &bytes, NULL));
  OK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL));
  OK(dml_push_receipt_view_info(view, &info, NULL)); CHECK(info.root_count == 0);
  dml_push_receipt_view_close(&view); dml_buffer_free(&bytes);
  mixed[0] = update; mixed[1] = update;
  CHECK(dml_push_receipt_encode(mixed, 2, digest, 0, &bytes, NULL) == DML_INVALID_ARGUMENT && bytes.data == NULL);
  update.kind = DML_REF_TAG; update.expected = &old;
  OK(dml_ref_updates_digest(&update, 1, hash, NULL));
  CHECK(dml_push_receipt_encode(&update, 1, digest, 0, &bytes, NULL) == DML_INVALID_ARGUMENT);
  update.kind = DML_REF_HEAD; update.expected = NULL; update.op = DML_REF_FORCE_PUT;
  CHECK(dml_push_receipt_encode(&update, 1, digest, 0, &bytes, NULL) == DML_INVALID_ARGUMENT);
  /* Maximum canonical descriptor envelope: 256 full-length names. */
  char names[DML_REF_BATCH_MAX][129]; dml_ref_update maximum[DML_REF_BATCH_MAX];
  for (size_t i = 0; i < DML_REF_BATCH_MAX; ++i) {
    memset(names[i], 'x', 128); CHECK(snprintf(names[i] + 125, 4, "%03u", (unsigned)i) == 3);
    maximum[i] = (dml_ref_update){DML_REF_HEAD, {(const uint8_t *)names[i], 128}, DML_REF_PUT, NULL, &root};
  }
  OK(dml_push_receipt_encode(maximum, DML_REF_BATCH_MAX, digest, 0, &bytes, NULL));
  CHECK(bytes.len == 80 + 256 * 166 && bytes.len * 2 < 512 * 1024);
  OK(dml_push_receipt_view_open((dml_bytes){bytes.data, bytes.len}, &view, NULL));
  OK(dml_push_receipt_view_info(view, &info, NULL)); CHECK(info.update_count == 256 && info.root_count == 1);
  position = 0;
  for (size_t i = 0; i < 256; ++i) { OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL)); CHECK(found && row.name.len == 128); }
  OK(dml_push_receipt_view_next(view, &position, &row, &found, NULL)); CHECK(!found);
  dml_push_receipt_view_close(&view); dml_buffer_free(&bytes);
  puts("installed receipt v1 golden bytes, inspection, boundaries and 256 descriptors passed"); return 0;
}

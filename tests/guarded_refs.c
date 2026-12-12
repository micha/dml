/* Independent native guards-first/atomic local ACK boundaries and faults.
 * Raw corruption and all fault state are confined to this test executable. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lmdb.h>
#include "dml/dml.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "guarded_refs:%d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define OK(c) CHECK((c) == DML_OK)
static size_t fail_alloc, allocations, fail_put, puts_count, fail_del, dels_count;
static size_t fail_cursor_get, cursor_gets, fail_open_at, cursor_opens;
static bool fail_commit, fail_cursor_open, bad_flags;
static MDB_txn *captured_txn;
static MDB_dbi captured_db;
void *dml_guard_malloc(size_t n) { return fail_alloc && ++allocations == fail_alloc ? NULL : malloc(n); }
void *dml_guard_calloc(size_t n, size_t w) { return fail_alloc && ++allocations == fail_alloc ? NULL : calloc(n, w); }
void *dml_guard_realloc(void *p, size_t n) { return fail_alloc && ++allocations == fail_alloc ? NULL : realloc(p, n); }
int dml_guard_put(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v, unsigned f) {
  return ++puts_count == fail_put ? MDB_MAP_FULL : mdb_put(t, d, k, v, f);
}
int dml_guard_del(MDB_txn *t, MDB_dbi d, MDB_val *k, MDB_val *v) {
  return ++dels_count == fail_del ? MDB_MAP_FULL : mdb_del(t, d, k, v);
}
int dml_guard_commit(MDB_txn *t) {
  if (fail_commit) { mdb_txn_abort(t); return MDB_MAP_FULL; }
  return mdb_txn_commit(t);
}
int dml_guard_cursor_open(MDB_txn *t, MDB_dbi d, MDB_cursor **c) {
  ++cursor_opens;
  return fail_cursor_open || cursor_opens == fail_open_at ? MDB_BAD_TXN : mdb_cursor_open(t, d, c);
}
int dml_guard_cursor_get(MDB_cursor *c, MDB_val *k, MDB_val *v, MDB_cursor_op op) {
  return ++cursor_gets == fail_cursor_get ? MDB_BAD_TXN : mdb_cursor_get(c, k, v, op);
}
int dml_guard_flags(MDB_txn *t, MDB_dbi d, unsigned *flags) {
  captured_txn = t; captured_db = d;
  int code = mdb_dbi_flags(t, d, flags);
  if (code == MDB_SUCCESS && bad_flags) *flags = MDB_DUPSORT;
  return code;
}
static dml_bytes text(const char *s) { return (dml_bytes){(const uint8_t *)s, strlen(s)}; }
static bool same(dml_object_id a, dml_object_id b) { return memcmp(a.bytes, b.bytes, DML_OBJECT_ID_SIZE) == 0; }
static dml_ref_expected guard(dml_object_id id) { return (dml_ref_expected){true, id}; }
static const dml_ref_expected absent = {0};
static dml_remote_expected definition(void) {
  return (dml_remote_expected){true, text("filesystem"), text("{\"path\":\"local\"}")};
}
static dml_object_id object(dml_txn *tx, dml_object_input input) {
  dml_buffer packed = {0}; dml_object_id id;
  OK(dml_object_encode(&input, &packed, NULL));
  OK(dml_txn_put_object(tx, input.type, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
static dml_object_id number(dml_txn *tx, int64_t value) {
  dml_buffer packed = {0}; dml_object_id id;
  dml_datum_input in = {.kind = DML_DATUM_I64, .value.i64 = value};
  OK(dml_datum_encode(&in, &packed, NULL));
  OK(dml_txn_put_datum(tx, packed.data, packed.len, &id, NULL));
  dml_buffer_free(&packed); return id;
}
/* Capture through test-linked flags interception, not installed internals. */
static void capture(dml_txn *tx) {
  dml_repo_stats stats; OK(dml_txn_stats(tx, &stats, NULL));
}
static void raw(dml_txn *tx, const char *key, const void *data, size_t size) {
  capture(tx);
  MDB_val k = {strlen(key), (void *)key}, v = {size, (void *)data};
  CHECK(mdb_put(captured_txn, captured_db, &k, &v, 0) == MDB_SUCCESS);
}
static void remove_object(dml_txn *tx, dml_record_type kind, dml_object_id id) {
  capture(tx);
  char key[49]; const char *prefix = kind == DML_REC_TREE ? "objects/trees/" : "objects/commits/";
  size_t len = strlen(prefix); memcpy(key, prefix, len);
  OK(dml_object_id_format(&id, key + len, NULL));
  MDB_val k = {len + 32, key}; CHECK(mdb_del(captured_txn, captured_db, &k, NULL) == MDB_SUCCESS);
}
static void damage_commit(dml_txn *tx, dml_object_id id) {
  char key[49] = "objects/commits/"; OK(dml_object_id_format(&id, key + 16, NULL));
  raw(tx, key, "bad", 3);
}
static void begin(dml_repo *repo, dml_txn **tx) { OK(dml_txn_begin(repo, DML_TXN_WRITE, tx, NULL)); }
static void poisoned(dml_txn **tx) { CHECK(dml_txn_commit(tx, NULL) == DML_INVALID_STATE && *tx == NULL); }
static void no_writes(void) { CHECK(puts_count == 0 && dels_count == 0); }
static void reset_writes(void) { puts_count = dels_count = 0; }
static void check_ref(dml_txn *tx, dml_ref_kind kind, const dml_bytes *remote, const char *name,
    const dml_object_id *expected) {
  bool present = true; dml_object_id id = {{0xa5}};
  OK(dml_txn_ref_read_raw(tx, kind, remote, text(name), &present, &id, NULL));
  CHECK(present == (expected != NULL)); CHECK(same(id, expected ? *expected : (dml_object_id){{0}}));
}
static void check_definition(dml_txn *tx, dml_remote_expected expected) {
  dml_buffer backend = {0}, target = {0};
  dml_status s = dml_txn_remote_get(tx, text("origin"), &backend, &target, NULL);
  CHECK(s == (expected.present ? DML_OK : DML_NOT_FOUND));
  if (expected.present) {
    CHECK(backend.len == expected.backend.len && memcmp(backend.data, expected.backend.data, backend.len) == 0);
    CHECK(target.len == expected.target.len && memcmp(target.data, expected.target.data, target.len) == 0);
  }
  dml_buffer_free(&backend); dml_buffer_free(&target);
}
static dml_tracking_update row(dml_ref_kind kind, const char *name, dml_object_id old,
    dml_object_id target, dml_tracking_action action) {
  return (dml_tracking_update){kind, text(name), guard(old), action, target};
}
static dml_status apply(dml_txn *tx, dml_tracking_update *rows, size_t count) {
  dml_remote_expected expected = definition();
  return dml_txn_remote_apply_expected(tx, text("origin"), &expected, DML_REMOTE_KEEP, NULL, rows, count, NULL);
}
static void local(dml_repo *repo, dml_object_id root, dml_object_id child, dml_object_id tree) {
  dml_txn *tx = NULL; dml_bytes remote = text("origin"); dml_object_id zero = {{0}}, out;
  bool present;
  begin(repo, &tx);
  check_ref(tx, DML_REF_HEAD, NULL, "missing", NULL);
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &absent, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_INDEX, text("main"), &child, &absent, NULL));
  OK(dml_txn_tag_create(tx, text("main"), &child, NULL));
  check_ref(tx, DML_REF_HEAD, NULL, "main", &root);
  check_ref(tx, DML_REF_TAG, NULL, "main", &child);
  check_ref(tx, DML_REF_INDEX, NULL, "main", &child);
  OK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, text("main"), &(dml_ref_expected){true, root}, NULL));
  CHECK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, text("main"), &absent, NULL) == DML_INVALID_STATE);
  CHECK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, text("main"), NULL, NULL) == DML_INVALID_ARGUMENT);
  /* Read failures do not poison the writer. */
  OK(dml_txn_commit(&tx, NULL));
  CHECK(dml_txn_ref_read_raw(NULL, DML_REF_HEAD, NULL, text("main"), &present, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(!present && same(out, zero));
  begin(repo, &tx);
  out = root; present = true;
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_INDEX, &remote, text("main"), &present, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(!present && same(out, zero));
  CHECK(dml_txn_ref_read_raw(tx, (dml_ref_kind)99, NULL, text("main"), &present, &out, NULL) == DML_INVALID_ARGUMENT);
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, NULL, text("main"), NULL, &out, NULL) == DML_INVALID_ARGUMENT && same(out, zero));
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, NULL, text("bad/name"), &present, &out, NULL) == DML_INVALID_ARGUMENT);
  bad_flags = true;
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, NULL, text("main"), &present, &out, NULL) == DML_INTEGRITY_ERROR);
  bad_flags = false; OK(dml_txn_commit(&tx, NULL));
  for (int n = 0; n < 8; n++) {
    begin(repo, &tx); reset_writes();
    dml_status s;
    if (n == 0) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &zero, &absent, NULL);
    else if (n == 1) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("missing"), &zero, &(dml_ref_expected){true, root}, NULL);
    else if (n == 2) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &zero, &(dml_ref_expected){true, root}, NULL);
    else if (n == 3) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &tree, &(dml_ref_expected){true, root}, NULL);
    else if (n == 4) s = dml_txn_ref_update_expected(tx, DML_REF_TAG, text("main"), &root, &absent, NULL);
    else if (n == 5) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, NULL, NULL);
    else if (n == 6) s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("bad/name"), &root, &absent, NULL);
    else { bad_flags = true; s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &absent, NULL); bad_flags = false; }
    CHECK(s == (n < 2 ? DML_INVALID_STATE : n < 4 ? DML_NOT_FOUND : n < 7 ? DML_INVALID_ARGUMENT : DML_INTEGRITY_ERROR));
    no_writes(); poisoned(&tx);
  }
  begin(repo, &tx); raw(tx, "refs/heads/main", "broken", 6); reset_writes();
  out = root; present = true;
  CHECK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, NULL, text("main"), &present, &out, NULL) == DML_INTEGRITY_ERROR);
  CHECK(!present && same(out, zero));
  CHECK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, text("main"), &absent, NULL) == DML_INTEGRITY_ERROR);
  CHECK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &zero, &absent, NULL) == DML_INTEGRITY_ERROR);
  no_writes(); poisoned(&tx);
  begin(repo, &tx); raw(tx, "refs/heads/main", zero.bytes, 16);
  check_ref(tx, DML_REF_HEAD, NULL, "main", &zero); /* Dangling remains present. */
  OK(dml_txn_ref_check_expected(tx, DML_REF_HEAD, NULL, text("main"), &(dml_ref_expected){true, zero}, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &(dml_ref_expected){true, zero}, NULL));
  OK(dml_txn_commit(&tx, NULL));
  begin(repo, &tx); remove_object(tx, DML_REC_TREE, tree); reset_writes();
  CHECK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &(dml_ref_expected){true, root}, NULL) == DML_NOT_FOUND);
  no_writes(); poisoned(&tx); /* Same-tip still validates direct targets. */
  for (int stale = 0; stale < 2; stale++) {
    begin(repo, &tx); damage_commit(tx, child); reset_writes();
    CHECK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &child,
      stale ? &absent : &(dml_ref_expected){true, root}, NULL) == (stale ? DML_INVALID_STATE : DML_INVALID_HEADER));
    no_writes(); poisoned(&tx);
  }
  begin(repo, &tx); reset_writes(); fail_put = 1;
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &(dml_ref_expected){true, root}, NULL));
  fail_put = 0; no_writes();
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &child, &(dml_ref_expected){true, root}, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &(dml_ref_expected){true, child}, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_INDEX, text("main"), NULL, &(dml_ref_expected){true, child}, NULL));
  OK(dml_txn_ref_update_expected(tx, DML_REF_INDEX, text("main"), NULL, &absent, NULL));
  OK(dml_txn_commit(&tx, NULL));
  OK(dml_txn_begin(repo, DML_TXN_READ, &tx, NULL));
  CHECK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &root, &absent, NULL) == DML_INVALID_STATE);
  dml_txn_abort(&tx);
}
static void batch(dml_repo *repo, dml_object_id root, dml_object_id child) {
  dml_txn *tx = NULL; dml_bytes remote = text("origin"); dml_remote_expected def = definition();
  dml_remote_expected changed = {true, text("plugin"), text("{}")};
  dml_tracking_update rows[2] = {
    {DML_REF_HEAD, text("main"), {0}, DML_TRACKING_PUT, root},
    {DML_REF_TAG, text("main"), {0}, DML_TRACKING_PUT, child}
  };
  begin(repo, &tx);
  OK(dml_txn_remote_apply_expected(tx, remote, &(dml_remote_expected){0}, DML_REMOTE_REPLACE, &def, NULL, 0, NULL));
  OK(apply(tx, rows, 2)); OK(dml_txn_commit(&tx, NULL));
  begin(repo, &tx); check_ref(tx, DML_REF_HEAD, &remote, "main", &root); check_ref(tx, DML_REF_TAG, &remote, "main", &child);
  OK(apply(tx, NULL, 0)); OK(dml_txn_commit(&tx, NULL));
  rows[0] = row(DML_REF_HEAD, "main", root, child, DML_TRACKING_PUT);
  rows[1] = row(DML_REF_TAG, "main", child, root, DML_TRACKING_PUT);
  for (int n = 0; n < 11; n++) {
    begin(repo, &tx); reset_writes();
    dml_tracking_update test[2] = {rows[0], rows[1]}; dml_remote_expected expected = def;
    dml_status s;
    if (n == 0) { test[1].expected = guard(root); s = apply(tx, test, 2); }
    else if (n == 1) { test[0].target = (dml_object_id){{0}}; test[1].expected = guard(root); s = apply(tx, test, 2); }
    else if (n == 2) { test[0].target = (dml_object_id){{0}}; s = apply(tx, test, 2); }
    else if (n == 3) { test[1] = test[0]; s = apply(tx, test, 2); }
    else if (n == 4) { test[0].expected = absent; test[1].name = text("bad/name"); s = apply(tx, test, 2); }
    else if (n == 5) s = apply(tx, NULL, 1);
    else if (n == 6) s = apply(tx, test, DML_TRACKING_UPDATE_MAX + 1);
    else if (n == 7) { expected.target = text("{}"); s = dml_txn_remote_apply_expected(tx, remote, &expected, DML_REMOTE_KEEP, NULL, test, 2, NULL); }
    else if (n == 8) s = dml_txn_remote_apply_expected(tx, remote, &expected, DML_REMOTE_REPLACE, &changed, test, 2, NULL);
    else if (n == 9) s = dml_txn_remote_apply_expected(tx, remote, &expected, DML_REMOTE_KEEP, &changed, test, 2, NULL);
    else { test[0].kind = DML_REF_INDEX; s = apply(tx, test, 2); }
    CHECK(s == (n < 2 || n == 7 ? DML_INVALID_STATE : n == 2 ? DML_NOT_FOUND : n == 6 ? DML_INVALID_BOUNDS : DML_INVALID_ARGUMENT));
    no_writes(); poisoned(&tx);
  }
  begin(repo, &tx); raw(tx, "refs/remotes/origin/tags/broken", "x", 1); rows[0].expected = absent; reset_writes();
  CHECK(apply(tx, rows, 2) == DML_INTEGRITY_ERROR); no_writes(); poisoned(&tx); rows[0].expected = guard(root);
  begin(repo, &tx); raw(tx, "meta/remotes/origin", "bad", 3); reset_writes();
  CHECK(apply(tx, rows, 2) == DML_INTEGRITY_ERROR); no_writes(); poisoned(&tx);
  begin(repo, &tx); reset_writes();
  CHECK(dml_txn_tracking_ref_advance_expected(tx, remote, text("main"), &(dml_object_id){{0}}, NULL, NULL) == DML_NOT_FOUND);
  no_writes(); poisoned(&tx); /* Legacy target-first behavior is unchanged. */
  for (int stale = 0; stale < 2; stale++) {
    begin(repo, &tx); damage_commit(tx, child); reset_writes();
    dml_tracking_update damaged[2] = {rows[0], rows[1]};
    if (stale) damaged[1].expected = guard(root);
    CHECK(apply(tx, damaged, 2) == (stale ? DML_INVALID_STATE : DML_INVALID_HEADER));
    no_writes(); poisoned(&tx);
  }
  begin(repo, &tx); rows[0].action = DML_TRACKING_KEEP; rows[0].target = (dml_object_id){{0}};
  OK(apply(tx, rows, 1)); check_ref(tx, DML_REF_HEAD, &remote, "main", &root); OK(dml_txn_commit(&tx, NULL));
  rows[0].action = rows[1].action = DML_TRACKING_DELETE;
  begin(repo, &tx); reset_writes();
  CHECK(dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_REPLACE, &changed, rows, 1, NULL) == DML_INVALID_STATE);
  no_writes(); poisoned(&tx);
  begin(repo, &tx); OK(dml_txn_tracking_ref_advance_expected(tx, text("origin2"), text("main"), &root, NULL, NULL));
  OK(dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_REPLACE, &changed, rows, 2, NULL));
  check_definition(tx, changed); check_ref(tx, DML_REF_HEAD, &remote, "main", NULL); check_ref(tx, DML_REF_TAG, &remote, "main", NULL);
  dml_txn_abort(&tx); /* Exercise exact delete too, leaving baseline for faults. */
  begin(repo, &tx); OK(dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_DELETE, NULL, rows, 2, NULL));
  check_definition(tx, (dml_remote_expected){0}); dml_txn_abort(&tx);
}
static void faults(dml_repo *repo, dml_object_id root, dml_object_id child, dml_object_id wide) {
  dml_txn *tx = NULL; dml_bytes remote = text("origin"); dml_remote_expected def = definition();
  dml_remote_expected changed = {true, text("plugin"), text("{}")};
  dml_tracking_update rows[2] = {row(DML_REF_HEAD, "main", root, child, DML_TRACKING_PUT),
    row(DML_REF_TAG, "main", child, root, DML_TRACKING_PUT)};
  for (int n = 0; n < 12; n++) {
    begin(repo, &tx); dml_object_id loose = number(tx, 1000 + n); reset_writes();
    dml_status s;
    if (n < 2) { fail_put = (size_t)n + 1; s = apply(tx, rows, 2); fail_put = 0; }
    else if (n < 5) {
      rows[0].action = rows[1].action = DML_TRACKING_DELETE; fail_del = (size_t)n - 1;
      s = dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_DELETE, NULL, rows, 2, NULL); fail_del = 0;
    } else if (n == 5) {
      rows[0].action = rows[1].action = DML_TRACKING_DELETE; fail_put = 1;
      s = dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_REPLACE, &changed, rows, 2, NULL); fail_put = 0;
    } else if (n == 6 || n >= 10) {
      if (n == 6) { rows[0].action = rows[1].action = DML_TRACKING_PUT; OK(apply(tx, rows, 2)); }
      else {
        rows[0].action = rows[1].action = DML_TRACKING_DELETE;
        OK(dml_txn_remote_apply_expected(tx, remote, &def, n == 10 ? DML_REMOTE_REPLACE : DML_REMOTE_DELETE,
          n == 10 ? &changed : NULL, rows, 2, NULL));
      }
      fail_commit = true; CHECK(dml_txn_commit(&tx, NULL) == DML_MAP_FULL); fail_commit = false; s = DML_OK;
    } else if (n == 7) { reset_writes(); fail_put = 1; s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &child, &(dml_ref_expected){true, root}, NULL); fail_put = 0; }
    else if (n == 8) { fail_del = 1; s = dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), NULL, &(dml_ref_expected){true, root}, NULL); fail_del = 0; }
    else {
      rows[0].target = wide; allocations = 0; fail_alloc = 1; s = apply(tx, rows, 2); fail_alloc = 0;
      CHECK(s == DML_OUT_OF_MEMORY); no_writes(); rows[0].target = child;
    }
    if (n != 6 && n < 10) { CHECK(s == (n == 9 ? DML_OUT_OF_MEMORY : DML_MAP_FULL)); poisoned(&tx); }
    begin(repo, &tx); check_ref(tx, DML_REF_HEAD, &remote, "main", &root); check_ref(tx, DML_REF_TAG, &remote, "main", &child);
    check_ref(tx, DML_REF_HEAD, NULL, "main", &root); check_definition(tx, def);
    dml_buffer packed = {0}; CHECK(dml_txn_get_datum(tx, &loose, &packed, NULL) == DML_NOT_FOUND); dml_txn_abort(&tx);
    rows[0].action = rows[1].action = DML_TRACKING_PUT;
  }
  /* Allocation failure while validating a matching local wide-parent target. */
  begin(repo, &tx); reset_writes(); allocations = 0; fail_alloc = 1;
  CHECK(dml_txn_ref_update_expected(tx, DML_REF_HEAD, text("main"), &wide, &(dml_ref_expected){true, root}, NULL) == DML_OUT_OF_MEMORY);
  fail_alloc = 0; no_writes(); poisoned(&tx);
  for (int n = 0; n < 3; n++) {
    begin(repo, &tx); reset_writes(); cursor_gets = 0;
    if (n == 0) fail_cursor_open = true;
    else fail_cursor_get = (size_t)n;
    bool present = true; dml_object_id out = root;
    CHECK(dml_txn_ref_read_raw(tx, DML_REF_HEAD, &remote, text("main"), &present, &out, NULL) == DML_STORAGE_ERROR);
    CHECK(!present && same(out, (dml_object_id){{0}})); fail_cursor_open = false; fail_cursor_get = 0;
    no_writes(); OK(dml_txn_commit(&tx, NULL));
    begin(repo, &tx); reset_writes(); cursor_gets = 0;
    if (n == 0) fail_cursor_open = true; else fail_cursor_get = (size_t)n;
    CHECK(apply(tx, rows, 2) == DML_STORAGE_ERROR); fail_cursor_open = false; fail_cursor_get = 0;
    no_writes(); poisoned(&tx);
  }
  /* Fail every cursor position in both the shape and full-coverage passes. */
  rows[0].action = rows[1].action = DML_TRACKING_DELETE;
  begin(repo, &tx); cursor_gets = cursor_opens = 0;
  OK(dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_REPLACE, &changed, rows, 2, NULL));
  size_t gets = cursor_gets, opens = cursor_opens; CHECK(opens == 2 && gets >= 4); dml_txn_abort(&tx);
  for (size_t i = 1; i <= gets + opens; i++) {
    begin(repo, &tx); reset_writes(); cursor_gets = cursor_opens = 0;
    if (i <= gets) fail_cursor_get = i; else fail_open_at = i - gets;
    CHECK(dml_txn_remote_apply_expected(tx, remote, &def, DML_REMOTE_REPLACE, &changed, rows, 2, NULL) == DML_STORAGE_ERROR);
    fail_cursor_get = fail_open_at = 0; no_writes(); poisoned(&tx);
  }
}
static void resource(dml_repo *repo, dml_object_id root) {
  dml_txn *tx = NULL; dml_remote_expected no_definition = {0}; dml_bytes remote = text("bulk");
  dml_tracking_update rows[DML_TRACKING_UPDATE_MAX]; char names[DML_TRACKING_UPDATE_MAX][16];
  for (size_t i = 0; i < DML_TRACKING_UPDATE_MAX; i++) {
    snprintf(names[i], sizeof(names[i]), "row-%03u", (unsigned)i);
    rows[i] = (dml_tracking_update){DML_REF_HEAD, text(names[i]), {0}, DML_TRACKING_PUT, root};
  }
  begin(repo, &tx); allocations = 0; fail_alloc = 1;
  OK(dml_txn_remote_apply_expected(tx, remote, &no_definition, DML_REMOTE_KEEP, NULL, rows, DML_TRACKING_UPDATE_MAX, NULL));
  fail_alloc = 0; CHECK(allocations == 0); OK(dml_txn_commit(&tx, NULL));
  begin(repo, &tx);
  for (size_t i = 0; i < DML_TRACKING_UPDATE_MAX; i++) {
    check_ref(tx, DML_REF_HEAD, &remote, names[i], &root);
    rows[i].expected = guard(root); rows[i].action = DML_TRACKING_DELETE;
  }
  OK(dml_txn_remote_apply_expected(tx, remote, &no_definition, DML_REMOTE_DELETE, NULL, rows, DML_TRACKING_UPDATE_MAX, NULL));
  OK(dml_txn_commit(&tx, NULL));
}
int main(int argc, char **argv) {
  CHECK(argc == 2); dml_repo *repo = NULL; dml_txn *tx = NULL;
  OK(dml_repo_open(argv[1], &(dml_repo_options){.create = true}, &repo, NULL)); begin(repo, &tx);
  dml_object_id tree = object(tx, (dml_object_input){.type = DML_REC_TREE});
  dml_object_id root = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit.tree = tree});
  dml_object_id child = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {&root, 1}}});
  dml_object_id parents[33]; parents[0] = root; parents[1] = child;
  for (size_t i = 2; i < 33; i++) parents[i] = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {&parents[i-1], 1}}});
  dml_object_id wide = object(tx, (dml_object_input){.type = DML_REC_COMMIT, .value.commit = {tree, {parents, 33}}});
  OK(dml_txn_commit(&tx, NULL));
  local(repo, root, child, tree); batch(repo, root, child); faults(repo, root, child, wide); resource(repo, root);
  OK(dml_repo_close(&repo, NULL)); puts("guarded refs, atomic local ACK, 256-row bounds and rollback faults passed"); return 0;
}

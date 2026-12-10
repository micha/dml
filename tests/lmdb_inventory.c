#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lmdb.h>

static bool write_hex(const MDB_val *value) {
  static const char digits[] = "0123456789abcdef";
  const unsigned char *bytes = value->mv_data;
  for (size_t i = 0; i < value->mv_size; ++i) {
    if (fputc(digits[bytes[i] >> 4], stdout) == EOF ||
        fputc(digits[bytes[i] & 0x0f], stdout) == EOF) {
      return false;
    }
  }
  return true;
}

static bool scan(MDB_cursor *cursor) {
  MDB_val key;
  MDB_val value;
  int code = mdb_cursor_get(cursor, &key, &value, MDB_FIRST);
  /* Emit every raw entry in the main database, in LMDB key order. */
  while (code == MDB_SUCCESS) {
    if (!write_hex(&key) || fputc(' ', stdout) == EOF ||
        !write_hex(&value) || fputc('\n', stdout) == EOF) {
      perror("writing inventory");
      return false;
    }
    code = mdb_cursor_get(cursor, &key, &value, MDB_NEXT);
  }
  if (code != MDB_NOTFOUND) {
    fprintf(stderr, "scanning LMDB inventory: %s\n", mdb_strerror(code));
    return false;
  }
  if (fflush(stdout) == EOF) {
    perror("flushing inventory");
    return false;
  }
  return true;
}

/* Explicit test setup only: no DML call, no installed-library fault state.
 * Quint independently declares these raw bytes as its initial fixture. */
static int seed_inspection(const char *path, bool remote) {
  static const unsigned char schema[] = {
    'D', 'M', 'L', '1', 1, 0, 1, 0, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0
  };
  static const unsigned char missing[16] = {0};
  static const unsigned char definition[] = {'D', 'M', 'L', 'R', 1, 1, 1, 0, 'x', 'y'};
  struct { const char *key; const void *value; size_t size; } rows[] = {
    {"meta/schema", schema, sizeof(schema)},
    {remote ? "meta/remotes/corrupt" : "refs/heads/dangling", remote ? (const void *)"bad" : missing,
      remote ? 3 : sizeof(missing)},
    {remote ? "meta/remotes/bad/name" : "refs/remotes/origin/heads/dangling", remote ? definition : missing,
      remote ? sizeof(definition) : sizeof(missing)},
    {remote ? "refs/remotes/orphan/heads/dangling" : "refs/remotes/broken/heads/short", remote ? (const void *)missing : "short",
      remote ? sizeof(missing) : 5},
  };
  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_dbi dbi;
  int code = mdb_env_create(&env);
  if (code == MDB_SUCCESS) code = mdb_env_set_mapsize(env, 64u * 1024u * 1024u);
  if (code == MDB_SUCCESS) code = mdb_env_open(env, path, 0, 0664);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(env, NULL, 0, &txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(txn, NULL, 0, &dbi);
  for (size_t i = 0; code == MDB_SUCCESS && i < sizeof(rows) / sizeof(*rows); i++) {
    MDB_val key = {strlen(rows[i].key), (void *)rows[i].key};
    MDB_val value = {rows[i].size, (void *)rows[i].value};
    code = mdb_put(txn, dbi, &key, &value, MDB_NOOVERWRITE);
  }
  if (code == MDB_SUCCESS) { code = mdb_txn_commit(txn); txn = NULL; }
  if (txn != NULL) mdb_txn_abort(txn);
  if (env != NULL) mdb_env_close(env);
  if (code != MDB_SUCCESS) fprintf(stderr, "seeding inspection fixture: %s\n", mdb_strerror(code));
  return code == MDB_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* Fixed native-free golden fixture from native_index_error_fixture.qnt.
 * Correctly hashed records, but NODE_ERROR targets STRING, not DATUM_ERROR.
 * This is raw test initialization before replay, never a composite C API step. */
static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}
static size_t decode_hex(const char *hex, unsigned char *out, size_t capacity) {
  size_t n = strlen(hex);
  if (n % 2 || n / 2 > capacity) return 0;
  for (size_t i = 0; i < n / 2; i++) {
    int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return 0;
    out[i] = (unsigned char)(hi * 16 + lo);
  }
  return n / 2;
}
static int seed_index_error(const char *path) {
  static const struct { const char *key; const char *hex; } rows[] = {
    {"meta/schema", "444d4c310100010018000000000000000000000002000000"},
    {"objects/datums/dc5d2b634d4feede78c9b278065995cd",
     "444d4c31010002002f0000000000000000000000060000000700000000000000280000000000000070726f626c656d"},
    {"objects/nodes/64481dd439e47d2c230ef4d14f63a3ed",
     "444d4c310100030028000000000000000000000003000000dc5d2b634d4feede78c9b278065995cd"},
    {"objects/dags/bbaaa25891dae0a740766791ec3b885b",
     "444d4c310100040028000000000000000000000064481dd439e47d2c230ef4d14f63a3ed00000000"},
    {"objects/trees/0d9e8bd66a83242890999cd850d91abb",
     "444d4c310100050032000000000000000000000001000000060000006661696c6564bbaaa25891dae0a740766791ec3b885b"},
    {"objects/commits/3f8b4c93d2d3290f19bac31a47b8a639",
     "444d4c31010006002800000000000000000000000d9e8bd66a83242890999cd850d91abb00000000"},
    {"refs/index/run", "3f8b4c93d2d3290f19bac31a47b8a639"},
    {"refs/remotes/origin/heads/bad", "3f8b4c93d2d3290f19bac31a47b8a639"},
  };
  MDB_env *env = NULL; MDB_txn *txn = NULL; MDB_dbi dbi;
  int code = mdb_env_create(&env);
  if (code == MDB_SUCCESS) code = mdb_env_set_mapsize(env, 64u * 1024u * 1024u);
  if (code == MDB_SUCCESS) code = mdb_env_open(env, path, 0, 0664);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(env, NULL, 0, &txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(txn, NULL, 0, &dbi);
  for (size_t i = 0; code == MDB_SUCCESS && i < sizeof(rows) / sizeof(*rows); i++) {
    unsigned char bytes[64]; size_t n = decode_hex(rows[i].hex, bytes, sizeof(bytes));
    if (n == 0) { code = MDB_BAD_VALSIZE; break; }
    MDB_val key = {strlen(rows[i].key), (void *)rows[i].key}, value = {n, bytes};
    code = mdb_put(txn, dbi, &key, &value, MDB_NOOVERWRITE);
  }
  if (code == MDB_SUCCESS) { code = mdb_txn_commit(txn); txn = NULL; }
  if (txn != NULL) mdb_txn_abort(txn);
  if (env != NULL) mdb_env_close(env);
  if (code != MDB_SUCCESS) fprintf(stderr, "seeding index/error fixture: %s\n", mdb_strerror(code));
  return code == MDB_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
}

/* Narrow M5 workflow corruption fixture. The library remains uninstrumented. */
static int damage_descriptor_tracking(const char *path, const char *shape) {
  const bool width = strcmp(shape, "width") == 0;
  if (!width && strcmp(shape, "suffix") != 0) return EXIT_FAILURE;
  const char *key_text = width ? "refs/remotes/origin/tags/same" : "refs/remotes/origin/tags/same/extra";
  static const unsigned char missing[16] = {0};
  MDB_val key = {strlen(key_text), (void *)key_text};
  MDB_val value = {width ? 5 : sizeof(missing), width ? (void *)"short" : (void *)missing};
  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_dbi dbi;
  int code = mdb_env_create(&env);
  if (code == MDB_SUCCESS) code = mdb_env_open(env, path, 0, 0664);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(env, NULL, 0, &txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(txn, NULL, 0, &dbi);
  if (code == MDB_SUCCESS) code = mdb_put(txn, dbi, &key, &value, 0);
  if (code == MDB_SUCCESS) { code = mdb_txn_commit(txn); txn = NULL; }
  if (txn != NULL) mdb_txn_abort(txn);
  if (env != NULL) mdb_env_close(env);
  if (code != MDB_SUCCESS) fprintf(stderr, "damaging descriptor fixture: %s\n", mdb_strerror(code));
  return code == MDB_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--damage-descriptor-tracking") == 0)
    return damage_descriptor_tracking(argv[2], argv[3]);
  if (argc == 3 && strcmp(argv[1], "--seed-index-error") == 0) return seed_index_error(argv[2]);
  if (argc == 3 && strcmp(argv[1], "--seed-ref-inspection") == 0) return seed_inspection(argv[2], false);
  if (argc == 3 && strcmp(argv[1], "--seed-remote-inspection") == 0) return seed_inspection(argv[2], true);
  if (argc != 2) {
    fprintf(stderr, "usage: lmdb_inventory REPO | --seed-index-error EMPTY_REPO | --seed-ref-inspection EMPTY_REPO | --seed-remote-inspection EMPTY_REPO | --damage-descriptor-tracking REPO width|suffix\n");
    return EXIT_FAILURE;
  }

  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_cursor *cursor = NULL;
  MDB_dbi dbi;
  int code = mdb_env_create(&env);
  if (code == MDB_SUCCESS) code = mdb_env_open(env, argv[1], MDB_RDONLY, 0664);
  if (code == MDB_SUCCESS) code = mdb_txn_begin(env, NULL, MDB_RDONLY, &txn);
  if (code == MDB_SUCCESS) code = mdb_dbi_open(txn, NULL, 0, &dbi);
  if (code == MDB_SUCCESS) code = mdb_cursor_open(txn, dbi, &cursor);

  bool success = false;
  if (code == MDB_SUCCESS) {
    success = scan(cursor);
  } else {
    fprintf(stderr, "opening read-only LMDB inventory for '%s': %s\n", argv[1],
            mdb_strerror(code));
  }
  if (cursor != NULL) mdb_cursor_close(cursor);
  if (txn != NULL) mdb_txn_abort(txn);
  if (env != NULL) mdb_env_close(env);
  return success ? EXIT_SUCCESS : EXIT_FAILURE;
}

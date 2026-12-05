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
 * Quint independently declares these schema/ref bytes as its initial fixture. */
static int seed_ref_inspection(const char *path) {
  static const unsigned char schema[] = {
    'D', 'M', 'L', '1', 1, 0, 1, 0, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0
  };
  static const unsigned char missing[16] = {0};
  struct { const char *key; const void *value; size_t size; } rows[] = {
    {"meta/schema", schema, sizeof(schema)},
    {"refs/heads/dangling", missing, sizeof(missing)},
    {"refs/remotes/origin/dangling", missing, sizeof(missing)},
    {"refs/remotes/broken/short", "short", 5},
  };
  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_dbi dbi;
  int code = mdb_env_create(&env);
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
  if (code != MDB_SUCCESS) fprintf(stderr, "seeding ref inspection fixture: %s\n", mdb_strerror(code));
  return code == MDB_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
}

int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "--seed-ref-inspection") == 0) return seed_ref_inspection(argv[2]);
  if (argc != 2) {
    fprintf(stderr, "usage: lmdb_inventory REPO | --seed-ref-inspection EMPTY_REPO\n");
    return EXIT_FAILURE;
  }

  MDB_env *env = NULL;
  MDB_txn *txn = NULL;
  MDB_cursor *cursor = NULL;
  MDB_dbi dbi;
  int code = mdb_env_create(&env);
  if (code == MDB_SUCCESS) code = mdb_env_open(env, argv[1], MDB_RDONLY, 0);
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

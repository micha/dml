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
  if (argc == 3 && strcmp(argv[1], "--seed-ref-inspection") == 0) return seed_inspection(argv[2], false);
  if (argc == 3 && strcmp(argv[1], "--seed-remote-inspection") == 0) return seed_inspection(argv[2], true);
  if (argc != 2) {
    fprintf(stderr, "usage: lmdb_inventory REPO | --seed-ref-inspection EMPTY_REPO | --seed-remote-inspection EMPTY_REPO | --damage-descriptor-tracking REPO width|suffix\n");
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

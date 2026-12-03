/* Internal production adapter for the exact LMDB 0.9.35 source pinned by
 * lmdb.wrap. Keep the spill algorithm upstream: it tracks unpublished spilled
 * pages, preserves cursor/root pages, and retains ordinary abort semantics.
 * This file deliberately fails to compile if those private interfaces change.
 */
#include "libraries/liblmdb/mdb.c"

int dml_mdb_txn_spill(MDB_txn *txn, MDB_dbi dbi);
int dml_mdb_txn_spill(MDB_txn *txn, MDB_dbi dbi) {
  MDB_cursor *cursor = NULL;
  int rc;
  if (!txn || txn->mt_parent || txn->mt_child ||
      (txn->mt_flags & (MDB_TXN_RDONLY | MDB_TXN_WRITEMAP | MDB_TXN_BLOCKED)))
    return EINVAL;
  if (txn->mt_u.dirty_list[0].mid == 0)
    return MDB_SUCCESS;
  /* mdb_page_spill uses these lengths ONLY to estimate dirty-page demand; it
   * never dereferences these synthetic bytes and performs no logical put.
   * The estimate exceeds the largest possible dirty-room value. The pinned
   * engine supports page sizes <=64 KiB, so multiplication fits uint64_t;
   * guard size_t arithmetic explicitly for 32-bit builds. */
  if ((size_t)MDB_IDL_UM_MAX > (SIZE_MAX - txn->mt_env->me_psize - NODESIZE) / txn->mt_env->me_psize)
    return EINVAL;
  MDB_val key = {0, NULL};
  MDB_val data = {(size_t)MDB_IDL_UM_MAX * txn->mt_env->me_psize, NULL};
  rc = mdb_cursor_open(txn, dbi, &cursor);
  if (rc == MDB_SUCCESS) {
    rc = mdb_page_spill(cursor, &key, &data);
    mdb_cursor_close(cursor);
  }
  return rc;
}

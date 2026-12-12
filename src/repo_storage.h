#ifndef DML_REPO_STORAGE_H
#define DML_REPO_STORAGE_H

#include <lmdb.h>
#include "dml/repo.h"

/* Private storage representation for repository modules and transaction-scoped
 * service argument-alias validation. Never exposed through installed headers. */
struct dml_repo {
  MDB_env *env;
  MDB_dbi dbi;
  uint64_t instance_id; /* Process-local generation; never serialized. */
  uint32_t schema;
  size_t active_txns;
  bool readonly;
  char *path;
};
struct dml_txn {
  dml_repo *repo;
  MDB_txn *native;
  dml_txn_mode mode;
  int poisoned;
};
dml_status dml_storage_error(dml_error *error, int code, const char *context);

#endif

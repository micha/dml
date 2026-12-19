#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_PROFILE_FAULTS_H
#define DML_PROFILE_FAULTS_H
#include <stdlib.h>
#include <lmdb.h>
#include "dml/repo.h"
void *dml_profile_malloc(size_t);
void *dml_profile_calloc(size_t, size_t);
dml_status dml_profile_borrow(dml_txn *, dml_record_type, const dml_object_id *, size_t, dml_bytes *, dml_error *);
dml_status dml_profile_scan_binding(const dml_object_view *, size_t, dml_dag_binding *, dml_error *);
int dml_profile_env_create(MDB_env **);
int dml_profile_env_open(MDB_env *, const char *, unsigned, mdb_mode_t);
int dml_profile_set_mapsize(MDB_env *, size_t);
int dml_profile_txn_begin(MDB_env *, MDB_txn *, unsigned, MDB_txn **);
int dml_profile_dbi_open(MDB_txn *, const char *, unsigned, MDB_dbi *);
int dml_profile_get(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_profile_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_profile_commit(MDB_txn *);

#define malloc dml_profile_malloc
#define calloc dml_profile_calloc
#endif

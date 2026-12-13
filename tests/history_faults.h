#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_HISTORY_FAULTS_H
#define DML_HISTORY_FAULTS_H
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#include <lmdb.h>
#include "dml/repo.h"
void *dml_history_malloc(size_t size);
void *dml_history_calloc(size_t count, size_t size);
void dml_history_free(void *pointer);
int dml_history_remove(const char *path);
int dml_history_rmdir(const char *path);
int dml_history_env_create(MDB_env **env);
int dml_history_env_open(MDB_env *env, const char *path, unsigned flags, mdb_mode_t mode);
void dml_history_env_close(MDB_env *env);
int dml_history_set_mapsize(MDB_env *env, size_t size);
int dml_history_txn_begin(MDB_env *env, MDB_txn *parent, unsigned flags, MDB_txn **txn);
int dml_history_dbi_open(MDB_txn *txn, const char *name, unsigned flags, MDB_dbi *dbi);
int dml_history_get(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value);
int dml_history_put(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value, unsigned flags);
int dml_history_del(MDB_txn *txn, MDB_dbi dbi, MDB_val *key, MDB_val *value);
int dml_history_commit(MDB_txn *txn);
dml_status dml_history_borrow(dml_txn *txn, dml_record_type type, const dml_object_id *id,
    size_t max_size, dml_bytes *out, dml_error *error);

#define malloc dml_history_malloc
#define calloc dml_history_calloc
#define free dml_history_free
#define remove dml_history_remove
#undef rmdir
#define rmdir dml_history_rmdir
#endif

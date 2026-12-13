#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_MERGE_FAULTS_H
#define DML_MERGE_FAULTS_H
#include <stdlib.h>
#include <lmdb.h>
#include "dml/repo.h"
dml_status dml_merge_borrow(dml_txn *, dml_record_type, const dml_object_id *, size_t, dml_bytes *, dml_error *);
void *dml_merge_malloc(size_t);
void *dml_merge_calloc(size_t, size_t);
int dml_merge_env_create(MDB_env **);
int dml_merge_env_open(MDB_env *, const char *, unsigned, mdb_mode_t);
int dml_merge_set_mapsize(MDB_env *, size_t);
int dml_merge_txn_begin(MDB_env *, MDB_txn *, unsigned, MDB_txn **);
int dml_merge_dbi_open(MDB_txn *, const char *, unsigned, MDB_dbi *);
int dml_merge_get(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_merge_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_merge_del(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_merge_cursor_open(MDB_txn *, MDB_dbi, MDB_cursor **);
int dml_merge_cursor_get(MDB_cursor *, MDB_val *, MDB_val *, MDB_cursor_op);
int dml_merge_commit(MDB_txn *);
int dml_merge_repo_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_merge_repo_commit(MDB_txn *);

/* The repo subject shares declarations, but not allocator injection. */
#ifdef DML_MERGE_FAULT_LIBC
#define malloc dml_merge_malloc
#define calloc dml_merge_calloc
#endif
#endif

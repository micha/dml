#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_CAS_FAULTS_H
#define DML_CAS_FAULTS_H
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <stdio.h>
#include <lmdb.h>
int dml_cas_remove(const char *);
int dml_cas_env_create(MDB_env **);
int dml_cas_mapsize(MDB_env *, size_t);
int dml_cas_env_open(MDB_env *, const char *, unsigned, mdb_mode_t);
void dml_cas_env_close(MDB_env *);
int dml_cas_begin(MDB_env *, MDB_txn *, unsigned, MDB_txn **);
int dml_cas_dbi(MDB_txn *, const char *, unsigned, MDB_dbi *);
int dml_cas_get(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_cas_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_cas_commit(MDB_txn *);
int dml_cas_cursor_open(MDB_txn *, MDB_dbi, MDB_cursor **);
int dml_cas_cursor_get(MDB_cursor *, MDB_val *, MDB_val *, MDB_cursor_op);

#define remove dml_cas_remove
#endif

#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_EXPORT_FAULTS_H
#define DML_EXPORT_FAULTS_H
#include <stddef.h>
#include <stdio.h>
#include <lmdb.h>
#include "dml/object.h"
#include "dml/repo.h"
void *dml_export_malloc(size_t);
void dml_export_free(void *);
int dml_export_env_create(MDB_env **);
int dml_export_env_open(MDB_env *, const char *, unsigned, mdb_mode_t);
void dml_export_env_close(MDB_env *);
int dml_export_mapsize(MDB_env *, size_t);
int dml_export_begin(MDB_env *, MDB_txn *, unsigned, MDB_txn **);
int dml_export_dbi(MDB_txn *, const char *, unsigned, MDB_dbi *);
int dml_export_get(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_export_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_export_commit(MDB_txn *);
dml_status dml_export_dependencies_open(dml_bytes, dml_dependency_cursor **, dml_error *);
dml_status dml_export_dependencies_next(dml_dependency_cursor *, bool *, dml_record_type *, dml_object_id *, dml_error *);
dml_status dml_export_borrow(dml_txn *, dml_record_type, const dml_object_id *, size_t, dml_bytes *, dml_error *);
size_t dml_export_fwrite(const void *, size_t, size_t, FILE *);
int dml_export_sync(int);
int dml_export_remove(const char *);
int dml_export_rmdir(const char *);
FILE *dml_export_fdopen(int, const char *);
#endif

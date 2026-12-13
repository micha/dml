#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_CALLS_FAULTS_H
#define DML_CALLS_FAULTS_H
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#include <lmdb.h>
#include "dml/repo.h"
void *dml_calls_malloc(size_t);
void *dml_calls_calloc(size_t,size_t);
dml_status dml_calls_datum_encode(const dml_datum_input *,dml_buffer *,dml_error *);
dml_status dml_calls_object_encode(const dml_object_input *,dml_buffer *,dml_error *);
int dml_calls_put(MDB_txn *,MDB_dbi,MDB_val *,MDB_val *,unsigned);
int dml_calls_commit(MDB_txn *);
int dml_calls_get(MDB_txn *,MDB_dbi,MDB_val *,MDB_val *);
int dml_calls_rmdir(const char *);

/* The repo subject shares declarations, but not libc injection. */
#ifdef DML_CALLS_FAULT_LIBC
#define malloc dml_calls_malloc
#define calloc dml_calls_calloc
#undef rmdir
#define rmdir dml_calls_rmdir
#endif
#endif

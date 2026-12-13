#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include <stdlib.h>
#include <lmdb.h>
void *dml_guard_malloc(size_t);
void *dml_guard_calloc(size_t, size_t);
void *dml_guard_realloc(void *, size_t);
int dml_guard_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_guard_del(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_guard_commit(MDB_txn *);
int dml_guard_cursor_open(MDB_txn *, MDB_dbi, MDB_cursor **);
int dml_guard_cursor_get(MDB_cursor *, MDB_val *, MDB_val *, MDB_cursor_op);
int dml_guard_flags(MDB_txn *, MDB_dbi, unsigned *);

#define malloc dml_guard_malloc
#define calloc dml_guard_calloc
#define realloc dml_guard_realloc

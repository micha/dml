#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include <lmdb.h>
int dml_tag_fault_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_tag_fault_del(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_tag_fault_cursor_open(MDB_txn *, MDB_dbi, MDB_cursor **);
int dml_tag_fault_cursor_get(MDB_cursor *, MDB_val *, MDB_val *, MDB_cursor_op);

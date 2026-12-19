#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_AUTHOR_WIP_FAULTS_H
#define DML_AUTHOR_WIP_FAULTS_H
#include <stdlib.h>
#include <lmdb.h>
#include "dml/author.h"
void *dml_author_wip_malloc(size_t);
void *dml_author_wip_calloc(size_t,size_t);
void *dml_author_wip_realloc(void *,size_t);
dml_status dml_author_wip_datum_encode(const dml_datum_input *,dml_buffer *,dml_error *);
dml_status dml_author_wip_object_encode(const dml_object_input *,dml_buffer *,dml_error *);
dml_status dml_author_wip_put_datum(dml_txn *,const uint8_t *,size_t,dml_object_id *,dml_error *);
dml_status dml_author_wip_put_object(dml_txn *,dml_record_type,const uint8_t *,size_t,dml_object_id *,dml_error *);
dml_status dml_author_wip_update(dml_txn *,dml_ref_kind,dml_bytes,const dml_object_id *,const dml_ref_expected *,dml_error *);
int dml_author_wip_repo_commit(MDB_txn *);
int dml_author_wip_scratch_get(MDB_txn *,MDB_dbi,MDB_val *,MDB_val *);
int dml_author_wip_scratch_put(MDB_txn *,MDB_dbi,MDB_val *,MDB_val *,unsigned);

/* The repo subject shares declarations, but not allocator injection. */
#ifdef DML_AUTHOR_WIP_FAULT_LIBC
#define malloc dml_author_wip_malloc
#define calloc dml_author_wip_calloc
#define realloc dml_author_wip_realloc
#endif
#endif

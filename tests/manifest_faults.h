#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_MANIFEST_FAULTS_H
#define DML_MANIFEST_FAULTS_H
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
#include <lmdb.h>
void *dml_manifest_malloc(size_t);
void *dml_manifest_calloc(size_t, size_t);
void dml_manifest_free(void *);
int dml_manifest_env_create(MDB_env **);
int dml_manifest_mapsize(MDB_env *, size_t);
int dml_manifest_env_open(MDB_env *, const char *, unsigned, mdb_mode_t);
void dml_manifest_env_close(MDB_env *);
int dml_manifest_begin(MDB_env *, MDB_txn *, unsigned, MDB_txn **);
int dml_manifest_dbi(MDB_txn *, const char *, unsigned, MDB_dbi *);
int dml_manifest_get(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *);
int dml_manifest_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
int dml_manifest_commit(MDB_txn *);
size_t dml_manifest_fread(void *, size_t, size_t, FILE *);
size_t dml_manifest_fwrite(const void *, size_t, size_t, FILE *);
int dml_manifest_sync(int);
int dml_manifest_fclose(FILE *);
int dml_manifest_remove(const char *);

#define malloc dml_manifest_malloc
#define calloc dml_manifest_calloc
#define free dml_manifest_free
#define fread dml_manifest_fread
#define fwrite dml_manifest_fwrite
#define fsync dml_manifest_sync
#define _commit dml_manifest_sync
#define fclose dml_manifest_fclose
#define remove dml_manifest_remove
#endif

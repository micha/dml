#ifndef DML_CAS_PACK_FAULTS_H
#define DML_CAS_PACK_FAULTS_H
/* Included by the private codec fault subject after system/vendor headers. */
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#include <lmdb.h>
void *dml_pack_test_malloc(size_t);
void *dml_pack_test_calloc(size_t, size_t);
void *dml_pack_test_realloc(void *, size_t);
FILE *dml_pack_test_fopen(const char *, const char *);
size_t dml_pack_test_fread(void *, size_t, size_t, FILE *);
size_t dml_pack_test_fwrite(const void *, size_t, size_t, FILE *);
int dml_pack_test_fflush(FILE *);
int dml_pack_test_fclose(FILE *);
int dml_pack_test_rename(const char *, const char *);
int dml_pack_test_install(const char *, const char *);
int dml_pack_test_remove(const char *);
int dml_pack_test_mdb_put(MDB_txn *, MDB_dbi, MDB_val *, MDB_val *, unsigned);
#ifdef _WIN32
int dml_pack_test_seek(FILE *, __int64, int);
int dml_pack_test_fsync(int);
#define _fseeki64 dml_pack_test_seek
#define _commit dml_pack_test_fsync
#else
int dml_pack_test_seek(FILE *, off_t, int);
int dml_pack_test_fsync(int);
#define fseeko dml_pack_test_seek
#define fsync dml_pack_test_fsync
#endif
#define malloc dml_pack_test_malloc
#define calloc dml_pack_test_calloc
#define realloc dml_pack_test_realloc
#define fopen dml_pack_test_fopen
#define fread dml_pack_test_fread
#define fwrite dml_pack_test_fwrite
#define fflush dml_pack_test_fflush
#define fclose dml_pack_test_fclose
#define rename dml_pack_test_rename
#define pack_install_noreplace dml_pack_test_install
#define remove dml_pack_test_remove
#define mdb_put dml_pack_test_mdb_put
#endif

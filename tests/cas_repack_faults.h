#ifndef DML_CAS_REPACK_FAULTS_H
#define DML_CAS_REPACK_FAULTS_H
/* Test-copy interception only; never compiled into the installed library. */
#include <stdio.h>
#include <stdlib.h>
void *dml_repack_malloc(size_t);
void *dml_repack_realloc(void *,size_t);
FILE *dml_repack_fopen(const char *,const char *);
size_t dml_repack_fread(void *,size_t,size_t,FILE *);
size_t dml_repack_fwrite(const void *,size_t,size_t,FILE *);
int dml_repack_fseek(FILE *,long,int);
int dml_repack_fclose(FILE *);
#ifdef DML_CAS_REPACK_TEST
#define fopen dml_repack_fopen
#define fread dml_repack_fread
#define fwrite dml_repack_fwrite
#define fseek dml_repack_fseek
#define fclose dml_repack_fclose
#endif
#endif

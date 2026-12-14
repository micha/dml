#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef DML_TEST_FAULT_ALLOCATORS_H
#define DML_TEST_FAULT_ALLOCATORS_H

/* repo.c also uses realpath; feature selection must precede this forced
 * include's system headers, not just the source file's own includes. */
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#include <stdio.h>
#include <stdlib.h>

/* Select hooks without renaming libc declarations: Darwin adds asm aliases
 * and Windows may add CRT attributes or undefine allocator macros there.
 * Redirect only the instrumented subject's subsequent calls. */
#ifdef DML_TEST_MALLOC
void *DML_TEST_MALLOC(size_t size);
#define malloc DML_TEST_MALLOC
#endif
#ifdef DML_TEST_CALLOC
void *DML_TEST_CALLOC(size_t count, size_t size);
#define calloc DML_TEST_CALLOC
#endif
#ifdef DML_TEST_REALLOC
void *DML_TEST_REALLOC(void *ptr, size_t size);
#define realloc DML_TEST_REALLOC
#endif
#ifdef DML_TEST_FOPEN
FILE *DML_TEST_FOPEN(const char *path, const char *mode);
#define fopen DML_TEST_FOPEN
#endif
#ifdef DML_TEST_FCLOSE
int DML_TEST_FCLOSE(FILE *stream);
#define fclose DML_TEST_FCLOSE
#endif
#ifdef DML_TEST_FERROR
int DML_TEST_FERROR(FILE *stream);
#define ferror DML_TEST_FERROR
#endif
#ifdef DML_TEST_FGETC
int DML_TEST_FGETC(FILE *stream);
#define fgetc DML_TEST_FGETC
#endif
#ifdef DML_TEST_FREAD
size_t DML_TEST_FREAD(void *ptr, size_t size, size_t count, FILE *stream);
#define fread DML_TEST_FREAD
#endif
#ifdef DML_TEST_FWRITE
size_t DML_TEST_FWRITE(const void *ptr, size_t size, size_t count, FILE *stream);
#define fwrite DML_TEST_FWRITE
#endif

#endif

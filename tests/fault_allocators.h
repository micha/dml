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
#ifdef DML_TEST_FREAD
size_t DML_TEST_FREAD(void *ptr, size_t size, size_t count, FILE *stream);
#define fread DML_TEST_FREAD
#endif
#ifdef DML_TEST_FWRITE
size_t DML_TEST_FWRITE(const void *ptr, size_t size, size_t count, FILE *stream);
#define fwrite DML_TEST_FWRITE
#endif

#endif

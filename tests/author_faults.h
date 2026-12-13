#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_AUTHOR_FAULTS_H
#define DML_AUTHOR_FAULTS_H
#include <stdlib.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include "dml/author.h"
void *dml_author_malloc(size_t size);
void *dml_author_calloc(size_t count, size_t size);
void *dml_author_realloc(void *ptr, size_t size);
#ifndef _WIN32
int dml_author_rmdir(const char *path);
#endif
dml_status dml_author_datum_encode(const dml_datum_input *, dml_buffer *, dml_error *);
dml_status dml_author_object_encode(const dml_object_input *, dml_buffer *, dml_error *);
dml_status dml_author_put_datum(dml_txn *, const uint8_t *, size_t, dml_object_id *, dml_error *);
dml_status dml_author_put_object(dml_txn *, dml_record_type, const uint8_t *, size_t, dml_object_id *, dml_error *);

#define malloc dml_author_malloc
#define calloc dml_author_calloc
#define realloc dml_author_realloc
#ifndef _WIN32
#define rmdir dml_author_rmdir
#endif
#endif

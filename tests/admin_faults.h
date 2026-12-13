#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_ADMIN_FAULTS_H
#define DML_ADMIN_FAULTS_H
#include <stddef.h>
/* Private subject-only injection. Never installed or linked into libdml. */
void *dml_admin_test_malloc(size_t size);
int dml_admin_test_fault(const char *stage);
#endif

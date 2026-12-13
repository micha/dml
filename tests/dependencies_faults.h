#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#ifndef DML_DEPENDENCIES_FAULTS_H
#define DML_DEPENDENCIES_FAULTS_H

#include <stdlib.h>
void *dml_dependency_malloc(size_t size);

#define malloc dml_dependency_malloc

#endif

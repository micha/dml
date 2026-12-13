#ifndef DML_ADMIN_FAULTS_H
#define DML_ADMIN_FAULTS_H
#include <stddef.h>
/* Private subject-only injection. Never installed or linked into libdml. */
void *dml_admin_test_malloc(size_t size);
int dml_admin_test_fault(const char *stage);
#endif

#ifndef DML_FS_IDENTITY_H
#define DML_FS_IDENTITY_H

/* Private OS-handle identity/containment primitives, reusable by administration.
 * Never include this header in installed headers or export its test controls. */
#include "dml/operation.h"
#ifdef _WIN32
#include <windows.h>
typedef HANDLE dml_fs_native;
#else
typedef int dml_fs_native;
#endif
#define DML_FS_IDENTITY_SIZE 73u
typedef struct {
  dml_fs_native native;
  char *path;
  char identity[DML_FS_IDENTITY_SIZE];
  bool repository;
} dml_fs_handle;
void dml_fs_init(dml_fs_handle *handle);
void dml_fs_close(dml_fs_handle *handle);
dml_service_code dml_fs_open(const char *path, bool repository,
    dml_fs_handle *out, dml_service_error *error);
dml_service_code dml_fs_attached(const dml_fs_handle *handle,
    dml_service_error *error);
dml_service_code dml_fs_read(const dml_fs_handle *directory, const char *name,
    size_t maximum, bool optional, dml_buffer *out, dml_service_error *error);
dml_service_code dml_fs_write(const dml_fs_handle *directory, const char *name,
    dml_bytes bytes, bool replace, dml_service_error *error);
dml_service_code dml_fs_remove_summary(const dml_fs_handle *directory,
    dml_service_error *error);
#endif

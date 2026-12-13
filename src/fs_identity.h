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
#ifdef _WIN32
/* Lexical absolute spelling for legacy reports only; never containment authority. */
dml_service_code dml_fs_lexical_absolute(const char *path, dml_buffer *out,
    dml_service_error *error);
#endif
void dml_fs_init(dml_fs_handle *handle);
void dml_fs_close(dml_fs_handle *handle);
dml_service_code dml_fs_close_checked(dml_fs_handle *handle, dml_service_error *error);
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

/* Administration-only no-follow entry operations. Names are single components;
 * metadata is from fstatat/fstat or the same Win32 handle representation. */
typedef enum { DML_FS_OTHER, DML_FS_FILE, DML_FS_DIRECTORY,
  DML_FS_SYMLINK, DML_FS_REPARSE } dml_fs_type;
typedef struct {
  uint64_t device, inode, mode, links, size, mtime_ns, ctime_ns;
  dml_fs_type type;
} dml_fs_metadata;
typedef struct { dml_fs_native native; } dml_fs_file;
dml_service_code dml_fs_stat(const dml_fs_handle *directory, const char *name,
    dml_fs_metadata *out, dml_service_error *error);
dml_service_code dml_fs_fstat(const dml_fs_handle *directory,
    dml_fs_metadata *out, dml_service_error *error);
bool dml_fs_same(const dml_fs_metadata *a, const dml_fs_metadata *b);
dml_service_code dml_fs_names(const dml_fs_handle *directory, size_t maximum,
    char ***names, size_t *count, dml_service_error *error);
void dml_fs_names_free(char **names, size_t count);
dml_service_code dml_fs_file_open(const dml_fs_handle *directory, const char *name,
    const dml_fs_metadata *expected, dml_fs_file *out, dml_service_error *error);
dml_service_code dml_fs_file_info(const dml_fs_file *file, dml_fs_metadata *out,
    dml_service_error *error);
dml_service_code dml_fs_file_read(void *file, uint8_t *buffer, size_t capacity,
    size_t *count, dml_service_error *error);
dml_service_code dml_fs_file_rewind(dml_fs_file *file, dml_service_error *error);
void dml_fs_file_close(dml_fs_file *file);
dml_service_code dml_fs_file_close_checked(dml_fs_file *file, dml_service_error *error);
dml_service_code dml_fs_remove(const dml_fs_handle *directory, const char *name,
    const dml_fs_metadata *expected, bool is_directory, dml_service_error *error);
dml_service_code dml_fs_sync(const dml_fs_handle *directory, dml_service_error *error);
#endif

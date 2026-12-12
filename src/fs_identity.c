#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "fs_identity.h"
#include "service_internal.h"
#include "sha256.h"
#ifdef _WIN32
#include <wchar.h>
#include <process.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef DML_OPERATION_STATE_TEST
extern void *dml_operation_state_test_malloc(size_t);
extern int dml_operation_state_test_fault(const char *);
#define fs_malloc dml_operation_state_test_malloc
#define fault(stage) dml_operation_state_test_fault(stage)
#else
#define fs_malloc malloc
#define fault(stage) 0
#endif

static dml_service_code failure(dml_service_error *e, dml_service_code code,
    int native, const char *detail) {
  bool memory = native == ENOMEM;
#ifdef _WIN32
  memory = memory || native == ERROR_NOT_ENOUGH_MEMORY || native == ERROR_OUTOFMEMORY;
#endif
  return dml_service_fail(e, code, code == DML_SERVICE_RESOURCE_ERROR && memory ?
      DML_OUT_OF_MEMORY : DML_OK, native, "operation-files", detail);
}
static void cleanup_error(dml_service_error *e, int native) {
  if (!e || e->cleanup_native_code) return;
  e->cleanup_native_code = native;
  snprintf(e->cleanup_detail, sizeof(e->cleanup_detail), "operation temporary removal");
}
static dml_service_code io_error(dml_service_error *e, const char *detail) {
#ifdef _WIN32
  int n = (int)GetLastError();
  dml_service_code code = n == ERROR_FILE_NOT_FOUND || n == ERROR_PATH_NOT_FOUND ? DML_SERVICE_NOT_FOUND :
      n == ERROR_ALREADY_EXISTS || n == ERROR_FILE_EXISTS ? DML_SERVICE_CONFLICT :
      n == ERROR_ACCESS_DENIED ? DML_SERVICE_PERMISSION_DENIED : DML_SERVICE_RESOURCE_ERROR;
#else
  int n = errno;
  dml_service_code code = n == ENOENT ? DML_SERVICE_NOT_FOUND :
      n == EEXIST ? DML_SERVICE_CONFLICT :
      n == ELOOP || n == ENOTDIR ? DML_SERVICE_INTEGRITY_ERROR :
      n == EACCES || n == EPERM ? DML_SERVICE_PERMISSION_DENIED : DML_SERVICE_RESOURCE_ERROR;
#endif
  return failure(e, code, n, detail);
}
#ifndef _WIN32
static char *copy_string(const char *s) {
  size_t n = strlen(s) + 1; char *p = fs_malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}
#endif
void dml_fs_init(dml_fs_handle *h) {
  memset(h, 0, sizeof(*h));
#ifdef _WIN32
  h->native = INVALID_HANDLE_VALUE;
#else
  h->native = -1;
#endif
}
void dml_fs_close(dml_fs_handle *h) {
  if (!h) return;
#ifdef _WIN32
  if (h->native != INVALID_HANDLE_VALUE) CloseHandle(h->native);
#else
  if (h->native >= 0) close(h->native);
#endif
  free(h->path); dml_fs_init(h);
}
/* Bounded escaped JSON input; the structured service supplies canonical ASCII. */
static dml_service_code identity(dml_fs_handle *h, uint64_t first, uint64_t second,
    dml_service_error *error) {
  size_t n = strlen(h->path);
  if (n > 32768) return failure(error, DML_SERVICE_INVALID_BOUNDS, 0, "identity path bounds");
  char *raw = fs_malloc(n * 6 + 128);
  if (!raw) return failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "identity allocation");
#ifdef _WIN32
  const char *platform = "windows";
#else
  const char *platform = "posix";
#endif
  size_t used = (size_t)sprintf(raw, "[\"%s\",\"", platform);
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    unsigned char c = (unsigned char)h->path[i];
    if (c < 32 || c == '"' || c == '\\') {
      raw[used++] = '\\'; raw[used++] = 'u'; raw[used++] = '0'; raw[used++] = '0';
      raw[used++] = digits[c >> 4]; raw[used++] = digits[c & 15];
    } else raw[used++] = (char)c;
  }
  used += (size_t)sprintf(raw + used, "\",%" PRIu64 ",%" PRIu64 "]", first, second);
  dml_buffer canonical = {0}; dml_structured_options options = {256 * 1024, 256 * 1024, false};
  dml_service_code code = dml_structured_canonicalize((dml_bytes){(uint8_t *)raw, used},
      &options, &canonical, error);
  free(raw);
  if (code) return code;
  uint8_t digest[32]; dml_sha256(canonical.data, canonical.len, digest); dml_buffer_free(&canonical);
  used = (size_t)sprintf(h->identity, "%s:", platform);
  for (size_t i = 0; i < 32; i++) {
    h->identity[used++] = digits[digest[i] >> 4]; h->identity[used++] = digits[digest[i] & 15];
  }
  h->identity[used] = 0; return DML_SERVICE_OK;
}

#ifdef _WIN32
static wchar_t *wide(const char *path) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
  if (!n) return NULL;
  wchar_t *w = fs_malloc((size_t)n * sizeof(*w));
  if (!w) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
  if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, n)) { free(w); return NULL; }
  return w;
}
static HANDLE open_wide_mode(const wchar_t *p, bool directory, DWORD access, DWORD creation, bool shared_delete) {
  HANDLE h = CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE | (shared_delete ? FILE_SHARE_DELETE : 0), NULL,
      creation, FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), NULL);
  if (h == INVALID_HANDLE_VALUE) return h;
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(h, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
      ((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory) {
    CloseHandle(h); SetLastError(ERROR_ACCESS_DENIED); return INVALID_HANDLE_VALUE;
  }
  return h;
}
static HANDLE open_wide(const wchar_t *p, bool directory, DWORD access, DWORD creation) {
  return open_wide_mode(p, directory, access, creation, true);
}
/* Hold all ancestor handles (without FILE_SHARE_DELETE) while opening the leaf,
 * so an ancestor cannot be replaced with a reparse point between checks. */
static HANDLE open_path(const wchar_t *full, bool directory, HANDLE **parents, size_t *parent_count) {
  size_t n = wcslen(full);
  wchar_t *p = fs_malloc((n + 1) * sizeof(*p));
  HANDLE *ancestors = fs_malloc((n + 1) * sizeof(*ancestors));
  if (!p || !ancestors) { free(p); free(ancestors); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return INVALID_HANDLE_VALUE; }
  memcpy(p, full, (n + 1) * sizeof(*p));
  size_t start = 3, count = 0;
  if (n >= 2 && p[0] == '\\' && p[1] == '\\') {
    /* UNC server/share is the root, not an individually openable component. */
    start = 2;
    for (unsigned i = 0; i < 2 && start < n; i++) {
      while (start < n && p[start] != '\\' && p[start] != '/') start++;
      if (start < n) start++;
    }
  }
  HANDLE result = INVALID_HANDLE_VALUE;
  for (size_t i = start; i < n; i++) if (p[i] == '\\' || p[i] == '/') {
    wchar_t save = p[i]; p[i] = 0;
    HANDLE parent = open_wide_mode(p, true, FILE_READ_ATTRIBUTES, OPEN_EXISTING, false);
    p[i] = save;
    if (parent == INVALID_HANDLE_VALUE) goto done;
    ancestors[count++] = parent;
  }
  result = open_wide_mode(p, directory, GENERIC_READ, OPEN_EXISTING, false);
done: ;
  DWORD saved = GetLastError();
  if (result != INVALID_HANDLE_VALUE) { *parents = ancestors; *parent_count = count; }
  else { while (count) CloseHandle(ancestors[--count]); free(ancestors); }
  free(p); SetLastError(saved); return result;
}
typedef struct { HANDLE directory; HANDLE *parents; size_t count; } directory_lock;
static void unlock(directory_lock *lock) {
  DWORD saved = GetLastError();
  if (lock->directory != INVALID_HANDLE_VALUE) CloseHandle(lock->directory);
  while (lock->count) CloseHandle(lock->parents[--lock->count]);
  free(lock->parents); lock->parents = NULL; lock->directory = INVALID_HANDLE_VALUE;
  SetLastError(saved);
}
static dml_service_code lock_directory(const dml_fs_handle *dir, directory_lock *lock,
    dml_service_error *error) {
  memset(lock, 0, sizeof(*lock)); lock->directory = INVALID_HANDLE_VALUE;
  wchar_t *full = wide(dir->path);
  if (!full) return io_error(error, "state directory lock path");
  lock->directory = open_path(full, true, &lock->parents, &lock->count); free(full);
  if (lock->directory == INVALID_HANDLE_VALUE) return io_error(error, "state directory lock");
  BY_HANDLE_FILE_INFORMATION original, current;
  if (!GetFileInformationByHandle(dir->native, &original) || !GetFileInformationByHandle(lock->directory, &current)) {
    unlock(lock); return io_error(error, "state locked identity");
  }
  if (original.dwVolumeSerialNumber != current.dwVolumeSerialNumber || original.nFileIndexHigh != current.nFileIndexHigh ||
      original.nFileIndexLow != current.nFileIndexLow) {
    unlock(lock); return failure(error, DML_SERVICE_CONFLICT, 0, "copied/replaced locked state directory");
  }
  return DML_SERVICE_OK;
}
static wchar_t *child(const dml_fs_handle *h, const char *name) {
  size_t n = strlen(h->path) + strlen(name) + 2;
  char *p = fs_malloc(n); if (!p) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
  snprintf(p, n, "%s/%s", h->path, name); wchar_t *w = wide(p); free(p); return w;
}
#else
/* Open from the root one component at a time. realpath alone would silently
 * follow symlinks, including symlinks in ancestors. '..' is rejected outright. */
static int open_path(const char *path, bool directory) {
  char *p = copy_string(path); if (!p) { errno = ENOMEM; return -1; }
  int current = open(path[0] == '/' ? "/" : ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (current < 0) { free(p); return -1; }
  char *save = NULL, *part = strtok_r(p, "/", &save);
  while (part) {
    char *next = strtok_r(NULL, "/", &save);
    if (!strcmp(part, "..")) { close(current); free(p); errno = ELOOP; return -1; }
    if (strcmp(part, ".")) {
      int fd = openat(current, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
          ((next || directory) ? O_DIRECTORY : 0));
      int saved = errno; close(current); current = fd; errno = saved;
      if (fd < 0) break;
    }
    part = next;
  }
  free(p); return current;
}
#endif

dml_service_code dml_fs_open(const char *path, bool repository, dml_fs_handle *out,
    dml_service_error *error) {
  if (!path || !*path || !out) return failure(error, DML_SERVICE_INVALID_ARGUMENT, 0, "identity path");
  if (strlen(path) > 32768) return failure(error, DML_SERVICE_INVALID_BOUNDS, 0, "identity path bounds");
  /* Reject traversal before Windows canonicalization can erase a component. */
  const char *component = path;
  for (const char *p = path; ; p++) {
    if (!*p || *p == '/'
#ifdef _WIN32
        || *p == '\\'
#endif
        ) {
      if (p - component == 2 && component[0] == '.' && component[1] == '.')
        return failure(error, DML_SERVICE_INTEGRITY_ERROR, 0, "no-follow parent traversal");
      if (!*p) break;
      component = p + 1;
    }
  }
  dml_fs_handle h; dml_fs_init(&h); h.repository = repository;
#ifdef _WIN32
  wchar_t *input = wide(path);
  if (!input) return io_error(error, "identity path encoding/allocation");
  DWORD size = GetFullPathNameW(input, 0, NULL, NULL); free(input);
  wchar_t *full = size ? fs_malloc(((size_t)size + 10) * sizeof(*full)) : NULL;
  input = wide(path);
  if (!full || !input) { free(full); free(input); return failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "identity allocation"); }
  if (!GetFullPathNameW(input, size + 1, full, NULL)) { free(full); free(input); return io_error(error, "canonical path"); }
  free(input);
  directory_lock lock = {.directory = INVALID_HANDLE_VALUE};
  lock.directory = open_path(full, true, &lock.parents, &lock.count);
  if (lock.directory == INVALID_HANDLE_VALUE) { free(full); return io_error(error, "no-follow directory"); }
  /* Hold ancestors and the leaf against replacement until the independently
   * delete-sharing retained handle is opened. The latter does not block a
   * separate explicit cleanup while another Python/C owner is still alive. */
  DWORD final_size = GetFinalPathNameByHandleW(lock.directory, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  wchar_t *final = final_size ? fs_malloc(((size_t)final_size + 1) * sizeof(*final)) : NULL;
  if (!final || !GetFinalPathNameByHandleW(lock.directory, final, final_size + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS)) {
    free(final); free(full); unlock(&lock); return failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "canonical path allocation");
  }
  const wchar_t *canonical = final;
  /* Preserve UNC roots while dropping the Win32 extended-path prefix. */
  if (!wcsncmp(final, L"\\\\?\\UNC\\", 8)) { final[6] = '\\'; canonical = final + 6; }
  else if (!wcsncmp(final, L"\\\\?\\", 4)) canonical = final + 4;
  int utf8_size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, canonical, -1, NULL, 0, NULL, NULL);
  h.path = utf8_size ? fs_malloc((size_t)utf8_size) : NULL;
  if (!h.path || !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, canonical, -1, h.path, utf8_size, NULL, NULL)) {
    free(final); free(full); unlock(&lock); dml_fs_close(&h); return failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "canonical path allocation");
  }
  free(final);
  if (repository) {
    wcscat(full, L"\\data.mdb");
    h.native = open_wide(full, false, GENERIC_READ, OPEN_EXISTING);
  } else h.native = open_wide(full, true, GENERIC_READ, OPEN_EXISTING);
  free(full); unlock(&lock);
  if (h.native == INVALID_HANDLE_VALUE) { dml_fs_close(&h); return io_error(error, "repository handle"); }
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(h.native, &info)) { dml_fs_close(&h); return io_error(error, "handle identity"); }
  uint64_t first = info.dwVolumeSerialNumber;
  uint64_t second = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
#else
  int directory = open_path(path, true);
  if (directory < 0) return io_error(error, "no-follow directory");
  h.path = fs_malloc(32769);
  if (!h.path) { close(directory); return failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "canonical path allocation"); }
  if (!realpath(path, h.path)) { close(directory); dml_fs_close(&h); return io_error(error, "canonical path"); }
  h.native = repository ? openat(directory, "data.mdb", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : directory;
  if (repository) close(directory);
  if (h.native < 0) { dml_fs_close(&h); return io_error(error, "repository handle"); }
  struct stat info;
  if (fstat(h.native, &info) || (repository ? !S_ISREG(info.st_mode) : !S_ISDIR(info.st_mode))) {
    dml_fs_close(&h); return failure(error, DML_SERVICE_INTEGRITY_ERROR, 0, "identity handle type");
  }
  /* Compare the canonical path's no-follow handle to the original; realpath
   * does not become authority in a rename race. */
  int check = open_path(h.path, !repository);
  if (check >= 0 && repository) { int file = openat(check, "data.mdb", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC); close(check); check = file; }
  if (check < 0 && errno == ENOMEM) { dml_fs_close(&h); return io_error(error, "identity recheck allocation"); }
  struct stat again;
  bool attached = check >= 0 && !fstat(check, &again) && again.st_dev == info.st_dev && again.st_ino == info.st_ino;
  if (check >= 0) close(check);
  if (!attached) { dml_fs_close(&h); return failure(error, DML_SERVICE_CONFLICT, 0, "copied/replaced identity path"); }
  uint64_t first = (uint64_t)info.st_dev, second = (uint64_t)info.st_ino;
#endif
  dml_service_code code = identity(&h, first, second, error);
  if (code) { dml_fs_close(&h); return code; }
  *out = h; dml_service_error_clear(error); return DML_SERVICE_OK;
}

dml_service_code dml_fs_attached(const dml_fs_handle *h, dml_service_error *error) {
  dml_fs_handle current; dml_fs_init(&current);
  dml_service_code code = dml_fs_open(h->path, h->repository, &current, error);
  if (!code && strcmp(h->identity, current.identity))
    code = failure(error, DML_SERVICE_CONFLICT, 0, "copied/replaced identity path");
  dml_fs_close(&current);
  if (code == DML_SERVICE_NOT_FOUND) return failure(error, DML_SERVICE_CONFLICT, 0, "replaced/missing identity path");
  return code;
}

dml_service_code dml_fs_read(const dml_fs_handle *dir, const char *name, size_t maximum,
    bool optional, dml_buffer *out, dml_service_error *error) {
#ifdef _WIN32
  directory_lock lock;
  dml_service_code locked = lock_directory(dir, &lock, error);
  if (locked) return locked;
  wchar_t *p = child(dir, name);
  if (!p) { unlock(&lock); return io_error(error, "state path allocation"); }
  HANDLE fd = open_wide(p, false, GENERIC_READ, OPEN_EXISTING); free(p);
  if (fd == INVALID_HANDLE_VALUE) {
    bool missing = optional && (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND);
    unlock(&lock);
    return missing ? DML_SERVICE_OK : io_error(error, "incomplete/unreadable state artifact");
  }
  LARGE_INTEGER size;
  if (!GetFileSizeEx(fd, &size)) { CloseHandle(fd); unlock(&lock); return io_error(error, "state size"); }
  bool bounded = size.QuadPart >= 0 && (uint64_t)size.QuadPart <= maximum;
  size_t length = bounded ? (size_t)size.QuadPart : 0;
#else
  int fd = openat(dir->native, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) { if (optional && errno == ENOENT) return DML_SERVICE_OK; return io_error(error, "incomplete/unreadable state artifact"); }
  struct stat info;
  if (fstat(fd, &info) || !S_ISREG(info.st_mode)) { close(fd); return failure(error, DML_SERVICE_INTEGRITY_ERROR, 0, "altered state artifact type"); }
  bool bounded = info.st_size >= 0 && (uint64_t)info.st_size <= maximum;
  size_t length = bounded ? (size_t)info.st_size : 0;
#endif
  dml_service_code code = DML_SERVICE_OK;
  uint8_t *data = NULL;
  if (!bounded) code = failure(error, DML_SERVICE_INVALID_BOUNDS, 0, "state artifact bounds");
  else if (!(data = fs_malloc(length + 1))) code = failure(error, DML_SERVICE_RESOURCE_ERROR, ENOMEM, "state read allocation");
  size_t used = 0;
  while (!code && used < length + 1) {
#ifdef _WIN32
    DWORD got = 0;
    if (!ReadFile(fd, data + used, (DWORD)(length + 1 - used), &got, NULL)) { code = io_error(error, "state read"); break; }
#else
    ssize_t got = read(fd, data + used, length + 1 - used);
    if (got < 0) { if (errno == EINTR) continue; code = io_error(error, "state read"); break; }
#endif
    if (!got) break;
    used += (size_t)got;
  }
#ifdef _WIN32
  CloseHandle(fd); unlock(&lock);
#else
  close(fd);
#endif
  if (!code && used != length) code = failure(error, DML_SERVICE_INTEGRITY_ERROR, 0, "changed state artifact size");
  if (code) { free(data); return code; }
  data[length] = 0; *out = (dml_buffer){data, length}; return DML_SERVICE_OK;
}

static atomic_ulong sequence = ATOMIC_VAR_INIT(0);
dml_service_code dml_fs_write(const dml_fs_handle *dir, const char *name,
    dml_bytes bytes, bool replace, dml_service_error *error) {
  dml_service_code code = dml_fs_attached(dir, error);
  if (code) return code;
  char temp[96];
#ifdef _WIN32
  unsigned long pid = (unsigned long)_getpid();
#else
  unsigned long pid = (unsigned long)getpid();
#endif
  /* O_EXCL/CREATE_NEW, never the name alone, establishes temp ownership. */
#ifdef _WIN32
  directory_lock lock;
  code = lock_directory(dir, &lock, error);
  if (code) return code;
  HANDLE fd = INVALID_HANDLE_VALUE; wchar_t *source = NULL, *target = NULL;
#else
  int fd = -1;
#endif
  for (unsigned tries = 0; tries < 128; tries++) {
    snprintf(temp, sizeof(temp), ".dml-operation-%lu-%lu.tmp", pid, atomic_fetch_add(&sequence, 1));
#ifdef _WIN32
    free(source); source = child(dir, temp);
    if (!source) { unlock(&lock); return io_error(error, "state temp path"); }
    fd = open_wide(source, false, GENERIC_WRITE, CREATE_NEW);
    if (fd != INVALID_HANDLE_VALUE || GetLastError() != ERROR_FILE_EXISTS) break;
#else
    fd = openat(dir->native, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0 || errno != EEXIST) break;
#endif
  }
#ifdef _WIN32
  if (fd == INVALID_HANDLE_VALUE) { free(source); unlock(&lock); return io_error(error, "state temp create"); }
#else
  if (fd < 0) return io_error(error, "state temp create");
#endif
  size_t used = 0;
  while (!code && used < bytes.len) {
    if (fault("write")) { code = failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected state write"); break; }
#ifdef _WIN32
    DWORD sent = 0;
    if (!WriteFile(fd, bytes.data + used, (DWORD)(bytes.len - used), &sent, NULL) || !sent) { code = io_error(error, "state write"); break; }
#else
    ssize_t sent = write(fd, bytes.data + used, bytes.len - used);
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) { code = io_error(error, "state write"); break; }
#endif
    used += (size_t)sent;
  }
  if (!code && fault("file-fsync")) code = failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected file fsync");
#ifdef _WIN32
  if (!code && !FlushFileBuffers(fd)) code = io_error(error, "state file fsync");
  if (!CloseHandle(fd) && !code) code = io_error(error, "state file close");
#else
  if (!code && fsync(fd)) code = io_error(error, "state file fsync");
  if (close(fd) && !code) code = io_error(error, "state file close");
#endif
  if (!code && fault("rename")) code = failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected state rename");
  if (!code) code = dml_fs_attached(dir, error);
#ifdef _WIN32
  target = child(dir, name);
  if (!code && !target) code = io_error(error, "state target path");
  if (!code && !MoveFileExW(source, target, (replace ? MOVEFILE_REPLACE_EXISTING : 0) | MOVEFILE_WRITE_THROUGH))
    code = io_error(error, "state rename");
  if (code && !DeleteFileW(source) && GetLastError() != ERROR_FILE_NOT_FOUND)
    cleanup_error(error, (int)GetLastError());
  free(source); free(target); unlock(&lock);
#else
  if (!code && !replace) {
    /* linkat gives atomic no-replace installation; unlink only our fresh temp. */
    if (linkat(dir->native, temp, dir->native, name, 0)) code = io_error(error, "state no-replace install");
    else if (unlinkat(dir->native, temp, 0)) code = io_error(error, "state temp unlink");
  } else if (!code && renameat(dir->native, temp, dir->native, name)) code = io_error(error, "state rename");
  if (code && unlinkat(dir->native, temp, 0) && errno != ENOENT) cleanup_error(error, errno);
#endif
  /* Post-install failure may leave a durable prefix. Never undo evidence. */
  if (!code && fault("post-rename")) code = failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected post-rename boundary");
  if (!code && fault("directory-fsync")) code = failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected directory fsync");
#ifndef _WIN32
  if (!code && fsync(dir->native) && errno != EINVAL && errno != ENOTSUP && errno != EROFS)
    code = io_error(error, "state directory fsync");
#endif
  if (!code) code = dml_fs_attached(dir, error);
  return code;
}

/* Lifecycle summary replacement is the sole removal needed by M19: remove
 * stale summary before terminal evidence so every crash prefix is loadable. */
dml_service_code dml_fs_remove_summary(const dml_fs_handle *dir, dml_service_error *error) {
  dml_service_code code = dml_fs_attached(dir, error);
  if (code) return code;
#ifdef _WIN32
  directory_lock lock;
  code = lock_directory(dir, &lock, error);
  if (code) return code;
  wchar_t *p = child(dir, "lifecycle.json");
  if (!p) { unlock(&lock); return io_error(error, "summary path"); }
  bool ok = DeleteFileW(p) || GetLastError() == ERROR_FILE_NOT_FOUND;
  free(p); unlock(&lock);
  if (!ok) return io_error(error, "summary removal");
#else
  if (unlinkat(dir->native, "lifecycle.json", 0) && errno != ENOENT) return io_error(error, "summary removal");
  if (fault("summary-directory-fsync")) return failure(error, DML_SERVICE_RESOURCE_ERROR, EIO, "injected summary directory fsync");
  if (fsync(dir->native) && errno != EINVAL && errno != ENOTSUP && errno != EROFS)
    return io_error(error, "summary directory fsync");
#endif
  return DML_SERVICE_OK;
}

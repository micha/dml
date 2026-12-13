#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <dml/admin.h>
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <process.h>
#define mkdir_mode(p) _mkdir(p)
#define rmdir_mode(p) _rmdir(p)
#define pid_value() _getpid()
#else
#include <sys/stat.h>
#include <unistd.h>
#define mkdir_mode(p) mkdir((p), 0700)
#define rmdir_mode(p) rmdir(p)
#define pid_value() getpid()
#endif
/* This subject alone uses 32 entries, 32-KiB scan/JSON budgets and depth 16. */
void *dml_admin_test_malloc(size_t n) { return malloc(n); }
int dml_admin_test_fault(const char *stage) { (void)stage; return 0; }
static void file(const char *path) { FILE *f = fopen(path, "wb"); assert(f); assert(!fclose(f)); }
static void rejected(const char *path, dml_admin_kind kind, const char *detail) {
  dml_admin_handle *h = NULL; dml_service_error e = {0};
  dml_service_code c = dml_admin_inspect(path, kind, &h, &e);
  if (c != DML_SERVICE_INVALID_BOUNDS || !strstr(e.detail, detail)) fprintf(stderr, "bounds: %d %s\n", c, e.detail);
  assert(c == DML_SERVICE_INVALID_BOUNDS && !h && strstr(e.detail, detail));
}
int main(void) {
  char root[128], stage[256], path[1024]; snprintf(root, sizeof(root), "admin-bounds-%lu", (unsigned long)pid_value());
  assert(!mkdir_mode(root)); snprintf(path, sizeof(path), "%s/data.mdb", root); file(path);
  snprintf(stage, sizeof(stage), "%s/.dml-incremental-sync-v1", root); assert(!mkdir_mode(stage));
  dml_admin_handle *h = NULL; dml_service_error e = {0};
  assert(dml_admin_inspect(root, DML_ADMIN_STAGING, &h, &e) == DML_SERVICE_OK); dml_admin_destroy(h);
  for (unsigned i = 0; i < 33; i++) { snprintf(path, sizeof(path), "%s/entry-%u", stage, i); file(path); }
  rejected(root, DML_ADMIN_STAGING, "entry count");
  for (unsigned i = 0; i < 33; i++) { snprintf(path, sizeof(path), "%s/entry-%u", stage, i); assert(!remove(path)); }
  assert(!rmdir_mode(stage)); snprintf(path, sizeof(path), "%s/data.mdb", root); assert(!remove(path));
  for (unsigned i = 0; i < 31; i++) {
    char name[241]; memset(name, 'a' + (char)(i % 26), 240); name[0] = (char)('A' + i / 26); name[239] = (char)('a' + i % 26); name[240] = 0;
    snprintf(path, sizeof(path), "%s/%s", root, name); assert(!mkdir_mode(path));
  }
  rejected(root, DML_ADMIN_CALLER_STATE, "metadata bytes");
  for (unsigned i = 0; i < 31; i++) {
    char name[241]; memset(name, 'a' + (char)(i % 26), 240); name[0] = (char)('A' + i / 26); name[239] = (char)('a' + i % 26); name[240] = 0;
    snprintf(path, sizeof(path), "%s/%s", root, name); assert(!rmdir_mode(path));
  }
  assert(!rmdir_mode(root));
  char depth[64]; size_t n = 0;
  for (unsigned i = 0; i < 17; i++) { depth[n++] = '.'; depth[n++] = '/'; } depth[n] = 0;
  rejected(depth, DML_ADMIN_STAGING, "path depth");
  puts("Native reduced entry, metadata and no-follow depth bounds passed."); return 0;
}

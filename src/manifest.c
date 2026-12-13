#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define seek_file _fseeki64
#define tell_file _ftelli64
#else
#include <unistd.h>
#include <fcntl.h>
#define seek_file fseeko
#define tell_file ftello
#endif
#include "dml/manifest.h"
#include "commit_graph.h"
#include "encoding.h"
#include "repo_internal.h"
#include "repo_storage.h"
#include "service_internal.h"
#include "sha256.h"

#ifndef DML_MANIFEST_COUNT_LIMIT
#define DML_MANIFEST_COUNT_LIMIT UINT64_C(16777216)
#endif
#ifndef DML_MANIFEST_DEPENDENCY_LIMIT
#define DML_MANIFEST_DEPENDENCY_LIMIT UINT64_C(16777216)
#endif
#ifndef DML_MANIFEST_BYTE_LIMIT
#define DML_MANIFEST_BYTE_LIMIT (UINT64_C(1) << 31)
#endif
#ifndef DML_MANIFEST_TOTAL_LIMIT
#define DML_MANIFEST_TOTAL_LIMIT (UINT64_C(1) << 40)
#endif
#define RECORD_MAX (16u * 1024u * 1024u)
#define BLOCK 65536u
struct dml_manifest {
  FILE *file;
  dml_manifest_info info;
  uint64_t rows_offset, position, bytes;
};
typedef struct {
  dml_manifest_row row;
  uint64_t order;
  uint32_t generation;
  uint8_t state, reachable, error_datum;
} indexed_row;
typedef struct {
  dml_manifest_row row;
  uint64_t first, count, next;
} stack_row;
static dml_service_code bad(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, DML_INTEGRITY_ERROR, 0,
                          "manifest.validate", detail);
}
static dml_service_code closure_failure(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INTEGRITY_ERROR, DML_INVALID_PAYLOAD, 0,
                          "manifest.closure", detail);
}
static dml_service_code arg(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_ARGUMENT, DML_INVALID_ARGUMENT, 0,
                          "manifest.arguments", detail);
}
static dml_service_code bound(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_INVALID_BOUNDS, DML_INVALID_BOUNDS, 0, "manifest.bounds",
                          detail);
}
static dml_service_code io(dml_service_error *e, const char *detail) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_STORAGE_ERROR, errno, "manifest.file",
                          detail);
}
static dml_service_code oom(dml_service_error *e) {
  return dml_service_fail(e, DML_SERVICE_RESOURCE_ERROR, DML_OUT_OF_MEMORY, 0, "manifest.allocate",
                          "allocation failed");
}
#ifdef _WIN32
static bool wide(const char *p, wchar_t w[32768]) {
  return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, w, 32768) != 0;
}
static FILE *open_file(const char *p, const char *mode) {
  wchar_t w[32768], m[16];
  if (!wide(p, w)) {
    errno = EINVAL;
    return NULL;
  }
  size_t n = strlen(mode);
  for (size_t i = 0; i <= n; i++)
    m[i] = (wchar_t)mode[i];
  return _wfopen(w, m);
}
static int remove_file(const char *p) {
  wchar_t w[32768];
  return wide(p, w) ? _wremove(w) : -1;
}
static int make_dir(const char *p) {
  wchar_t w[32768];
  if (!wide(p, w))
    return -1;
  if (CreateDirectoryW(w, NULL))
    return 0;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    errno = EEXIST;
    return -1;
  }
  errno = EIO;
  return -1;
}
#else
#define open_file fopen
#define remove_file remove
static int make_dir(const char *p) { return mkdir(p, 0700); }
#endif
static char *join(const char *a, const char *b) {
  size_t x = strlen(a), y = strlen(b);
  if (x > SIZE_MAX - y - 2)
    return NULL;
  char *p = malloc(x + y + 2);
  if (p) {
    memcpy(p, a, x);
    p[x] = '/';
    memcpy(p + x + 1, b, y + 1);
  }
  return p;
}
static dml_service_code write_all(FILE *f, const void *p, size_t n, dml_service_error *e) {
  const uint8_t *bytes = p;
  while (n) {
    size_t block = n > BLOCK ? BLOCK : n;
    if (fwrite(bytes, 1, block, f) != block)
      return io(e, "write failed");
    bytes += block;
    n -= block;
  }
  return DML_SERVICE_OK;
}
static dml_service_code read_all(FILE *f, void *p, size_t n, dml_service_error *e) {
  uint8_t *bytes = p;
  while (n) {
    size_t block = n > BLOCK ? BLOCK : n;
    if (fread(bytes, 1, block, f) != block)
      return ferror(f) ? io(e, "read failed") : bad(e, "truncated input");
    bytes += block;
    n -= block;
  }
  return DML_SERVICE_OK;
}
static dml_service_code end_file(FILE *f, dml_service_error *e) {
  int c = fgetc(f);
  return ferror(f)  ? io(e, "read end failed")
         : c == EOF ? DML_SERVICE_OK
                    : bad(e, "trailing bytes");
}
static dml_service_code durable(FILE *f, dml_service_error *e) {
  if (fflush(f) != 0)
    return io(e, "flush failed");
#ifdef _WIN32
  if (_commit(_fileno(f)) != 0)
    return io(e, "file sync failed");
#else
  if (fsync(fileno(f)) != 0)
    return io(e, "file sync failed");
#endif
  return DML_SERVICE_OK;
}
typedef struct {
  const void *data;
  size_t size;
} input_span;
static bool overlaps(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn)
    return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static bool empty_output(const void *p, size_t n) {
  const uint8_t *bytes = p;
  for (size_t i = 0; i < n; i++)
    if (bytes[i])
      return false;
  return true;
}
static input_span path_span(const char *path) {
  return (input_span){path, path ? strlen(path) + 1 : 0};
}
static dml_service_code check_output(void *out, size_t size, dml_service_error *e,
                                     const input_span *inputs, size_t count, bool zero) {
  if (overlaps(e, sizeof(*e), out, size))
    return DML_SERVICE_INVALID_ARGUMENT;
  for (size_t i = 0; i < count; i++)
    if (overlaps(e, sizeof(*e), inputs[i].data, inputs[i].size))
      return DML_SERVICE_INVALID_ARGUMENT;
  if (!out)
    return arg(e, "output required");
  for (size_t i = 0; i < count; i++)
    if (overlaps(out, size, inputs[i].data, inputs[i].size))
      return arg(e, "output overlaps input/state");
  if (zero && !empty_output(out, size))
    return arg(e, "output must be zero initialized");
  return DML_SERVICE_OK;
}
static dml_service_code check_error(dml_service_error *e, const input_span *inputs, size_t count) {
  for (size_t i = 0; i < count; i++)
    if (overlaps(e, sizeof(*e), inputs[i].data, inputs[i].size))
      return DML_SERVICE_INVALID_ARGUMENT;
  return DML_SERVICE_OK;
}
static dml_service_code cleanup_error(dml_service_code s, int code, const char *detail,
                                      dml_service_error *e) {
  if (!e->cleanup_native_code) {
    e->cleanup_native_code = code;
    snprintf(e->cleanup_detail, sizeof(e->cleanup_detail), "%s", detail);
  }
  if (s == DML_SERVICE_OK) {
    e->code = DML_SERVICE_RESOURCE_ERROR;
    e->cause = DML_STORAGE_ERROR;
    e->native_code = code;
    snprintf(e->stage, sizeof(e->stage), "manifest.cleanup");
    snprintf(e->detail, sizeof(e->detail), "%s", detail);
    s = e->code;
  }
  return s;
}
static dml_service_code remove_owned(const char *path, dml_service_code s, dml_service_error *e) {
  if (path && remove_file(path) != 0 && errno != ENOENT)
    return cleanup_error(s, errno, "owned temporary/output cleanup failed", e);
  return s;
}
static dml_service_code finish(FILE **f, dml_service_code s, dml_service_error *e) {
  if (*f && fclose(*f) != 0)
    s = cleanup_error(s, errno, "file close failed", e);
  *f = NULL;
  return s;
}
static dml_service_code close_owned_manifest(dml_manifest *m, dml_service_code s,
                                             dml_service_error *e) {
  if (m) {
    s = finish(&m->file, s, e);
    free(m);
  }
  return s;
}
static dml_service_code sync_parent(const char *path, dml_service_error *e) {
#ifdef _WIN32
  (void)path;
  (void)e;
  return DML_SERVICE_OK;
#else
  const char *slash = strrchr(path, '/');
  size_t n = slash ? (size_t)(slash - path) : 1;
  if (slash == path)
    n = 1;
  char *parent = malloc(n + 1);
  if (!parent)
    return oom(e);
  if (slash)
    memcpy(parent, path, n);
  else
    parent[0] = '.';
  parent[n] = 0;
  int fd = open(parent, O_RDONLY);
  free(parent);
  if (fd < 0)
    return io(e, "output parent open failed");
  dml_service_code s = DML_SERVICE_OK;
  if (fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP)
    s = io(e, "output parent sync failed");
  if (close(fd) != 0)
    s = cleanup_error(s, errno, "output parent close failed", e);
  return s;
#endif
}
static void hex(const uint8_t *p, size_t n, char *out) {
  static const char digits[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2 * i] = digits[p[i] >> 4];
    out[2 * i + 1] = digits[p[i] & 15];
  }
  out[2 * n] = 0;
}
static bool unhex(const char *p, size_t n, uint8_t *out) {
  if (strlen(p) != 2 * n)
    return false;
  for (size_t i = 0; i < n; i++) {
    unsigned v = 0;
    for (size_t j = 0; j < 2; j++) {
      unsigned char c = (unsigned char)p[2 * i + j];
      if (c >= '0' && c <= '9')
        v = v * 16 + c - '0';
      else if (c >= 'a' && c <= 'f')
        v = v * 16 + c - 'a' + 10;
      else
        return false;
    }
    out[i] = (uint8_t)v;
  }
  return true;
}
static bool decimal(const char *p, uint64_t *out) {
  if (!*p || (p[0] == '0' && p[1]))
    return false;
  uint64_t n = 0;
  for (; *p; p++) {
    if (*p < '0' || *p > '9' || n > (UINT64_MAX - (unsigned)(*p - '0')) / 10)
      return false;
    n = n * 10 + (unsigned)(*p - '0');
  }
  *out = n;
  return true;
}
static bool tokens(char *line, char **parts, size_t count) {
  size_t n = strlen(line);
  if (!n || line[n - 1] != '\n')
    return false;
  line[--n] = 0;
  for (size_t i = 0; i < count; i++) {
    parts[i] = line;
    char *space = strchr(line, ' ');
    if (i + 1 == count)
      return *line && space == NULL;
    if (!space || space == line)
      return false;
    *space = 0;
    line = space + 1;
  }
  return false;
}
static dml_service_code line_read(FILE *f, char line[257], uint64_t *bytes,
                                  dml_sha256_context *hash, dml_service_error *e) {
  size_t n = 0;
  int c;
  while (n < 256 && (c = fgetc(f)) != EOF) {
    if (c == 0 || c > 127)
      return bad(e, "non-ASCII manifest");
    line[n++] = (char)c;
    if (c == '\n')
      break;
  }
  if (ferror(f))
    return io(e, "manifest read failed");
  if (!n || line[n - 1] != '\n')
    return bad(e, "missing or overlong manifest line");
  if (*bytes > DML_MANIFEST_BYTE_LIMIT || n > DML_MANIFEST_BYTE_LIMIT - *bytes)
    return bound(e, "manifest byte ceiling");
  *bytes += n;
  line[n] = 0;
  if (hash)
    dml_sha256_update(hash, (uint8_t *)line, n);
  return DML_SERVICE_OK;
}
static dml_service_code parse_row(char *line, dml_manifest_row *row, dml_service_error *e) {
  char *p[4];
  uint64_t k, size;
  if (!tokens(line, p, 4) || !decimal(p[0], &k) || k < 2 || k > 6 ||
      !unhex(p[1], 16, row->id.bytes) || !unhex(p[2], 32, row->sha256) || !decimal(p[3], &size))
    return bad(e, "noncanonical manifest row");
  if (size <= 24 || size > RECORD_MAX + 24)
    return bound(e, "manifest frame size");
  row->kind = (dml_record_type)k;
  row->size = size;
  return DML_SERVICE_OK;
}
static dml_service_code rewind_rows(dml_manifest *m, dml_service_error *e) {
  if (seek_file(m->file, (int64_t)m->rows_offset, SEEK_SET) != 0)
    return io(e, "manifest seek failed");
  m->position = 0;
  m->bytes = m->rows_offset;
  return DML_SERVICE_OK;
}
typedef struct {
  int64_t offset;
  uint64_t position, bytes;
} cursor_position;
static dml_service_code save_cursor(dml_manifest *m, cursor_position *saved, dml_service_error *e) {
  saved->offset = (int64_t)tell_file(m->file);
  saved->position = m->position;
  saved->bytes = m->bytes;
  return saved->offset < 0 ? io(e, "manifest cursor save failed") : DML_SERVICE_OK;
}
static dml_service_code restore_cursor(dml_manifest *m, const cursor_position *saved,
                                       dml_service_code s, dml_service_error *e) {
  if (saved->offset < 0)
    return s;
  clearerr(m->file);
  if (seek_file(m->file, saved->offset, SEEK_SET) != 0)
    return cleanup_error(s, errno, "manifest cursor restore failed", e);
  m->position = saved->position;
  m->bytes = saved->bytes;
  return s;
}
typedef struct {
  dml_manifest_read_fn read;
  void *context;
  uint8_t buffer[BLOCK];
  size_t position, count;
  uint64_t bytes, fetched;
  bool eof;
} manifest_source;
static dml_service_code source_byte(manifest_source *source, int *value, dml_service_error *e) {
  if (source->position == source->count) {
    if (source->eof) {
      *value = EOF;
      return DML_SERVICE_OK;
    }
    size_t count = 0;
    dml_service_code s =
        source->read(source->context, source->buffer, sizeof(source->buffer), &count, e);
    if (s != DML_SERVICE_OK)
      return s;
    if (count > sizeof(source->buffer))
      return arg(e, "reader exceeded capacity");
    if (count > DML_MANIFEST_BYTE_LIMIT - source->fetched)
      return bound(e, "manifest reader byte ceiling");
    source->fetched += count;
    source->count = count;
    source->position = 0;
    if (!count) {
      source->eof = true;
      *value = EOF;
      return DML_SERVICE_OK;
    }
  }
  *value = source->buffer[source->position++];
  source->bytes++;
  return DML_SERVICE_OK;
}
static dml_service_code source_line(manifest_source *source, char line[257],
                                    dml_sha256_context *hash, dml_service_error *e) {
  size_t n = 0;
  dml_service_code s = DML_SERVICE_OK;
  while (n < 256) {
    int c = EOF;
    s = source_byte(source, &c, e);
    if (s != DML_SERVICE_OK)
      return s;
    if (c == EOF)
      break;
    if (c == 0 || c > 127)
      return bad(e, "non-ASCII manifest");
    line[n++] = (char)c;
    if (c == '\n')
      break;
  }
  if (!n || line[n - 1] != '\n')
    return bad(e, "missing or overlong manifest line");
  line[n] = 0;
  dml_sha256_update(hash, (uint8_t *)line, n);
  return DML_SERVICE_OK;
}
static dml_service_code file_reader(void *context, uint8_t *buffer, size_t capacity, size_t *count,
                                    dml_service_error *e) {
  FILE *file = context;
  *count = fread(buffer, 1, capacity, file);
  return ferror(file) ? io(e, "manifest read failed") : DML_SERVICE_OK;
}
/* The sole header/root/row grammar serves both file handles and already-open
 * no-follow host readers. Reader validation never creates scratch or files. */
static dml_service_code parse_manifest(manifest_source *source, const uint8_t *expected,
                                       dml_manifest_info *info, uint64_t *rows_offset,
                                       dml_service_error *e) {
  dml_sha256_context hash;
  dml_sha256_init(&hash);
  char line[257], *p[6];
  uint64_t roots = 0;
  dml_service_code s = source_line(source, line, &hash, e);
  if (s == DML_SERVICE_OK &&
      (!tokens(line, p, 6) || strcmp(p[0], "DMLM") || strcmp(p[1], "1") || !decimal(p[2], &roots) ||
       !decimal(p[3], &info->record_count) || !decimal(p[4], &info->total_bytes) ||
       !unhex(p[5], 32, info->stream_sha256)))
    s = bad(e, "noncanonical manifest header");
  if (s == DML_SERVICE_OK &&
      (roots > 256 || info->record_count > DML_MANIFEST_COUNT_LIMIT ||
       ((roots == 0) != (info->record_count == 0)) || info->total_bytes < 24 + 16 * roots ||
       info->total_bytes > DML_MANIFEST_TOTAL_LIMIT))
    s = bound(e, "manifest counts or total");
  if (s == DML_SERVICE_OK)
    info->root_count = (size_t)roots;
  for (size_t i = 0; s == DML_SERVICE_OK && i < info->root_count; i++) {
    s = source_line(source, line, &hash, e);
    char *r[2];
    if (s == DML_SERVICE_OK &&
        (!tokens(line, r, 2) || strcmp(r[0], "root") || !unhex(r[1], 16, info->roots[i].bytes) ||
         (i && memcmp(info->roots[i - 1].bytes, info->roots[i].bytes, 16) >= 0)))
      s = bad(e, "noncanonical manifest roots");
  }
  *rows_offset = source->bytes;
  uint64_t total = 24 + 16 * roots;
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < info->record_count; i++) {
    dml_manifest_row row = {0};
    s = source_line(source, line, &hash, e);
    if (s == DML_SERVICE_OK)
      s = parse_row(line, &row, e);
    if (s == DML_SERVICE_OK && row.size > DML_MANIFEST_TOTAL_LIMIT - total)
      s = bound(e, "manifest total ceiling");
    if (s == DML_SERVICE_OK)
      total += row.size;
  }
  if (s == DML_SERVICE_OK) {
    int c = EOF;
    s = source_byte(source, &c, e);
    if (s == DML_SERVICE_OK && c != EOF)
      s = bad(e, "trailing manifest bytes");
  }
  if (s == DML_SERVICE_OK && total != info->total_bytes)
    s = bad(e, "manifest total mismatch");
  if (s == DML_SERVICE_OK) {
    info->manifest_bytes = source->bytes;
    dml_sha256_final(&hash, info->manifest_sha256);
    if (expected && memcmp(expected, info->manifest_sha256, 32))
      s = bad(e, "manifest digest mismatch");
  }
  return s;
}
static dml_service_code open_stream(FILE *file, const uint8_t *expected, dml_manifest **out,
                                    dml_service_error *e) {
  dml_service_code preflight = DML_SERVICE_OK;
  if (seek_file(file, 0, SEEK_END) != 0)
    preflight = io(e, "manifest size seek failed");
  int64_t file_size = preflight == DML_SERVICE_OK ? (int64_t)tell_file(file) : -1;
  if (preflight == DML_SERVICE_OK && file_size < 0)
    preflight = io(e, "manifest size failed");
  if (preflight == DML_SERVICE_OK && (uint64_t)file_size > DML_MANIFEST_BYTE_LIMIT)
    preflight = bound(e, "manifest file byte ceiling");
  if (preflight == DML_SERVICE_OK && seek_file(file, 0, SEEK_SET) != 0)
    preflight = io(e, "manifest rewind failed");
  if (preflight != DML_SERVICE_OK)
    return finish(&file, preflight, e);
  dml_manifest *m = calloc(1, sizeof(*m));
  if (!m) {
    dml_service_code s = oom(e);
    return finish(&file, s, e);
  }
  m->file = file;
  manifest_source source = {.read = file_reader, .context = file};
  dml_service_code s = parse_manifest(&source, expected, &m->info, &m->rows_offset, e);
  if (s == DML_SERVICE_OK)
    s = rewind_rows(m, e);
  if (s == DML_SERVICE_OK) {
    *out = m;
    dml_service_error_clear(e);
  } else {
    s = finish(&m->file, s, e);
    free(m);
  }
  return s;
}
dml_service_code dml_manifest_open(const char *path, const uint8_t *expected, dml_manifest **out,
                                   dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {path_span(path), {expected, expected ? 32 : 0}};
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, 2, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (!path || !*path)
    return arg(e, "path and empty manifest handle required");
  FILE *file = open_file(path, "rb");
  if (!file) {
    if (errno == ENOENT)
      return dml_service_fail(e, DML_SERVICE_NOT_FOUND, DML_NOT_FOUND, errno, "manifest.open",
                              "manifest was not found");
    return io(e, "manifest open failed");
  }
  return open_stream(file, expected, out, e);
}
dml_service_code dml_manifest_validate_reader(dml_manifest_read_fn read, void *context,
                                              const uint8_t *expected, dml_manifest_info *out,
                                              dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {{context, context ? 1 : 0}, {expected, expected ? 32 : 0}};
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, 2, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (!read)
    return arg(e, "manifest reader and output required");
  manifest_source source = {.read = read, .context = context};
  dml_manifest_info result = {0};
  uint64_t rows_offset = 0;
  dml_service_code s = parse_manifest(&source, expected, &result, &rows_offset, e);
  if (s == DML_SERVICE_OK) {
    *out = result;
    dml_service_error_clear(e);
  }
  return s;
}
dml_service_code dml_manifest_get_info(const dml_manifest *m, dml_manifest_info *out,
                                       dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {{m, m ? sizeof(*m) : 0}};
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, 1, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (!m)
    return arg(e, "manifest and output required");
  *out = m->info;
  dml_service_error_clear(e);
  return DML_SERVICE_OK;
}
dml_service_code dml_manifest_next(dml_manifest *m, bool *has, dml_manifest_row *out,
                                   dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {{m, m ? sizeof(*m) : 0}, {has, has ? sizeof(*has) : 0}};
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, 2, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (overlaps(has, has ? sizeof(*has) : 0, m, m ? sizeof(*m) : 0))
    return arg(e, "presence output overlaps manifest state");
  if (!m || !has || *has)
    return arg(e, "manifest and empty row/false presence outputs required");
  if (m->position == m->info.record_count) {
    *has = false;
    dml_service_error_clear(e);
    return DML_SERVICE_OK;
  }
  char line[257];
  dml_manifest_row row = {0};
  uint64_t bytes = m->bytes;
  int64_t offset = (int64_t)tell_file(m->file);
  if (offset < 0)
    return io(e, "manifest cursor position failed");
  dml_service_code s = line_read(m->file, line, &bytes, NULL, e);
  if (s == DML_SERVICE_OK)
    s = parse_row(line, &row, e);
  if (s == DML_SERVICE_OK) {
    m->bytes = bytes;
    m->position++;
    *out = row;
    *has = true;
    dml_service_error_clear(e);
  } else {
    clearerr(m->file);
    if (seek_file(m->file, offset, SEEK_SET) != 0)
      s = cleanup_error(s, errno, "cursor restore failed", e);
  }
  return s;
}
void dml_manifest_close(dml_manifest *m) {
  if (m) {
    if (m->file)
      fclose(m->file);
    free(m);
  }
}
static dml_service_code hash_file(const char *path, uint64_t limit, uint64_t *size,
                                  uint8_t digest[32], dml_service_error *e) {
  FILE *f = open_file(path, "rb");
  if (!f)
    return io(e, "staged file open failed");
  dml_sha256_context hash;
  dml_sha256_init(&hash);
  uint8_t block[BLOCK];
  uint64_t total = 0;
  dml_service_code s = DML_SERVICE_OK;
  size_t n;
  while ((n = fread(block, 1, sizeof(block), f)) != 0) {
    if (total > limit || n > limit - total) {
      s = bound(e, "file byte ceiling");
      break;
    }
    total += n;
    dml_sha256_update(&hash, block, n);
  }
  if (ferror(f) && s == DML_SERVICE_OK)
    s = io(e, "file hash read failed");
  s = finish(&f, s, e);
  if (s == DML_SERVICE_OK) {
    *size = total;
    dml_sha256_final(&hash, digest);
  }
  return s;
}
static dml_service_code staged_path(const char *directory, const char *kind,
                                    const uint8_t digest[32], char **out, dml_service_error *e) {
  char name[65];
  hex(digest, 32, name);
  char *group = join(directory, kind);
  if (!group)
    return oom(e);
  *out = join(group, name);
  free(group);
  return *out ? DML_SERVICE_OK : oom(e);
}
static dml_service_code check_file(const char *path, uint64_t size, const uint8_t digest[32],
                                   dml_service_error *e) {
  uint64_t actual_size = 0;
  uint8_t actual[32];
  dml_service_code s = hash_file(path, size, &actual_size, actual, e);
  if (s == DML_SERVICE_OK && (actual_size != size || memcmp(actual, digest, 32)))
    s = bad(e, "immutable staged identity mismatch");
  return s;
}
static dml_service_code copy_file(FILE *src, FILE *dst, dml_sha256_context *hash,
                                  dml_service_error *e) {
  uint8_t block[BLOCK];
  size_t n;
  dml_service_code s = DML_SERVICE_OK;
  while (s == DML_SERVICE_OK && (n = fread(block, 1, sizeof(block), src)) != 0) {
    if (hash)
      dml_sha256_update(hash, block, n);
    s = write_all(dst, block, n, e);
  }
  return s == DML_SERVICE_OK && ferror(src) ? io(e, "copy read failed") : s;
}
static dml_service_code stage(const char *source, const char *directory, const char *kind,
                              uint64_t size, const uint8_t digest[32], dml_service_error *e) {
  char *group = join(directory, kind), *target = NULL, *temporary = NULL;
  FILE *in = NULL, *out = NULL;
  bool temporary_owned = false;
  dml_service_code s = DML_SERVICE_OK;
  if (!group)
    return oom(e);
  if (make_dir(directory) != 0 && errno != EEXIST)
    s = io(e, "staging directory create failed");
  if (s == DML_SERVICE_OK && make_dir(group) != 0 && errno != EEXIST)
    s = io(e, "staging group create failed");
  if (s == DML_SERVICE_OK)
    s = staged_path(directory, kind, digest, &target, e);
  if (s == DML_SERVICE_OK) {
    in = open_file(target, "rb");
    if (in) {
      s = finish(&in, s, e);
      if (s == DML_SERVICE_OK)
        s = check_file(target, size, digest, e);
      goto done;
    }
    if (errno != ENOENT) {
      s = io(e, "staged file inspect failed");
      goto done;
    }
  }
  if (s == DML_SERVICE_OK) {
#ifdef _WIN32
    static volatile LONG sequence;
    size_t length = strlen(group);
    if (length > 32768 - 80)
      s = bound(e, "staging path ceiling");
    else {
      temporary = malloc(length + 80);
      if (!temporary)
        s = oom(e);
    }
    if (s == DML_SERVICE_OK)
      for (unsigned attempt = 0; attempt < 256; attempt++) {
        snprintf(temporary, length + 80, "%s/.incoming-%lu-%lu-%lu", group,
                 (unsigned long)GetCurrentProcessId(), (unsigned long)GetTickCount(),
                 (unsigned long)InterlockedIncrement(&sequence));
        out = open_file(temporary, "wbx");
        if (out) {
          temporary_owned = true;
          break;
        }
        if (errno != EEXIST) {
          s = io(e, "staging temporary create failed");
          break;
        }
      }
    if (s == DML_SERVICE_OK && !out) {
      free(temporary);
      temporary = NULL;
      s = io(e, "staging temporary collision ceiling");
    }
#else
    temporary = join(group, ".incoming-XXXXXX");
    if (!temporary)
      s = oom(e);
    else {
      int fd = mkstemp(temporary);
      if (fd < 0)
        s = io(e, "staging temporary create failed");
      else {
        temporary_owned = true;
        out = fdopen(fd, "wb");
        if (!out) {
          close(fd);
          s = io(e, "staging temporary open failed");
        }
      }
    }
#endif
    if (s == DML_SERVICE_OK && !out)
      s = io(e, "staging temporary open failed");
  }
  if (s == DML_SERVICE_OK) {
    in = open_file(source, "rb");
    if (!in)
      s = io(e, "stage source open failed");
  }
  if (s == DML_SERVICE_OK)
    s = copy_file(in, out, NULL, e);
  if (s == DML_SERVICE_OK)
    s = durable(out, e);
  s = finish(&in, s, e);
  s = finish(&out, s, e);
  if (s == DML_SERVICE_OK)
    s = check_file(temporary, size, digest, e);
  if (s == DML_SERVICE_OK) {
#ifdef _WIN32
    wchar_t t[32768], p[32768];
    if (!wide(target, t) || !wide(temporary, p))
      s = io(e, "staging path conversion failed");
    else if (!CreateHardLinkW(t, p, NULL)) {
      if (GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS)
        s = check_file(target, size, digest, e);
      else
        s = io(e, "staging publication failed");
    }
#else
    if (link(temporary, target) != 0) {
      if (errno == EEXIST)
        s = check_file(target, size, digest, e);
      else
        s = io(e, "staging publication failed");
    }
    if (s == DML_SERVICE_OK) {
      int fd = open(group, O_RDONLY);
      if (fd < 0)
        s = io(e, "staging directory open failed");
      else {
        if (fsync(fd) != 0 && errno != EINVAL && errno != ENOTSUP)
          s = io(e, "staging directory sync failed");
        if (close(fd) != 0 && s == DML_SERVICE_OK)
          s = io(e, "staging directory close failed");
      }
    }
#endif
  }
done:
  s = finish(&in, s, e);
  s = finish(&out, s, e);
  if (temporary_owned)
    s = remove_owned(temporary, s, e);
  free(temporary);
  free(target);
  free(group);
  return s;
}
static void object_key(uint8_t key[19], uint8_t prefix, dml_record_type kind,
                       const dml_object_id *id) {
  key[0] = prefix;
  dml_write_u16_le(key + 1, kind);
  memcpy(key + 3, id->bytes, 16);
}
static dml_service_code get_row(dml_commit_graph *g, dml_record_type kind, const dml_object_id *id,
                                indexed_row *row, bool *found, dml_service_error *e) {
  uint8_t key[19];
  object_key(key, 'o', kind, id);
  return dml_graph_get(g, key, sizeof(key), row, sizeof(*row), found, e);
}
static dml_service_code put_row(dml_commit_graph *g, const indexed_row *row, dml_service_error *e) {
  uint8_t key[19];
  object_key(key, 'o', row->row.kind, &row->row.id);
  return dml_graph_put(g, key, sizeof(key), row, sizeof(*row), e);
}
static dml_service_code number(dml_commit_graph *g, uint8_t prefix, uint64_t n, void *p, size_t len,
                               bool put, dml_service_error *e) {
  uint8_t key[9];
  key[0] = prefix;
  dml_write_u64_le(key + 1, n);
  bool found = false;
  if (put)
    return dml_graph_put(g, key, sizeof(key), p, len, e);
  dml_service_code s = dml_graph_get(g, key, sizeof(key), p, len, &found, e);
  return s != DML_SERVICE_OK || found ? s : bad(e, "missing private index row");
}
static dml_service_code read_piece_path(const char *path, const dml_manifest_row *row,
                                        uint8_t *buffer, dml_service_error *e) {
  dml_service_code s = DML_SERVICE_OK;
  FILE *f = open_file(path, "rb");
  if (!f)
    s = errno == ENOENT ? bad(e, "missing staged piece") : io(e, "piece open failed");
  uint8_t frame[24];
  if (s == DML_SERVICE_OK)
    s = read_all(f, frame, 24, e);
  if (s == DML_SERVICE_OK &&
      (dml_read_u16_le(frame) != row->kind || dml_read_u16_le(frame + 2) ||
       dml_read_u32_le(frame + 4) != row->size - 24 || memcmp(frame + 8, row->id.bytes, 16)))
    s = bad(e, "typed piece header mismatch");
  if (s == DML_SERVICE_OK)
    s = read_all(f, buffer, (size_t)row->size - 24, e);
  if (s == DML_SERVICE_OK)
    s = end_file(f, e);
  s = finish(&f, s, e);
  if (s == DML_SERVICE_OK) {
    uint8_t digest[32];
    dml_sha256_context h;
    dml_sha256_init(&h);
    dml_sha256_update(&h, frame, 24);
    dml_sha256_update(&h, buffer, (size_t)row->size - 24);
    dml_sha256_final(&h, digest);
    if (memcmp(digest, row->sha256, 32))
      s = bad(e, "piece digest mismatch");
  }
  if (s == DML_SERVICE_OK) {
    dml_object_id actual;
    dml_error cause = {0};
    dml_status core = dml_object_id_compute(buffer, (size_t)row->size - 24, &actual, &cause);
    if (core != DML_OK)
      s = dml_service_from_core(e, &cause, "manifest.record", true);
    else if (dml_read_u16_le(buffer + 6) != row->kind || memcmp(actual.bytes, row->id.bytes, 16))
      s = bad(e, "typed packed record identity mismatch");
  }
  return s;
}
static dml_service_code piece_read(const char *directory, const dml_manifest_row *row,
                                   uint8_t *buffer, dml_service_error *e) {
  char *path = NULL;
  dml_service_code s = staged_path(directory, "pieces", row->sha256, &path, e);
  if (s == DML_SERVICE_OK)
    s = read_piece_path(path, row, buffer, e);
  free(path);
  return s;
}
dml_service_code dml_manifest_check_piece(const char *path, const dml_manifest_row *row,
                                          dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {path_span(path), {row, row ? sizeof(*row) : 0}};
  if (check_error(e, inputs, 2) != DML_SERVICE_OK)
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!path || !*path || !row || row->kind < 2 || row->kind > 6)
    return arg(e, "piece path and typed row required");
  if (row->size <= 24 || row->size > RECORD_MAX + 24)
    return bound(e, "piece size bound");
  uint8_t *buffer = malloc((size_t)row->size - 24);
  if (!buffer)
    return oom(e);
  dml_service_code s = read_piece_path(path, row, buffer, e);
  free(buffer);
  if (s == DML_SERVICE_OK)
    dml_service_error_clear(e);
  return s;
}
dml_service_code dml_manifest_validate_piece_reader(dml_manifest_read_fn read, void *context,
                                                    dml_manifest_row *out, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {{context, context ? 1 : 0}};
  dml_service_code s = check_output(out, sizeof(*out), e, inputs, 1, true);
  if (s != DML_SERVICE_OK)
    return s;
  if (!read)
    return arg(e, "piece reader required");
  uint8_t *packed = malloc(RECORD_MAX + 24);
  if (!packed)
    return oom(e);
  size_t total = 0;
  uint8_t block[BLOCK];
  dml_sha256_context hash;
  dml_sha256_init(&hash);
  while (s == DML_SERVICE_OK) {
    size_t count = 0;
    s = read(context, block, sizeof(block), &count, e);
    if (s != DML_SERVICE_OK || count == 0)
      break;
    if (count > sizeof(block)) {
      s = arg(e, "piece reader exceeded capacity");
      break;
    }
    if (count > RECORD_MAX + 24 - total) {
      s = bound(e, "piece reader byte ceiling");
      break;
    }
    memcpy(packed + total, block, count);
    total += count;
    dml_sha256_update(&hash, block, count);
  }
  dml_manifest_row row = {0};
  if (s == DML_SERVICE_OK && total <= 24)
    s = bad(e, "truncated piece frame");
  if (s == DML_SERVICE_OK) {
    row.kind = (dml_record_type)dml_read_u16_le(packed);
    row.size = total;
    memcpy(row.id.bytes, packed + 8, 16);
    if (row.kind < 2 || row.kind > 6 || dml_read_u16_le(packed + 2) ||
        dml_read_u32_le(packed + 4) != total - 24)
      s = bad(e, "piece frame header mismatch");
  }
  if (s == DML_SERVICE_OK) {
    dml_object_id actual;
    dml_error cause = {0};
    dml_status core = dml_object_id_compute(packed + 24, total - 24, &actual, &cause);
    if (core != DML_OK)
      s = dml_service_from_core(e, &cause, "manifest.record", true);
    else if (dml_read_u16_le(packed + 30) != row.kind || memcmp(actual.bytes, row.id.bytes, 16))
      s = bad(e, "piece packed typed ID mismatch");
  }
  if (s == DML_SERVICE_OK) {
    dml_sha256_final(&hash, row.sha256);
    *out = row;
    dml_service_error_clear(e);
  }
  free(packed);
  return s;
}
/* Validate dependency-first order and complete reachability using only fixed
 * metadata in bounded LMDB. The packed input buffer never survives this call. */
static dml_service_code validate_record(dml_commit_graph *g, const dml_manifest_info *info,
                                        const dml_manifest_row *row, uint64_t order,
                                        const uint8_t *packed, uint64_t *edges,
                                        dml_service_error *e) {
  indexed_row old = {0};
  bool found = false;
  dml_service_code s = get_row(g, row->kind, &row->id, &old, &found, e);
  if (s == DML_SERVICE_OK && found)
    return closure_failure(e, "duplicate typed record");
  dml_dependency_cursor *cursor = NULL;
  dml_error cause = {0};
  if (s == DML_SERVICE_OK) {
    dml_status core =
        dml_dependencies_open((dml_bytes){packed, (size_t)row->size - 24}, &cursor, &cause);
    if (core != DML_OK)
      s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
  }
  while (s == DML_SERVICE_OK) {
    bool has = false;
    dml_record_type kind;
    dml_object_id id;
    dml_status core = dml_dependencies_next(cursor, &has, &kind, &id, &cause);
    if (core != DML_OK) {
      s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
      break;
    }
    if (!has)
      break;
    if (*edges >= DML_MANIFEST_DEPENDENCY_LIMIT) {
      s = bound(e, "stream dependency ceiling");
      break;
    }
    (*edges)++;
    s = get_row(g, kind, &id, &old, &found, e);
    if (s == DML_SERVICE_OK && !found)
      s = closure_failure(e, "dependency is not earlier");
    if (s == DML_SERVICE_OK && row->kind == DML_REC_NODE &&
        dml_read_u32_le(packed + 20) == DML_NODE_ERROR && !old.error_datum)
      s = bad(e, "ERROR node target is not ERROR datum");
  }
  dml_dependencies_close(cursor);
  indexed_row value = {.row = *row,
                       .order = order,
                       .error_datum = row->kind == DML_REC_DATUM &&
                                      dml_read_u32_le(packed + 20) == DML_DATUM_ERROR};
  for (size_t i = 0; row->kind == DML_REC_COMMIT && i < info->root_count; i++)
    if (!memcmp(info->roots[i].bytes, row->id.bytes, 16))
      value.reachable = 1;
  if (s == DML_SERVICE_OK)
    s = put_row(g, &value, e);
  if (s == DML_SERVICE_OK)
    s = number(g, 'i', order, &value.row, sizeof(value.row), true, e);
  return s;
}
static dml_service_code validate_closure(dml_commit_graph *g, const char *directory,
                                         const dml_manifest_info *info, uint8_t *buffer,
                                         dml_service_error *e) {
  dml_service_code s = DML_SERVICE_OK;
  for (size_t i = 0; s == DML_SERVICE_OK && i < info->root_count; i++) {
    indexed_row r = {0};
    bool found = false;
    s = get_row(g, DML_REC_COMMIT, &info->roots[i], &r, &found, e);
    if (s == DML_SERVICE_OK && !found)
      s = closure_failure(e, "listed root commit missing");
  }
  for (uint64_t i = info->record_count; s == DML_SERVICE_OK && i != 0;) {
    dml_manifest_row row = {0};
    indexed_row value = {0};
    bool found = false;
    s = number(g, 'i', --i, &row, sizeof(row), false, e);
    if (s == DML_SERVICE_OK)
      s = get_row(g, row.kind, &row.id, &value, &found, e);
    if (s == DML_SERVICE_OK && (!found || !value.reachable))
      s = closure_failure(e, "record outside selected closure");
    if (s == DML_SERVICE_OK)
      s = piece_read(directory, &row, buffer, e);
    dml_dependency_cursor *cursor = NULL;
    dml_error cause = {0};
    if (s == DML_SERVICE_OK) {
      dml_status core =
          dml_dependencies_open((dml_bytes){buffer, (size_t)row.size - 24}, &cursor, &cause);
      if (core != DML_OK)
        s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
    }
    while (s == DML_SERVICE_OK) {
      bool has = false;
      dml_record_type kind;
      dml_object_id id;
      dml_status core = dml_dependencies_next(cursor, &has, &kind, &id, &cause);
      if (core != DML_OK) {
        s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
        break;
      }
      if (!has)
        break;
      s = get_row(g, kind, &id, &value, &found, e);
      if (s == DML_SERVICE_OK && (!found || value.order >= i))
        s = closure_failure(e, "missing or misordered dependency");
      if (s == DML_SERVICE_OK) {
        value.reachable = 1;
        s = put_row(g, &value, e);
      }
    }
    dml_dependencies_close(cursor);
  }
  return s;
}
static dml_service_code cleanup(dml_commit_graph *g, dml_service_code s, dml_service_error *e) {
  int code = dml_graph_close(g, e);
  if (code)
    s = cleanup_error(s, code, "private index cleanup failed", e);
  return s;
}
static dml_service_code row_write(FILE *f, const dml_manifest_row *r, dml_service_error *e) {
  char id[33], digest[65], line[160];
  hex(r->id.bytes, 16, id);
  hex(r->sha256, 32, digest);
  int n = snprintf(line, sizeof(line), "%u %s %s %llu\n", (unsigned)r->kind, id, digest,
                   (unsigned long long)r->size);
  return n > 0 && (size_t)n < sizeof(line) ? write_all(f, line, (size_t)n, e)
                                           : bound(e, "manifest row format");
}
static dml_service_code header_write(FILE *f, const dml_manifest_info *info, dml_service_error *e) {
  char digest[65], line[256];
  hex(info->stream_sha256, 32, digest);
  int n = snprintf(line, sizeof(line), "DMLM 1 %zu %llu %llu %s\n", info->root_count,
                   (unsigned long long)info->record_count, (unsigned long long)info->total_bytes,
                   digest);
  dml_service_code s = n > 0 && (size_t)n < sizeof(line) ? write_all(f, line, (size_t)n, e)
                                                         : bound(e, "manifest header format");
  for (size_t i = 0; s == DML_SERVICE_OK && i < info->root_count; i++) {
    char id[33];
    hex(info->roots[i].bytes, 16, id);
    n = snprintf(line, sizeof(line), "root %s\n", id);
    s = write_all(f, line, (size_t)n, e);
  }
  return s;
}
dml_service_code dml_manifest_split(const char *path, const char *directory,
                                    const char *manifest_path, const char *parent,
                                    dml_manifest_info *out, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {path_span(path), path_span(directory), path_span(manifest_path),
                         path_span(parent)};
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, 4, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (!path || !*path || !directory || !*directory || !manifest_path || !*manifest_path ||
      (parent && !*parent))
    return arg(e, "split paths and output required");
  dml_service_error_clear(e);
  dml_commit_graph g = {0};
  dml_service_code s = dml_graph_open_at(&g, parent, ".dml-manifest-", e);
  char *piece = g.directory ? join(g.directory, "piece") : NULL;
  FILE *source = NULL, *rows = NULL, *output = NULL;
  bool output_owned = false;
  uint8_t *buffer = NULL;
  dml_manifest_info info = {0};
  uint64_t edges = 0;
  dml_sha256_context stream;
  dml_sha256_init(&stream);
  if (s == DML_SERVICE_OK && !piece)
    s = oom(e);
  if (s == DML_SERVICE_OK) {
    source = open_file(path, "rb");
    rows = tmpfile();
    buffer = malloc(RECORD_MAX);
    if (!source || !rows)
      s = io(e, "split input/rows open failed");
    else if (!buffer)
      s = oom(e);
  }
  uint8_t header[24];
  if (s == DML_SERVICE_OK)
    s = read_all(source, header, 24, e);
  if (s == DML_SERVICE_OK) {
    info.root_count = dml_read_u32_le(header + 8);
    info.record_count = dml_read_u64_le(header + 16);
    if (memcmp(header, "DMLL", 4) || dml_read_u32_le(header + 4) != 1 ||
        dml_read_u32_le(header + 12))
      s = bad(e, "stream header");
    else if (info.root_count > 256 || info.record_count > DML_MANIFEST_COUNT_LIMIT ||
             ((info.root_count == 0) != (info.record_count == 0)))
      s = bound(e, "stream counts");
    else
      dml_sha256_update(&stream, header, 24);
  }
  for (size_t i = 0; s == DML_SERVICE_OK && i < info.root_count; i++) {
    s = read_all(source, info.roots[i].bytes, 16, e);
    if (s == DML_SERVICE_OK && i && memcmp(info.roots[i - 1].bytes, info.roots[i].bytes, 16) >= 0)
      s = bad(e, "stream roots not sorted unique");
    if (s == DML_SERVICE_OK)
      dml_sha256_update(&stream, info.roots[i].bytes, 16);
  }
  info.total_bytes = 24 + 16 * info.root_count;
  if (s == DML_SERVICE_OK && info.total_bytes > DML_MANIFEST_TOTAL_LIMIT)
    s = bound(e, "stream header total");
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < info.record_count; i++) {
    uint8_t frame[24];
    dml_manifest_row row = {0};
    s = read_all(source, frame, 24, e);
    if (s != DML_SERVICE_OK)
      break;
    row.kind = (dml_record_type)dml_read_u16_le(frame);
    row.size = 24 + (uint64_t)dml_read_u32_le(frame + 4);
    memcpy(row.id.bytes, frame + 8, 16);
    if (row.kind < 2 || row.kind > 6 || dml_read_u16_le(frame + 2)) {
      s = bad(e, "stream frame header");
      break;
    }
    if (row.size <= 24 || row.size > RECORD_MAX + 24 ||
        row.size > DML_MANIFEST_TOTAL_LIMIT - info.total_bytes) {
      s = bound(e, "stream record/total bound");
      break;
    }
    s = read_all(source, buffer, (size_t)row.size - 24, e);
    if (s != DML_SERVICE_OK)
      break;
    dml_sha256_context hash;
    dml_sha256_init(&hash);
    dml_sha256_update(&hash, frame, 24);
    dml_sha256_update(&hash, buffer, (size_t)row.size - 24);
    dml_sha256_final(&hash, row.sha256);
    dml_object_id actual;
    dml_error cause = {0};
    dml_status core = dml_object_id_compute(buffer, (size_t)row.size - 24, &actual, &cause);
    if (core != DML_OK)
      s = dml_service_from_core(e, &cause, "manifest.record", true);
    else if (dml_read_u16_le(buffer + 6) != row.kind || memcmp(actual.bytes, row.id.bytes, 16))
      s = bad(e, "stream typed ID mismatch");
    if (s == DML_SERVICE_OK)
      s = validate_record(&g, &info, &row, i, buffer, &edges, e);
    FILE *p = NULL;
    if (s == DML_SERVICE_OK) {
      p = open_file(piece, "wbx");
      if (!p)
        s = io(e, "piece temporary open failed");
    }
    if (s == DML_SERVICE_OK)
      s = write_all(p, frame, 24, e);
    if (s == DML_SERVICE_OK)
      s = write_all(p, buffer, (size_t)row.size - 24, e);
    s = finish(&p, s, e);
    if (s == DML_SERVICE_OK)
      s = stage(piece, directory, "pieces", row.size, row.sha256, e);
    s = remove_owned(piece, s, e);
    if (s == DML_SERVICE_OK)
      s = row_write(rows, &row, e);
    if (s == DML_SERVICE_OK) {
      info.total_bytes += row.size;
      dml_sha256_update(&stream, frame, 24);
      dml_sha256_update(&stream, buffer, (size_t)row.size - 24);
    }
  }
  if (s == DML_SERVICE_OK)
    s = end_file(source, e);
  s = finish(&source, s, e);
  if (s == DML_SERVICE_OK)
    s = validate_closure(&g, directory, &info, buffer, e);
  if (s == DML_SERVICE_OK) {
    dml_sha256_final(&stream, info.stream_sha256);
    if (seek_file(rows, 0, SEEK_SET) != 0)
      s = io(e, "rows seek failed");
  }
  if (s == DML_SERVICE_OK) {
    output = open_file(manifest_path, "wbx");
    if (!output)
      s = io(e, "manifest output must be fresh");
    else
      output_owned = true;
  }
  if (s == DML_SERVICE_OK)
    s = header_write(output, &info, e);
  if (s == DML_SERVICE_OK)
    s = copy_file(rows, output, NULL, e);
  if (s == DML_SERVICE_OK)
    s = durable(output, e);
  s = finish(&output, s, e);
  if (s == DML_SERVICE_OK)
    s = sync_parent(manifest_path, e);
  s = finish(&rows, s, e);
  dml_manifest *m = NULL;
  if (s == DML_SERVICE_OK)
    s = dml_manifest_open(manifest_path, NULL, &m, e);
  if (s == DML_SERVICE_OK) {
    info = m->info;
    s = stage(manifest_path, directory, "manifests", info.manifest_bytes, info.manifest_sha256, e);
  }
  s = close_owned_manifest(m, s, e);
  free(buffer);
  s = remove_owned(piece, s, e);
  free(piece);
  s = cleanup(&g, s, e);
  if (s != DML_SERVICE_OK && output_owned)
    s = remove_owned(manifest_path, s, e);
  if (s == DML_SERVICE_OK) {
    *out = info;
    dml_service_error_clear(e);
  }
  return s;
}

dml_service_code dml_manifest_assemble(dml_manifest *m, const char *directory, const char *path,
                                       const char *parent, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {
      {m, m ? sizeof(*m) : 0}, path_span(directory), path_span(path), path_span(parent)};
  if (check_error(e, inputs, 4) != DML_SERVICE_OK)
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!m || !directory || !*directory || !path || !*path || (parent && !*parent))
    return arg(e, "assemble manifest and paths required");
  dml_service_error_clear(e);
  cursor_position saved = {.offset = -1};
  dml_service_code s = save_cursor(m, &saved, e);
  dml_commit_graph g = {0};
  if (s == DML_SERVICE_OK)
    s = dml_graph_open_at(&g, parent, ".dml-manifest-", e);
  FILE *output = NULL;
  bool owned = false;
  uint8_t *buffer = NULL;
  if (s == DML_SERVICE_OK) {
    buffer = malloc(RECORD_MAX);
    if (!buffer)
      s = oom(e);
  }
  if (s == DML_SERVICE_OK)
    s = rewind_rows(m, e);
  if (s == DML_SERVICE_OK) {
    output = open_file(path, "wbx");
    if (!output)
      s = io(e, "assemble output must be fresh");
    else
      owned = true;
  }
  uint8_t header[24] = {0};
  memcpy(header, "DMLL", 4);
  dml_write_u32_le(header + 4, 1);
  dml_write_u32_le(header + 8, (uint32_t)m->info.root_count);
  dml_write_u64_le(header + 16, m->info.record_count);
  uint64_t edges = 0;
  dml_sha256_context stream;
  dml_sha256_init(&stream);
  if (s == DML_SERVICE_OK) {
    s = write_all(output, header, 24, e);
    dml_sha256_update(&stream, header, 24);
  }
  for (size_t i = 0; s == DML_SERVICE_OK && i < m->info.root_count; i++) {
    s = write_all(output, m->info.roots[i].bytes, 16, e);
    dml_sha256_update(&stream, m->info.roots[i].bytes, 16);
  }
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < m->info.record_count; i++) {
    dml_manifest_row row = {0};
    bool has = false;
    s = dml_manifest_next(m, &has, &row, e);
    if (s == DML_SERVICE_OK && !has)
      s = bad(e, "manifest rows disappeared");
    if (s == DML_SERVICE_OK)
      s = piece_read(directory, &row, buffer, e);
    if (s == DML_SERVICE_OK)
      s = validate_record(&g, &m->info, &row, i, buffer, &edges, e);
    uint8_t frame[24] = {0};
    dml_write_u16_le(frame, row.kind);
    dml_write_u32_le(frame + 4, (uint32_t)(row.size - 24));
    memcpy(frame + 8, row.id.bytes, 16);
    if (s == DML_SERVICE_OK)
      s = write_all(output, frame, 24, e);
    if (s == DML_SERVICE_OK)
      s = write_all(output, buffer, (size_t)row.size - 24, e);
    if (s == DML_SERVICE_OK) {
      dml_sha256_update(&stream, frame, 24);
      dml_sha256_update(&stream, buffer, (size_t)row.size - 24);
    }
  }
  if (s == DML_SERVICE_OK)
    s = validate_closure(&g, directory, &m->info, buffer, e);
  if (s == DML_SERVICE_OK) {
    uint8_t digest[32];
    dml_sha256_final(&stream, digest);
    if (memcmp(digest, m->info.stream_sha256, 32))
      s = bad(e, "assembled stream digest mismatch");
  }
  if (s == DML_SERVICE_OK)
    s = durable(output, e);
  s = finish(&output, s, e);
  if (s == DML_SERVICE_OK)
    s = sync_parent(path, e);
  free(buffer);
  s = restore_cursor(m, &saved, s, e);
  s = cleanup(&g, s, e);
  if (s != DML_SERVICE_OK && owned)
    s = remove_owned(path, s, e);
  if (s == DML_SERVICE_OK)
    dml_service_error_clear(e);
  return s;
}
dml_service_code dml_manifest_inventory(dml_txn *txn, dml_manifest *m, const char *directory,
                                        const char *parent, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[] = {{txn, txn ? sizeof(*txn) : 0},
                         {txn ? txn->repo : NULL, txn ? sizeof(*txn->repo) : 0},
                         {m, m ? sizeof(*m) : 0},
                         path_span(directory),
                         path_span(parent)};
  if (check_error(e, inputs, 5) != DML_SERVICE_OK)
    return DML_SERVICE_INVALID_ARGUMENT;
  if (!txn || !dml_txn_is_read(txn) || !m || !directory || !*directory || (parent && !*parent))
    return arg(e, "inventory requires read transaction, manifest and directory");
  dml_service_error_clear(e);
  cursor_position saved = {.offset = -1};
  dml_service_code s = save_cursor(m, &saved, e);
  dml_commit_graph g = {0};
  if (s == DML_SERVICE_OK)
    s = dml_graph_open_at(&g, parent, ".dml-manifest-", e);
  char *frame = g.directory ? join(g.directory, "frame") : NULL;
  uint8_t *buffer = NULL;
  if (s == DML_SERVICE_OK) {
    buffer = malloc(RECORD_MAX);
    if (!frame || !buffer)
      s = oom(e);
  }
  if (s == DML_SERVICE_OK)
    s = rewind_rows(m, e);
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < m->info.record_count; i++) {
    dml_manifest_row row = {0};
    bool has = false;
    s = dml_manifest_next(m, &has, &row, e);
    if (s != DML_SERVICE_OK)
      break;
    char *staged = NULL;
    s = staged_path(directory, "pieces", row.sha256, &staged, e);
    FILE *file = NULL;
    if (s == DML_SERVICE_OK) {
      file = open_file(staged, "rb");
      if (file) {
        s = finish(&file, s, e);
        if (s == DML_SERVICE_OK)
          s = piece_read(directory, &row, buffer, e);
        free(staged);
        continue;
      }
      if (errno != ENOENT)
        s = io(e, "inventory staged inspect failed");
    }
    free(staged);
    dml_error cause = {0};
    dml_status core = DML_OK;
    dml_bytes packed = {0};
    if (s == DML_SERVICE_OK) {
      /* Same checked record-local authority as record export, but route every
       * payload write through the manifest service's 64-KiB IO boundary. */
      core = dml_txn_borrow_object(txn, row.kind, &row.id, RECORD_MAX, &packed, &cause);
      if (core == DML_NOT_FOUND)
        continue;
      if (core != DML_OK)
        s = dml_service_from_core(e, &cause, "manifest.inventory", false);
    }
    FILE *output = NULL;
    if (s == DML_SERVICE_OK) {
      output = open_file(frame, "wbx");
      if (!output)
        s = io(e, "inventory frame must be fresh");
    }
    if (s == DML_SERVICE_OK) {
      uint8_t header[24] = {0};
      dml_write_u16_le(header, row.kind);
      dml_write_u32_le(header + 4, (uint32_t)packed.len);
      memcpy(header + 8, row.id.bytes, 16);
      s = write_all(output, header, sizeof(header), e);
      if (s == DML_SERVICE_OK)
        s = write_all(output, packed.data, packed.len, e);
    }
    s = finish(&output, s, e);
    if (s == DML_SERVICE_OK)
      s = check_file(frame, row.size, row.sha256, e);
    if (s == DML_SERVICE_OK)
      s = stage(frame, directory, "pieces", row.size, row.sha256, e);
    s = remove_owned(frame, s, e);
  }
  s = remove_owned(frame, s, e);
  free(frame);
  free(buffer);
  s = restore_cursor(m, &saved, s, e);
  s = cleanup(&g, s, e);
  if (s == DML_SERVICE_OK)
    dml_service_error_clear(e);
  return s;
}
static int compare_id(const void *a, const void *b) { return memcmp(a, b, 16); }
static dml_service_code add_root(dml_manifest_info *info, const dml_object_id *id,
                                 dml_service_error *e) {
  for (size_t i = 0; i < info->root_count; i++)
    if (!memcmp(info->roots[i].bytes, id->bytes, 16))
      return DML_SERVICE_OK;
  if (info->root_count == 256)
    return bound(e, "union root ceiling");
  info->roots[info->root_count++] = *id;
  return DML_SERVICE_OK;
}
static dml_service_code load_rows(dml_commit_graph *g, dml_manifest *m, uint64_t *unique,
                                  dml_service_error *e) {
  dml_service_code s = rewind_rows(m, e);
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < m->info.record_count; i++) {
    dml_manifest_row row = {0};
    bool has = false, found = false;
    indexed_row value = {0};
    s = dml_manifest_next(m, &has, &row, e);
    if (s == DML_SERVICE_OK)
      s = get_row(g, row.kind, &row.id, &value, &found, e);
    if (s == DML_SERVICE_OK && found &&
        (value.row.size != row.size || memcmp(value.row.sha256, row.sha256, 32)))
      s = bad(e, "inconsistent shared typed record");
    if (s == DML_SERVICE_OK && !found) {
      if (*unique >= DML_MANIFEST_COUNT_LIMIT)
        s = bound(e, "union record ceiling");
      else {
        value = (indexed_row){.row = row};
        s = put_row(g, &value, e);
        (*unique)++;
      }
    }
  }
  return s;
}
static dml_service_code enter_row(dml_commit_graph *g, const char *directory,
                                  const dml_manifest_row *row, uint32_t generation, uint64_t *edges,
                                  uint8_t *buffer, stack_row *frame, dml_service_error *e) {
  indexed_row value = {0};
  bool found = false;
  dml_service_code s = get_row(g, row->kind, &row->id, &value, &found, e);
  if (s == DML_SERVICE_OK && !found)
    s = closure_failure(e, "union missing dependency");
  if (s == DML_SERVICE_OK)
    s = piece_read(directory, row, buffer, e);
  if (s == DML_SERVICE_OK) {
    value.generation = generation;
    value.state = 1;
    s = put_row(g, &value, e);
  }
  *frame = (stack_row){.row = *row, .first = *edges};
  dml_dependency_cursor *cursor = NULL;
  dml_error cause = {0};
  if (s == DML_SERVICE_OK) {
    dml_status core =
        dml_dependencies_open((dml_bytes){buffer, (size_t)row->size - 24}, &cursor, &cause);
    if (core != DML_OK)
      s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
  }
  while (s == DML_SERVICE_OK) {
    bool has = false;
    dml_record_type kind;
    dml_object_id id;
    dml_status core = dml_dependencies_next(cursor, &has, &kind, &id, &cause);
    if (core != DML_OK) {
      s = dml_service_from_core(e, &cause, "manifest.dependencies", true);
      break;
    }
    if (!has)
      break;
    if (*edges >= DML_MANIFEST_DEPENDENCY_LIMIT) {
      s = bound(e, "union dependency ceiling");
      break;
    }
    s = get_row(g, kind, &id, &value, &found, e);
    if (s == DML_SERVICE_OK && !found)
      s = closure_failure(e, "union missing typed dependency");
    if (s == DML_SERVICE_OK) {
      s = number(g, 'e', (*edges)++, &value.row, sizeof(value.row), true, e);
      frame->count++;
    }
  }
  dml_dependencies_close(cursor);
  return s;
}
/* Same semantic dependency order as snapshot export, with disk-backed active,
 * done, edge, pending and output rows. A generation avoids clearing whole maps
 * between per-root projections. */
static dml_service_code order_rows(dml_commit_graph *g, const char *directory,
                                   dml_manifest_info *info, uint32_t generation, uint8_t *buffer,
                                   dml_service_error *e) {
  uint64_t edges = 0;
  info->record_count = 0;
  info->total_bytes = 24 + 16 * info->root_count;
  dml_service_code s = DML_SERVICE_OK;
  for (size_t r = 0; s == DML_SERVICE_OK && r < info->root_count; r++) {
    indexed_row value = {0};
    bool found = false;
    s = get_row(g, DML_REC_COMMIT, &info->roots[r], &value, &found, e);
    if (s == DML_SERVICE_OK && !found)
      s = closure_failure(e, "union root missing");
    if (s != DML_SERVICE_OK)
      break;
    if (value.generation == generation && value.state == 2)
      continue;
    stack_row top = {0};
    uint64_t depth = 1;
    s = enter_row(g, directory, &value.row, generation, &edges, buffer, &top, e);
    if (s == DML_SERVICE_OK)
      s = number(g, 'p', depth, &top, sizeof(top), true, e);
    while (s == DML_SERVICE_OK && depth) {
      s = number(g, 'p', depth, &top, sizeof(top), false, e);
      if (s != DML_SERVICE_OK)
        break;
      if (top.next == top.count) {
        if (info->record_count >= DML_MANIFEST_COUNT_LIMIT ||
            top.row.size > DML_MANIFEST_TOTAL_LIMIT - info->total_bytes) {
          s = bound(e, "union stream ceiling");
          break;
        }
        s = get_row(g, top.row.kind, &top.row.id, &value, &found, e);
        if (s == DML_SERVICE_OK) {
          value.state = 2;
          s = put_row(g, &value, e);
        }
        if (s == DML_SERVICE_OK)
          s = number(g, 'q', info->record_count, &top.row, sizeof(top.row), true, e);
        if (s == DML_SERVICE_OK) {
          info->record_count++;
          info->total_bytes += top.row.size;
          depth--;
        }
        continue;
      }
      dml_manifest_row child = {0};
      s = number(g, 'e', top.first + top.next++, &child, sizeof(child), false, e);
      if (s == DML_SERVICE_OK)
        s = number(g, 'p', depth, &top, sizeof(top), true, e);
      if (s == DML_SERVICE_OK)
        s = get_row(g, child.kind, &child.id, &value, &found, e);
      if (s != DML_SERVICE_OK)
        break;
      if (value.generation == generation) {
        if (value.state == 1)
          s = closure_failure(e, "cycle in union closure");
        continue;
      }
      s = enter_row(g, directory, &child, generation, &edges, buffer, &top, e);
      if (s == DML_SERVICE_OK)
        s = number(g, 'p', ++depth, &top, sizeof(top), true, e);
    }
  }
  return s;
}
static dml_service_code emit_manifest(dml_commit_graph *g, const char *directory, const char *path,
                                      dml_manifest_info *info, uint32_t generation,
                                      dml_service_error *e) {
  uint8_t *buffer = malloc(RECORD_MAX);
  if (!buffer)
    return oom(e);
  dml_service_code s = order_rows(g, directory, info, generation, buffer, e);
  dml_sha256_context hash;
  dml_sha256_init(&hash);
  uint8_t header[24] = {0};
  memcpy(header, "DMLL", 4);
  dml_write_u32_le(header + 4, 1);
  dml_write_u32_le(header + 8, (uint32_t)info->root_count);
  dml_write_u64_le(header + 16, info->record_count);
  if (s == DML_SERVICE_OK) {
    dml_sha256_update(&hash, header, 24);
    for (size_t i = 0; i < info->root_count; i++)
      dml_sha256_update(&hash, info->roots[i].bytes, 16);
  }
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < info->record_count; i++) {
    dml_manifest_row row = {0};
    s = number(g, 'q', i, &row, sizeof(row), false, e);
    if (s == DML_SERVICE_OK)
      s = piece_read(directory, &row, buffer, e);
    if (s == DML_SERVICE_OK) {
      uint8_t frame[24] = {0};
      dml_write_u16_le(frame, row.kind);
      dml_write_u32_le(frame + 4, (uint32_t)(row.size - 24));
      memcpy(frame + 8, row.id.bytes, 16);
      dml_sha256_update(&hash, frame, 24);
      dml_sha256_update(&hash, buffer, (size_t)row.size - 24);
    }
  }
  FILE *out = NULL;
  bool owned = false;
  if (s == DML_SERVICE_OK) {
    dml_sha256_final(&hash, info->stream_sha256);
    out = open_file(path, "wbx");
    if (!out)
      s = io(e, "union output must be fresh");
    else
      owned = true;
  }
  if (s == DML_SERVICE_OK)
    s = header_write(out, info, e);
  for (uint64_t i = 0; s == DML_SERVICE_OK && i < info->record_count; i++) {
    dml_manifest_row row = {0};
    s = number(g, 'q', i, &row, sizeof(row), false, e);
    if (s == DML_SERVICE_OK)
      s = row_write(out, &row, e);
  }
  if (s == DML_SERVICE_OK)
    s = durable(out, e);
  s = finish(&out, s, e);
  if (s == DML_SERVICE_OK)
    s = sync_parent(path, e);
  free(buffer);
  dml_manifest *m = NULL;
  if (s == DML_SERVICE_OK)
    s = dml_manifest_open(path, NULL, &m, e);
  if (s == DML_SERVICE_OK) {
    *info = m->info;
    s = stage(path, directory, "manifests", info->manifest_bytes, info->manifest_sha256, e);
  }
  s = close_owned_manifest(m, s, e);
  if (s != DML_SERVICE_OK && owned)
    s = remove_owned(path, s, e);
  return s;
}
dml_service_code dml_manifest_union(const char *const *paths, size_t count, const char *directory,
                                    const char *path, const char *parent, dml_manifest_info *out,
                                    dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[261] = {{paths, paths && count <= 256 ? count * sizeof(*paths) : 0},
                            path_span(directory),
                            path_span(path),
                            path_span(parent)};
  size_t input_count = 4;
  if (paths && count <= 256)
    for (size_t i = 0; i < count; i++)
      inputs[input_count++] = path_span(paths[i]);
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, input_count, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if ((count && !paths) || !directory || !*directory || !path || !*path || (parent && !*parent))
    return arg(e, "union paths/directory/output required");
  if (count > 256)
    return bound(e, "union source count");
  for (size_t i = 0; i < count; i++)
    if (!paths[i] || !*paths[i])
      return arg(e, "union source path required");
  dml_service_error_clear(e);
  dml_commit_graph g = {0};
  dml_service_code s = dml_graph_open_at(&g, parent, ".dml-manifest-", e);
  char *stream = g.directory ? join(g.directory, "validated.dmll") : NULL;
  uint64_t unique = 0;
  dml_manifest_info info = {0};
  bool owned = false;
  if (s == DML_SERVICE_OK && !stream)
    s = oom(e);
  for (size_t i = 0; s == DML_SERVICE_OK && i < count; i++) {
    dml_manifest *m = NULL;
    s = dml_manifest_open(paths[i], NULL, &m, e);
    if (s == DML_SERVICE_OK)
      s = dml_manifest_assemble(m, directory, stream, parent, e);
    if (s == DML_SERVICE_OK)
      s = remove_owned(stream, s, e);
    if (s == DML_SERVICE_OK)
      s = load_rows(&g, m, &unique, e);
    for (size_t j = 0; s == DML_SERVICE_OK && j < m->info.root_count; j++)
      s = add_root(&info, &m->info.roots[j], e);
    s = close_owned_manifest(m, s, e);
  }
  if (s == DML_SERVICE_OK) {
    qsort(info.roots, info.root_count, sizeof(info.roots[0]), compare_id);
    s = emit_manifest(&g, directory, path, &info, 1, e);
    owned = s == DML_SERVICE_OK;
  }
  s = remove_owned(stream, s, e);
  free(stream);
  s = cleanup(&g, s, e);
  if (s != DML_SERVICE_OK && owned)
    s = remove_owned(path, s, e);
  if (s == DML_SERVICE_OK) {
    *out = info;
    dml_service_error_clear(e);
  }
  return s;
}
dml_service_code dml_manifest_capture(dml_txn *txn, const char *directory, const char *parent,
                                      const dml_export_options *options, bool per_root,
                                      dml_capture_result *out, dml_service_error *e) {
  dml_service_error local = {0};
  if (!e)
    e = &local;
  input_span inputs[521] = {{txn, txn ? sizeof(*txn) : 0},
                            {txn ? txn->repo : NULL, txn ? sizeof(*txn->repo) : 0},
                            path_span(directory),
                            path_span(parent),
                            {options, options ? sizeof(*options) : 0}};
  size_t input_count = 5;
  if (options && options->root_count <= 256 && options->selection_count <= 256) {
    inputs[input_count++] =
        (input_span){options->roots, options->root_count * sizeof(*options->roots)};
    inputs[input_count++] =
        (input_span){options->selections, options->selection_count * sizeof(*options->selections)};
    if (options->selections)
      for (size_t i = 0; i < options->selection_count; i++) {
        const dml_export_selection *selection = options->selections + i;
        inputs[input_count++] = (input_span){selection->name.data, selection->name.len};
        inputs[input_count++] = (input_span){
            selection->expected, selection->expected ? sizeof(*selection->expected) : 0};
      }
  }
  dml_service_code checked = check_output(out, sizeof(*out), e, inputs, input_count, true);
  if (checked != DML_SERVICE_OK)
    return checked;
  if (!txn || !dml_txn_is_read(txn) || !directory || !*directory || !options ||
      (parent && !*parent))
    return arg(e, "capture requires read transaction, directory, options and output");
  if (options->root_count > 256 || options->selection_count > 256)
    return bound(e, "capture root/selection ceiling");
  if ((options->root_count && !options->roots) ||
      (options->selection_count && !options->selections))
    return arg(e, "capture arrays required");
  for (size_t i = 0; i < options->selection_count; i++) {
    const dml_export_selection *selection = options->selections + i;
    if (selection->kind != DML_REF_HEAD && selection->kind != DML_REF_TAG)
      return arg(e, "capture selects only heads/tags");
    if (dml_name_validate(selection->name, NULL) != DML_OK)
      return arg(e, "invalid capture selection name");
  }
  dml_service_error_clear(e);
  dml_commit_graph g = {0};
  dml_service_code s = dml_graph_open_at(&g, parent, ".dml-manifest-", e);
  char *stream = g.directory ? join(g.directory, "capture.dmll") : NULL,
       *manifest = g.directory ? join(g.directory, "manifest") : NULL;
  dml_capture_result *result = calloc(1, sizeof(*result));
  dml_export_result exported = {0};
  if (s == DML_SERVICE_OK && (!stream || !manifest || !result))
    s = oom(e);
  if (s == DML_SERVICE_OK)
    s = dml_txn_export_file(txn, stream, parent, options, &exported, e);
  if (s == DML_SERVICE_OK)
    s = dml_manifest_split(stream, directory, manifest, parent, &result->union_manifest, e);
  if (s == DML_SERVICE_OK && per_root && result->union_manifest.root_count) {
    dml_manifest *m = NULL;
    s = dml_manifest_open(manifest, NULL, &m, e);
    uint64_t unique = 0;
    if (s == DML_SERVICE_OK)
      s = load_rows(&g, m, &unique, e);
    s = close_owned_manifest(m, s, e);
    if (s == DML_SERVICE_OK)
      s = remove_owned(manifest, s, e);
    for (size_t i = 0; s == DML_SERVICE_OK && i < result->union_manifest.root_count; i++) {
      dml_manifest_info *one = &result->per_root[i];
      one->root_count = 1;
      one->roots[0] = result->union_manifest.roots[i];
      s = emit_manifest(&g, directory, manifest, one, (uint32_t)i + 1, e);
      if (s == DML_SERVICE_OK) {
        result->per_root_count++;
        s = remove_owned(manifest, s, e);
      }
    }
  }
  s = remove_owned(stream, s, e);
  s = remove_owned(manifest, s, e);
  free(stream);
  free(manifest);
  s = cleanup(&g, s, e);
  if (s == DML_SERVICE_OK) {
    *out = *result;
    dml_service_error_clear(e);
  }
  free(result);
  return s;
}

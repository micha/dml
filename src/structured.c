#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <utf8proc.h>

#include "dml/structured.h"
#include "dml/object.h"
#include "service_internal.h"

/* Clean upstream sources are compiled only here, with internal linkage. */
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define yyjson_api static
#define YYJSON_DISABLE_WRITER 1
#define YYJSON_DISABLE_UTILS 1
#define YYJSON_DISABLE_INCR_READER 1
#include "../vendor/yyjson/yyjson.c"
#if YYJSON_DISABLE_FAST_FP_CONV || !YYJSON_HAS_IEEE_754
#error "structured JSON requires yyjson's locale-independent IEEE-754 reader"
#endif
#if defined(__FAST_MATH__)
#error "structured JSON requires strict IEEE-754 arithmetic, not fast-math"
#endif
_Static_assert(sizeof(double) == 8 && FLT_RADIX == 2 && DBL_MANT_DIG == 53 &&
    DBL_MIN_EXP == -1021 && DBL_MAX_EXP == 1024,
    "structured JSON requires IEEE-754 binary64 double");
#define RYU_H
static int d2s_buffered_n(double, char *);
static void d2s_buffered(double, char *);
static char *d2s(double);
#include "../vendor/ryu/ryu/d2s.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

/* Fault hooks belong to a separate test subject, never the installed library. */
#ifdef DML_STRUCTURED_TEST_ALLOCATOR
extern void *dml_structured_test_malloc(size_t);
extern void *dml_structured_test_realloc(void *, size_t);
#define st_malloc dml_structured_test_malloc
#define st_realloc dml_structured_test_realloc
#else
#define st_malloc malloc
#define st_realloc realloc
#endif

typedef struct {
  uint8_t *data;
  size_t len, capacity, maximum;
  bool target;
  dml_service_code code;
} st_writer;

static bool st_overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn) return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static bool st_alias(dml_bytes input, const dml_structured_options *options,
    dml_buffer *out, dml_service_error *error) {
  return st_overlap(input.data, input.len, options, sizeof(*options)) ||
      st_overlap(input.data, input.len, out, sizeof(*out)) ||
      st_overlap(input.data, input.len, error, sizeof(*error)) ||
      st_overlap(options, sizeof(*options), out, sizeof(*out)) ||
      st_overlap(options, sizeof(*options), error, sizeof(*error)) ||
      st_overlap(out, sizeof(*out), error, sizeof(*error));
}
static dml_service_code st_fail(dml_service_error *error, dml_service_code code) {
  return dml_service_fail(error, code,
      code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY : DML_OK,
      0, "structured", code == DML_SERVICE_RESOURCE_ERROR ? "JSON allocation" :
      code == DML_SERVICE_INVALID_BOUNDS ? "JSON bounds" : "invalid JSON or target");
}
static void *st_yy_malloc(void *ctx, size_t n) { (void)ctx; return st_malloc(n); }
static void *st_yy_realloc(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx; (void)old; return st_realloc(p, n);
}
static void st_yy_free(void *ctx, void *p) { (void)ctx; free(p); }
static const yyjson_alc st_allocator = {st_yy_malloc, st_yy_realloc, st_yy_free, NULL};

static bool st_put(st_writer *w, const void *p, size_t n) {
  if (w->code) return false;
  if (n > w->maximum - w->len) { w->code = DML_SERVICE_INVALID_BOUNDS; return false; }
  size_t needed = w->len + n;
  if (needed > w->capacity) {
    size_t capacity = w->capacity ? w->capacity : 64;
    while (capacity < needed) {
      if (capacity > w->maximum / 2) { capacity = w->maximum; break; }
      capacity *= 2;
    }
    if (capacity > w->maximum) capacity = w->maximum;
    void *next = st_realloc(w->data, capacity);
    if (!next) { w->code = DML_SERVICE_RESOURCE_ERROR; return false; }
    w->data = next; w->capacity = capacity;
  }
  if (n) memcpy(w->data + w->len, p, n);
  w->len += n;
  return true;
}
static bool st_char(st_writer *w, char c) { return st_put(w, &c, 1); }
static bool st_u16(st_writer *w, uint32_t cp) {
  static const char hex[] = "0123456789abcdef";
  char s[6] = {'\\','u',hex[(cp >> 12) & 15],hex[(cp >> 8) & 15],hex[(cp >> 4) & 15],hex[cp & 15]};
  return st_put(w, s, sizeof(s));
}
static bool st_string(st_writer *w, const char *s, size_t len, bool key) {
  if (!st_char(w, '"')) return false;
  for (size_t i = 0; i < len;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t n = utf8proc_iterate((const uint8_t *)s + i, (utf8proc_ssize_t)(len - i), &cp);
    if (n <= 0 || cp < 0 || (cp >= 0xd800 && cp <= 0xdfff) ||
        (cp == 0 && (key || w->target))) { w->code = DML_SERVICE_INVALID_ARGUMENT; return false; }
    i += (size_t)n;
    if (cp == '"' || cp == '\\') { if (!st_char(w, '\\') || !st_char(w, (char)cp)) return false; }
    else if (cp == '\b') { if (!st_put(w, "\\b", 2)) return false; }
    else if (cp == '\t') { if (!st_put(w, "\\t", 2)) return false; }
    else if (cp == '\n') { if (!st_put(w, "\\n", 2)) return false; }
    else if (cp == '\f') { if (!st_put(w, "\\f", 2)) return false; }
    else if (cp == '\r') { if (!st_put(w, "\\r", 2)) return false; }
    else if (cp >= 0x20 && cp < 0x80) { if (!st_char(w, (char)cp)) return false; }
    else if (cp < 0x10000) { if (!st_u16(w, (uint32_t)cp)) return false; }
    else {
      cp -= 0x10000;
      if (!st_u16(w, 0xd800u + ((uint32_t)cp >> 10)) || !st_u16(w, 0xdc00u + ((uint32_t)cp & 1023))) return false;
    }
  }
  return st_char(w, '"');
}
static bool st_reserved(const char *s, size_t len) {
  static const char *const names[] = {
    "backend", "runtime_options", "credentials", "credential", "ssh_config", "timeout",
    "pack_cache", "piece_budget", "cache_directory", "cache_dir", "profile", "aws_profile",
    "access_key", "access_key_id", "secret_key", "secret_access_key", "session_token",
    "aws_access_key_id", "aws_secret_access_key", "aws_session_token", "password",
    "private_key", "tls", "tls_verify", "tls_ca", "endpoint_url"
  };
  char lowered[32]; size_t written = 0;
  for (size_t i = 0; i < len;) {
    utf8proc_int32_t cp;
    utf8proc_ssize_t n = utf8proc_iterate((const uint8_t *)s+i, (utf8proc_ssize_t)(len-i), &cp);
    if (n <= 0) return false;
    cp = utf8proc_tolower(cp);
    if (cp < 0 || cp >= 128 || written == sizeof(lowered)) return false;
    lowered[written++] = (char)cp; i += (size_t)n;
  }
  for (size_t i = 0; i < sizeof(names)/sizeof(*names); i++)
    if (strlen(names[i]) == written && !memcmp(lowered, names[i], written)) return true;
  return false;
}
static int st_key_compare(const void *a, const void *b) {
  yyjson_val *x = *(yyjson_val *const *)a, *y = *(yyjson_val *const *)b;
  size_t xn = yyjson_get_len(x), yn = yyjson_get_len(y), n = xn < yn ? xn : yn;
  int cmp = memcmp(yyjson_get_str(x), yyjson_get_str(y), n);
  return cmp ? cmp : (xn > yn) - (xn < yn);
}
static bool st_float(st_writer *w, const char *raw, size_t len) {
  /* Raw tokens are NUL-terminated by yyjson, but copy explicitly so that number
   * conversion never relies on internal parser buffer layout. */
  char *token = st_malloc(len + 1);
  if (!token) { w->code = DML_SERVICE_RESOURCE_ERROR; return false; }
  memcpy(token, raw, len); token[len] = 0;
  yyjson_val val; yyjson_read_err err = {0};
  const char *end = yyjson_read_number(token, &val, 0, &st_allocator, &err);
  double value = end ? yyjson_get_num(&val) : 0;
  bool valid = end == token + len && isfinite(value);
  free(token);
  if (!valid) { w->code = err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? DML_SERVICE_RESOURCE_ERROR : DML_SERVICE_INVALID_ARGUMENT; return false; }
  char ryu[32], digits[24], result[40];
  int rn = d2s_buffered_n(value, ryu), start = ryu[0] == '-', count = 0, pos = start;
  while (pos < rn && ryu[pos] != 'E') { if (ryu[pos] != '.') digits[count++] = ryu[pos]; pos++; }
  int exponent = 0, sign = 1; pos++;
  if (pos < rn && ryu[pos] == '-') { sign = -1; pos++; }
  else if (pos < rn && ryu[pos] == '+') pos++;
  while (pos < rn) exponent = exponent * 10 + ryu[pos++] - '0';
  exponent *= sign;
  size_t n = 0;
  if (start) result[n++] = '-';
  if (exponent >= -4 && exponent < 16) {
    int point = exponent + 1;
    if (point <= 0) {
      result[n++] = '0'; result[n++] = '.';
      for (int i = 0; i < -point; i++) result[n++] = '0';
      memcpy(result+n, digits, (size_t)count); n += (size_t)count;
    } else {
      for (int i = 0; i < point; i++) result[n++] = i < count ? digits[i] : '0';
      result[n++] = '.';
      if (point >= count) result[n++] = '0';
      else { memcpy(result+n, digits+point, (size_t)(count-point)); n += (size_t)(count-point); }
    }
  } else {
    result[n++] = digits[0];
    if (count > 1) { result[n++] = '.'; memcpy(result+n, digits+1, (size_t)count-1); n += (size_t)count-1; }
    result[n++] = 'e'; result[n++] = exponent < 0 ? '-' : '+';
    unsigned e = (unsigned)(exponent < 0 ? -exponent : exponent);
    if (e >= 100) result[n++] = (char)('0' + e/100);
    result[n++] = (char)('0' + (e/10)%10); result[n++] = (char)('0' + e%10);
  }
  return st_put(w, result, n);
}
static bool st_value(st_writer *w, yyjson_val *v, unsigned depth) {
  if (yyjson_is_obj(v) || yyjson_is_arr(v)) {
    if (++depth > DML_STRUCTURED_MAX_DEPTH) { w->code = DML_SERVICE_INVALID_BOUNDS; return false; }
  }
  if (yyjson_is_obj(v)) {
    size_t count = yyjson_obj_size(v);
    yyjson_val **keys = NULL;
    if (count) {
      keys = st_malloc(count * sizeof(*keys));
      if (!keys) { w->code = DML_SERVICE_RESOURCE_ERROR; return false; }
      yyjson_obj_iter it = yyjson_obj_iter_with(v);
      for (size_t i = 0; i < count; i++) keys[i] = yyjson_obj_iter_next(&it);
      qsort(keys, count, sizeof(*keys), st_key_compare);
    }
    bool ok = st_char(w, '{');
    for (size_t i = 0; ok && i < count; i++) {
      const char *key = yyjson_get_str(keys[i]); size_t len = yyjson_get_len(keys[i]);
      if ((i && st_key_compare(&keys[i-1], &keys[i]) == 0) || (w->target && st_reserved(key, len))) {
        w->code = DML_SERVICE_INVALID_ARGUMENT; ok = false; break;
      }
      ok = (!i || st_char(w, ',')) && st_string(w, key, len, true) && st_char(w, ':') &&
          st_value(w, yyjson_obj_iter_get_val(keys[i]), depth);
    }
    free(keys);
    return ok && st_char(w, '}');
  }
  if (yyjson_is_arr(v)) {
    if (!st_char(w, '[')) return false;
    yyjson_arr_iter it = yyjson_arr_iter_with(v); yyjson_val *item; size_t i = 0;
    while ((item = yyjson_arr_iter_next(&it))) {
      if ((i++ && !st_char(w, ',')) || !st_value(w, item, depth)) return false;
    }
    return st_char(w, ']');
  }
  if (yyjson_is_str(v)) return st_string(w, yyjson_get_str(v), yyjson_get_len(v), false);
  if (yyjson_is_null(v)) return st_put(w, "null", 4);
  if (yyjson_is_bool(v)) return yyjson_get_bool(v) ? st_put(w, "true", 4) : st_put(w, "false", 5);
  if (yyjson_is_raw(v)) {
    const char *s = yyjson_get_raw(v); size_t n = yyjson_get_len(v);
    if (memchr(s, '.', n) || memchr(s, 'e', n) || memchr(s, 'E', n)) return st_float(w, s, n);
    if (n == 2 && s[0] == '-' && s[1] == '0') return st_char(w, '0');
    return st_put(w, s, n);
  }
  w->code = DML_SERVICE_INVALID_ARGUMENT; return false;
}
static bool st_ascii_alnum(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }
static bool st_host(yyjson_val *v) {
  if (!yyjson_is_str(v)) return false;
  const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v);
  if (!n || n > 253 || !st_ascii_alnum((unsigned char)s[0])) return false;
  for (size_t i = 1; i < n; i++) if (!st_ascii_alnum((unsigned char)s[i]) && s[i] != '.' && s[i] != '_' && s[i] != '-') return false;
  return true;
}
static bool st_bucket(yyjson_val *v) {
  if (!yyjson_is_str(v)) return false;
  const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v);
  if (n < 3 || n > 63) return false;
  for (size_t i = 0; i < n; i++) {
    bool alnum = (s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9');
    if (!alnum && ((i == 0 || i == n-1) || (s[i] != '-' && s[i] != '.'))) return false;
    if (s[i] == '.' && i && s[i-1] == '.') return false;
  }
  const char *const prefixes[] = {"xn--", "sthree-", "amzn-s3-demo-"};
  const char *const suffixes[] = {"-s3alias", "--ol-s3", ".mrap", "--x-s3", "--table-s3"};
  for (size_t i = 0; i < sizeof(prefixes)/sizeof(*prefixes); i++) if (n >= strlen(prefixes[i]) && !memcmp(s,prefixes[i],strlen(prefixes[i]))) return false;
  for (size_t i = 0; i < sizeof(suffixes)/sizeof(*suffixes); i++) if (n >= strlen(suffixes[i]) && !memcmp(s+n-strlen(suffixes[i]),suffixes[i],strlen(suffixes[i]))) return false;
  unsigned dots = 0; bool ipv4 = true, digit = false;
  for (size_t i = 0; i < n; i++) {
    if (s[i] >= '0' && s[i] <= '9') digit = true;
    else if (s[i] == '.' && digit) { dots++; digit = false; }
    else ipv4 = false;
  }
  return !(ipv4 && dots == 3 && digit);
}
static bool st_prefix(yyjson_val *v) {
  if (!yyjson_is_str(v)) return false;
  const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v), start = 0;
  if (!n || n > 877) return false;
  for (size_t i = 0; i <= n; i++) if (i == n || s[i] == '/') {
    if (dml_name_validate((dml_bytes){(const uint8_t *)s+start, i-start}, NULL) != DML_OK) return false;
    start = i+1;
  }
  return true;
}
static bool st_region(yyjson_val *v) {
  if (!yyjson_is_str(v)) return false;
  const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v); bool dash = false, part = false;
  for (size_t i = 0; i < n; i++) {
    if ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9')) part = true;
    else if (s[i] == '-' && part) { part = false; dash = true; }
    else return false;
  }
  return part && dash;
}
static bool st_schema(dml_bytes backend, yyjson_val *root) {
  if (!yyjson_is_obj(root)) return false;
  if (backend.len == 10 && !memcmp(backend.data, "filesystem", 10)) {
    yyjson_val *v = yyjson_obj_get(root, "repository");
    if (yyjson_obj_size(root) != 1 || !yyjson_is_str(v)) return false;
    const char *s = yyjson_get_str(v); size_t n = yyjson_get_len(v);
#ifdef _WIN32
    /* ntpath.isabs: rooted drive or UNC paths; a single leading slash is
     * accepted on supported Python 3.10-3.12 as in the existing target schema. */
    return n && (s[0] == '/' || s[0] == '\\' ||
        (n >= 3 && s[1] == ':' && (s[2] == '/' || s[2] == '\\')));
#else
    return n && s[0] == '/';
#endif
  }
  if (backend.len == 3 && !memcmp(backend.data, "ssh", 3))
    return yyjson_obj_size(root) == 1 && st_host(yyjson_obj_get(root, "host"));
  if (backend.len == 2 && !memcmp(backend.data, "s3", 2))
    return yyjson_obj_size(root) == 3 && st_bucket(yyjson_obj_get(root, "bucket")) &&
        st_prefix(yyjson_obj_get(root, "prefix")) && st_region(yyjson_obj_get(root, "region"));
  return true;
}
static dml_service_code st_run(dml_bytes input, const dml_structured_options *options,
    const dml_bytes *backend, dml_buffer *out, dml_service_error *error) {
  if (!out || st_alias(input, options, out, error) ||
      (backend && (st_overlap(backend->data, backend->len, out, sizeof(*out)) || st_overlap(backend->data, backend->len,error,sizeof(*error)))))
    return DML_SERVICE_INVALID_ARGUMENT;
  if (out->data || out->len || !options || (!input.data && input.len) ||
      (backend && ((!backend->data && backend->len) || dml_name_validate(*backend, NULL) != DML_OK)))
    return st_fail(error, DML_SERVICE_INVALID_ARGUMENT);
  if (!options->max_input || !options->max_output || options->max_input > DML_STRUCTURED_MAX_SIZE ||
      options->max_output > DML_STRUCTURED_MAX_SIZE || input.len > options->max_input)
    return st_fail(error, DML_SERVICE_INVALID_BOUNDS);
  dml_service_error_clear(error);
  /* Bound the parser's nesting before it allocates. This is only a structural
   * resource preflight; yyjson independently validates the complete grammar. */
  unsigned depth = 0; bool string = false, escape = false;
  for (size_t i = 0; i < input.len; i++) {
    unsigned char c = input.data[i];
    if (string) { if (escape) escape = false; else if (c == '\\') escape = true; else if (c == '"') string = false; }
    else if (c == '"') string = true;
    else if (c == '[' || c == '{') { if (++depth > DML_STRUCTURED_MAX_DEPTH) return st_fail(error, DML_SERVICE_INVALID_BOUNDS); }
    else if ((c == ']' || c == '}') && depth) depth--;
  }
  yyjson_read_err parse = {0};
  yyjson_doc *doc = yyjson_read_opts((char *)input.data, input.len, YYJSON_READ_NUMBER_AS_RAW, &st_allocator, &parse);
  if (!doc) return st_fail(error, parse.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION ? DML_SERVICE_RESOURCE_ERROR : DML_SERVICE_INVALID_ARGUMENT);
  st_writer w = {.maximum = options->max_output, .target = backend != NULL};
  yyjson_val *root = yyjson_doc_get_root(doc);
  if (backend && !st_schema(*backend, root)) w.code = DML_SERVICE_INVALID_ARGUMENT;
  else st_value(&w, root, 0);
  yyjson_doc_free(doc);
  if (!w.code && options->require_canonical && (input.len != w.len || memcmp(input.data, w.data, w.len))) w.code = DML_SERVICE_INVALID_ARGUMENT;
  if (w.code) { free(w.data); return st_fail(error, w.code); }
  *out = (dml_buffer){w.data, w.len}; return DML_SERVICE_OK;
}
dml_service_code dml_structured_canonicalize(dml_bytes input,
    const dml_structured_options *options, dml_buffer *out, dml_service_error *error) {
  return st_run(input, options, NULL, out, error);
}
dml_service_code dml_structured_target(dml_bytes backend, dml_bytes input,
    bool require_canonical, dml_buffer *out, dml_service_error *error) {
  dml_structured_options options = {DML_STRUCTURED_TARGET_MAX_SIZE, DML_STRUCTURED_TARGET_MAX_SIZE, require_canonical};
  return st_run(input, &options, &backend, out, error);
}

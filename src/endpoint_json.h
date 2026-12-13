/* Private parser instance and checked helpers, never installed. */
#include "dml/endpoint.h"
#include "service_internal.h"
#include <stdlib.h>
#include <string.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define yyjson_api static
#define YYJSON_DISABLE_INCR_READER 1
#include "../vendor/yyjson/yyjson.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#ifdef DML_ENDPOINT_TEST_ALLOCATOR
extern void *dml_endpoint_test_malloc(size_t);
extern void *dml_endpoint_test_realloc(void *, size_t);
#define ep_raw_malloc dml_endpoint_test_malloc
#define ep_raw_realloc dml_endpoint_test_realloc
#else
#define ep_raw_malloc malloc
#define ep_raw_realloc realloc
#endif
static _Thread_local bool ep_allocation_failed;
static inline void *ep_malloc(size_t n) {
  void *p = ep_raw_malloc(n);
  if (!p && n)
    ep_allocation_failed = true;
  return p;
}
static inline void *ep_realloc(void *p, size_t n) {
  void *next = ep_raw_realloc(p, n);
  if (!next && n)
    ep_allocation_failed = true;
  return next;
}
static inline void *ep_alloc(void *ctx, size_t n) {
  (void)ctx;
  return ep_malloc(n);
}
static inline void *ep_resize(void *ctx, void *p, size_t old, size_t n) {
  (void)ctx;
  (void)old;
  return ep_realloc(p, n);
}
static inline void ep_free(void *ctx, void *p) {
  (void)ctx;
  free(p);
}
static const yyjson_alc ep_allocator = {ep_alloc, ep_resize, ep_free, NULL};
static inline bool ep_overlap(const void *a, size_t an, const void *b, size_t bn) {
  if (!a || !b || !an || !bn)
    return false;
  uintptr_t x = (uintptr_t)a, y = (uintptr_t)b;
  return x <= y ? y - x < an : x - y < bn;
}
static inline dml_service_code ep_fail(dml_service_error *e, dml_service_code code,
                                const char *detail) {
  return dml_service_fail(
      e, code, code == DML_SERVICE_RESOURCE_ERROR ? DML_OUT_OF_MEMORY : DML_OK,
      0, "endpoint", detail);
}
static inline bool ep_text(yyjson_val *v) {
  return yyjson_is_str(v) && !memchr(yyjson_get_str(v), 0, yyjson_get_len(v));
}
static inline bool ep_eq(yyjson_val *v, const char *s) {
  return yyjson_is_str(v) && yyjson_get_len(v) == strlen(s) &&
         !memcmp(yyjson_get_str(v), s, strlen(s));
}
static inline bool ep_fields(yyjson_val *v, const char *const *keys, size_t n) {
  if (!yyjson_is_obj(v) || yyjson_obj_size(v) != n)
    return false;
  for (size_t i = 0; i < n; ++i)
    if (!yyjson_obj_get(v, keys[i]))
      return false;
  return true;
}
#define EF(v, ...)                                                             \
  ep_fields((v), (const char *const[]){__VA_ARGS__},                           \
            sizeof((const char *const[]){__VA_ARGS__}) / sizeof(char *))
#define GET(v, k) yyjson_obj_get((v), (k))
static inline bool ep_hex(yyjson_val *v, size_t n) {
  if (!yyjson_is_str(v) || yyjson_get_len(v) != n)
    return false;
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < n; ++i)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return false;
  return true;
}
static inline bool ep_identity(yyjson_val *v) {
  if (ep_hex(v, 64))
    return true;
  if (!ep_text(v))
    return false;
  const char *s = yyjson_get_str(v);
  size_t n = yyjson_get_len(v), prefix;
  if (n == 70 && !memcmp(s, "posix:", 6))
    prefix = 6;
  else if (n == 72 && !memcmp(s, "windows:", 8))
    prefix = 8;
  else
    return false;
  for (size_t i = prefix; i < n; ++i)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return false;
  return true;
}
static inline dml_bytes ep_bytes(yyjson_val *v) {
  return (dml_bytes){(const uint8_t *)yyjson_get_str(v), yyjson_get_len(v)};
}
static inline bool ep_name(yyjson_val *v) {
  return ep_text(v) && dml_name_validate(ep_bytes(v), NULL) == DML_OK;
}
static inline bool ep_uint(yyjson_val *v, uint64_t *out) {
  if (!yyjson_is_raw(v))
    return false;
  const char *s = yyjson_get_raw(v);
  size_t n = yyjson_get_len(v);
  uint64_t value = 0;
  if (!n)
    return false;
  for (size_t i = 0; i < n; ++i) {
    if (s[i] < '0' || s[i] > '9' ||
        value > (UINT64_MAX - (unsigned)(s[i] - '0')) / 10)
      return false;
    value = value * 10 + (unsigned)(s[i] - '0');
  }
  if (out)
    *out = value;
  return true;
}
static inline bool ep_number(yyjson_val *v, uint64_t expected) {
  uint64_t n;
  return ep_uint(v, &n) && n == expected;
}
static inline bool ep_kind(yyjson_val *v) {
  return ep_eq(v, "pieces") || ep_eq(v, "manifests");
}
static inline bool ep_size(yyjson_val *kind, yyjson_val *v, bool optional) {
  uint64_t n;
  return (optional && yyjson_is_null(v)) ||
         (ep_kind(kind) && ep_uint(v, &n) && n > 0 &&
          n <= (ep_eq(kind, "pieces") ? (UINT64_C(16) << 20) + 24
                                      : UINT64_C(2) << 30));
}
static inline dml_service_code ep_parse(dml_bytes input, size_t maximum,
                                 yyjson_doc **out, dml_service_error *error) {
  if (!input.data || !input.len ||
      ep_overlap(input.data, input.len, error, sizeof(*error)))
    return DML_SERVICE_INVALID_ARGUMENT;
  dml_buffer canonical = {0};
  dml_structured_options options = {maximum, maximum, true};
  dml_service_code code =
      dml_structured_canonicalize(input, &options, &canonical, error);
  if (code)
    return code;
  yyjson_read_err parse_error;
  *out =
      yyjson_read_opts((char *)canonical.data, canonical.len,
                       YYJSON_READ_NUMBER_AS_RAW, &ep_allocator, &parse_error);
  dml_buffer_free(&canonical);
  return *out ? DML_SERVICE_OK
              : ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "JSON allocation");
}
static inline dml_service_code ep_encode(yyjson_mut_val *v, size_t maximum,
                                  dml_buffer *out, dml_service_error *error) {
  size_t n = 0;
  yyjson_write_err write_error;
  char *s = yyjson_mut_val_write_opts(v, 0, &ep_allocator, &n, &write_error);
  if (!s)
    return ep_fail(error, DML_SERVICE_RESOURCE_ERROR, "JSON allocation");
  dml_structured_options options = {maximum, maximum, false};
  dml_service_code code = dml_structured_canonicalize(
      (dml_bytes){(uint8_t *)s, n}, &options, out, error);
  free(s);
  return code;
}
static inline void ep_unhex(yyjson_val *v, uint8_t *out) {
  const char *s = yyjson_get_str(v);
  for (size_t i = 0; i < yyjson_get_len(v) / 2; ++i) {
    unsigned a =
        (unsigned)(s[i * 2] <= '9' ? s[i * 2] - '0' : s[i * 2] - 'a' + 10);
    unsigned b = (unsigned)(s[i * 2 + 1] <= '9' ? s[i * 2 + 1] - '0'
                                                : s[i * 2 + 1] - 'a' + 10);
    out[i] = (uint8_t)((a << 4) | b);
  }
}
static inline yyjson_mut_val *ep_hex_value(yyjson_mut_doc *doc, const uint8_t *bytes,
                                    size_t n) {
  char hex[513];
  if (n > 256)
    return NULL;
  for (size_t i = 0; i < n; ++i) {
    hex[i * 2] = "0123456789abcdef"[bytes[i] >> 4];
    hex[i * 2 + 1] = "0123456789abcdef"[bytes[i] & 15];
  }
  return yyjson_mut_strncpy(doc, hex, n * 2);
}
static inline bool ep_put(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key,
                   yyjson_mut_val *value) {
  yyjson_mut_val *name = value ? yyjson_mut_str(doc, key) : NULL;
  return name && yyjson_mut_obj_add(obj, name, value);
}

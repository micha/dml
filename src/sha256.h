#ifndef DML_SHA256_H
#define DML_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define DML_SHA256_SIZE 32u

typedef struct {
  uint32_t state[8];
  uint64_t bytes;
  uint8_t block[64];
  size_t used;
} dml_sha256_context;

void dml_sha256_init(dml_sha256_context *context);
void dml_sha256_update(dml_sha256_context *context, const uint8_t *data, size_t len);
void dml_sha256_final(dml_sha256_context *context, uint8_t out[DML_SHA256_SIZE]);

/* Hash a transfer payload, without allocating. */
void dml_sha256(const uint8_t *data, size_t len, uint8_t out[DML_SHA256_SIZE]);

#endif

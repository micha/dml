#ifndef DML_SHA256_H
#define DML_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define DML_SHA256_SIZE 32u

/* Hash a bounded transfer payload, without allocating. */
void dml_sha256(const uint8_t *data, size_t len, uint8_t out[DML_SHA256_SIZE]);

#endif

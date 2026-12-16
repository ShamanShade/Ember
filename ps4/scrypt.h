#pragma once
#include <stddef.h>
#include <stdint.h>
/* 0 on success, -1 if out of memory. N must be a power of two. */
int scrypt_hash(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t slen,
                uint64_t N, int r, uint8_t *out, size_t outlen);

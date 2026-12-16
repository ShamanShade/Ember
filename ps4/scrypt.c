/* scrypt (RFC 7914) with SHA-256, so the PS4 server checks the same password hashes as
   server.py (hashlib.scrypt n=2**14, r=8, p=1, dklen=32). Plain C, no dependencies. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "scrypt.h"

typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t n; } sha256_ctx;

static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64], a, b, d, e, f, g, h, cc, t1, t2;
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx *c) {
    static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(c->h, iv, sizeof iv); c->len = 0; c->n = 0;
}

static void sha256_update(sha256_ctx *c, const uint8_t *p, size_t len) {
    c->len += len;
    while (len) {
        size_t take = 64 - c->n < len ? 64 - c->n : len;
        memcpy(c->buf + c->n, p, take); c->n += take; p += take; len -= take;
        if (c->n == 64) { sha256_block(c, c->buf); c->n = 0; }
    }
}

static void sha256_final(sha256_ctx *c, uint8_t out[32]) {
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, zero = 0, lenb[8];
    sha256_update(c, &pad, 1);
    while (c->n != 56) sha256_update(c, &zero, 1);
    for (int i = 0; i < 8; i++) lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) { out[4*i] = c->h[i] >> 24; out[4*i+1] = c->h[i] >> 16; out[4*i+2] = c->h[i] >> 8; out[4*i+3] = c->h[i]; }
}

static void hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *m1, size_t l1,
                        const uint8_t *m2, size_t l2, uint8_t out[32]) {
    uint8_t k[64] = {0}, ipad[64], opad[64], inner[32];
    sha256_ctx c;
    if (klen > 64) { sha256_init(&c); sha256_update(&c, key, klen); sha256_final(&c, k); }
    else memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    sha256_init(&c); sha256_update(&c, ipad, 64); sha256_update(&c, m1, l1); if (l2) sha256_update(&c, m2, l2); sha256_final(&c, inner);
    sha256_init(&c); sha256_update(&c, opad, 64); sha256_update(&c, inner, 32); sha256_final(&c, out);
}

static void pbkdf2_sha256(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t slen, uint8_t *out, size_t outlen) {
    uint8_t *tmp = malloc(slen + 4);
    for (uint32_t i = 1; outlen; i++) {
        uint8_t u[32];
        memcpy(tmp, salt, slen); tmp[slen] = i >> 24; tmp[slen+1] = i >> 16; tmp[slen+2] = i >> 8; tmp[slen+3] = i;
        hmac_sha256(pw, pwlen, tmp, slen + 4, NULL, 0, u);
        size_t take = outlen < 32 ? outlen : 32;
        memcpy(out, u, take); out += take; outlen -= take;
    }
    free(tmp);
}

#define R(a, b) (((a) << (b)) | ((a) >> (32 - (b))))
static void salsa8(uint32_t B[16]) {
    uint32_t x[16];
    memcpy(x, B, 64);
    for (int i = 0; i < 8; i += 2) {
        x[ 4] ^= R(x[ 0]+x[12], 7);  x[ 8] ^= R(x[ 4]+x[ 0], 9);  x[12] ^= R(x[ 8]+x[ 4],13);  x[ 0] ^= R(x[12]+x[ 8],18);
        x[ 9] ^= R(x[ 5]+x[ 1], 7);  x[13] ^= R(x[ 9]+x[ 5], 9);  x[ 1] ^= R(x[13]+x[ 9],13);  x[ 5] ^= R(x[ 1]+x[13],18);
        x[14] ^= R(x[10]+x[ 6], 7);  x[ 2] ^= R(x[14]+x[10], 9);  x[ 6] ^= R(x[ 2]+x[14],13);  x[10] ^= R(x[ 6]+x[ 2],18);
        x[ 3] ^= R(x[15]+x[11], 7);  x[ 7] ^= R(x[ 3]+x[15], 9);  x[11] ^= R(x[ 7]+x[ 3],13);  x[15] ^= R(x[11]+x[ 7],18);
        x[ 1] ^= R(x[ 0]+x[ 3], 7);  x[ 2] ^= R(x[ 1]+x[ 0], 9);  x[ 3] ^= R(x[ 2]+x[ 1],13);  x[ 0] ^= R(x[ 3]+x[ 2],18);
        x[ 6] ^= R(x[ 5]+x[ 4], 7);  x[ 7] ^= R(x[ 6]+x[ 5], 9);  x[ 4] ^= R(x[ 7]+x[ 6],13);  x[ 5] ^= R(x[ 4]+x[ 7],18);
        x[11] ^= R(x[10]+x[ 9], 7);  x[ 8] ^= R(x[11]+x[10], 9);  x[ 9] ^= R(x[ 8]+x[11],13);  x[10] ^= R(x[ 9]+x[ 8],18);
        x[12] ^= R(x[15]+x[14], 7);  x[13] ^= R(x[12]+x[15], 9);  x[14] ^= R(x[13]+x[12],13);  x[15] ^= R(x[14]+x[13],18);
    }
    for (int i = 0; i < 16; i++) B[i] += x[i];
}

static void blockmix(const uint32_t *B, uint32_t *Y, int r) {
    uint32_t X[16];
    memcpy(X, &B[(2 * r - 1) * 16], 64);
    for (int i = 0; i < 2 * r; i++) {
        for (int j = 0; j < 16; j++) X[j] ^= B[i * 16 + j];
        salsa8(X);
        memcpy(&Y[((i & 1) * r + i / 2) * 16], X, 64);   /* evens first, then odds */
    }
}

int scrypt_hash(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t slen,
                uint64_t N, int r, uint8_t *out, size_t outlen) {
    size_t words = 32 * (size_t)r;                       /* 128*r bytes per block */
    uint8_t *B = malloc(128 * (size_t)r);
    uint32_t *X = malloc(words * 4), *Y = malloc(words * 4), *V = malloc(words * 4 * N);
    if (!B || !X || !Y || !V) { free(B); free(X); free(Y); free(V); return -1; }
    pbkdf2_sha256(pw, pwlen, salt, slen, B, 128 * (size_t)r);
    for (size_t i = 0; i < words; i++)
        X[i] = (uint32_t)B[4*i] | (uint32_t)B[4*i+1] << 8 | (uint32_t)B[4*i+2] << 16 | (uint32_t)B[4*i+3] << 24;
    for (uint64_t i = 0; i < N; i++) { memcpy(&V[i * words], X, words * 4); blockmix(X, Y, r); memcpy(X, Y, words * 4); }
    for (uint64_t i = 0; i < N; i++) {
        uint64_t j = X[(2 * r - 1) * 16] & (N - 1);
        for (size_t k = 0; k < words; k++) X[k] ^= V[j * words + k];
        blockmix(X, Y, r); memcpy(X, Y, words * 4);
    }
    for (size_t i = 0; i < words; i++) { B[4*i] = X[i]; B[4*i+1] = X[i] >> 8; B[4*i+2] = X[i] >> 16; B[4*i+3] = X[i] >> 24; }
    pbkdf2_sha256(pw, pwlen, B, 128 * (size_t)r, out, outlen);
    free(B); free(X); free(Y); free(V);
    return 0;
}

#ifdef SCRYPT_SELFTEST
#include <stdio.h>
int main(void) {   /* RFC 7914 test vector 1 */
    uint8_t out[64];
    static const uint8_t want[8] = {0x77, 0xd6, 0x57, 0x62, 0x38, 0x65, 0x7b, 0x20};
    scrypt_hash((const uint8_t *)"", 0, (const uint8_t *)"", 0, 16, 1, out, 64);
    if (memcmp(out, want, 8)) { puts("scrypt FAIL"); return 1; }
    puts("scrypt ok");
    return 0;
}
#endif

/*
 * vlcrypto.h - SHA-256, HMAC-SHA256 and small helpers.
 * Self-contained so the same code runs on the PC DLL, the Xbox plugin and tests.
 */
#ifndef VLCRYPTO_H
#define VLCRYPTO_H

#include "vltypes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VL_SHA256_LEN 32

typedef struct vl_sha256_ctx {
    uint32_t state[8];
    uint32_t bitlen_lo;
    uint32_t bitlen_hi;
    uint8_t  buf[64];
    size_t   buflen;
} vl_sha256_ctx;

void vl_sha256_init(vl_sha256_ctx *c);
void vl_sha256_update(vl_sha256_ctx *c, const void *data, size_t len);
void vl_sha256_final(vl_sha256_ctx *c, uint8_t out[VL_SHA256_LEN]);
void vl_sha256(const void *data, size_t len, uint8_t out[VL_SHA256_LEN]);

/* HMAC-SHA256 over the concatenation m1 || m2 (m2 may be NULL/0). */
void vl_hmac_sha256(const void *key, size_t keylen,
                    const void *m1, size_t l1,
                    const void *m2, size_t l2,
                    uint8_t out[VL_SHA256_LEN]);

/* Writes 2*len lowercase hex chars plus a terminating NUL. */
void vl_hex_encode(const uint8_t *in, size_t len, char *out);

/* Constant-time comparison; returns 1 if equal. */
int vl_ct_equal(const void *a, const void *b, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* VLCRYPTO_H */

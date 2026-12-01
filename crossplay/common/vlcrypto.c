/*
 * vlcrypto.c - SHA-256 (FIPS 180-4) and HMAC-SHA256 (RFC 2104).
 * Written for portability: no 64-bit arithmetic beyond add/shift, C89 style.
 */
#include <string.h>
#include "vlcrypto.h"

static const uint32_t K256[64] = {
    0x428a2f98UL, 0x71374491UL, 0xb5c0fbcfUL, 0xe9b5dba5UL, 0x3956c25bUL, 0x59f111f1UL, 0x923f82a4UL, 0xab1c5ed5UL,
    0xd807aa98UL, 0x12835b01UL, 0x243185beUL, 0x550c7dc3UL, 0x72be5d74UL, 0x80deb1feUL, 0x9bdc06a7UL, 0xc19bf174UL,
    0xe49b69c1UL, 0xefbe4786UL, 0x0fc19dc6UL, 0x240ca1ccUL, 0x2de92c6fUL, 0x4a7484aaUL, 0x5cb0a9dcUL, 0x76f988daUL,
    0x983e5152UL, 0xa831c66dUL, 0xb00327c8UL, 0xbf597fc7UL, 0xc6e00bf3UL, 0xd5a79147UL, 0x06ca6351UL, 0x14292967UL,
    0x27b70a85UL, 0x2e1b2138UL, 0x4d2c6dfcUL, 0x53380d13UL, 0x650a7354UL, 0x766a0abbUL, 0x81c2c92eUL, 0x92722c85UL,
    0xa2bfe8a1UL, 0xa81a664bUL, 0xc24b8b70UL, 0xc76c51a3UL, 0xd192e819UL, 0xd6990624UL, 0xf40e3585UL, 0x106aa070UL,
    0x19a4c116UL, 0x1e376c08UL, 0x2748774cUL, 0x34b0bcb5UL, 0x391c0cb3UL, 0x4ed8aa4aUL, 0x5b9cca4fUL, 0x682e6ff3UL,
    0x748f82eeUL, 0x78a5636fUL, 0x84c87814UL, 0x8cc70208UL, 0x90befffaUL, 0xa4506cebUL, 0xbef9a3f7UL, 0xc67178f2UL
};

#define ROTR32(x, n) ((((x) >> (n)) | ((x) << (32 - (n)))) & 0xffffffffUL)

static void sha256_transform(vl_sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64];
    uint32_t a, b, cc, d, e, f, g, h, t1, t2, s0, s1;
    int i;

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (i = 16; i < 64; i++) {
        s0 = ROTR32(w[i - 15], 7) ^ ROTR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        s1 = ROTR32(w[i - 2], 17) ^ ROTR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = (w[i - 16] + s0 + w[i - 7] + s1) & 0xffffffffUL;
    }

    a = c->state[0]; b = c->state[1]; cc = c->state[2]; d = c->state[3];
    e = c->state[4]; f = c->state[5]; g = c->state[6]; h = c->state[7];

    for (i = 0; i < 64; i++) {
        s1 = ROTR32(e, 6) ^ ROTR32(e, 11) ^ ROTR32(e, 25);
        t1 = (h + s1 + ((e & f) ^ (~e & g)) + K256[i] + w[i]) & 0xffffffffUL;
        s0 = ROTR32(a, 2) ^ ROTR32(a, 13) ^ ROTR32(a, 22);
        t2 = (s0 + ((a & b) ^ (a & cc) ^ (b & cc))) & 0xffffffffUL;
        h = g; g = f; f = e;
        e = (d + t1) & 0xffffffffUL;
        d = cc; cc = b; b = a;
        a = (t1 + t2) & 0xffffffffUL;
    }

    c->state[0] = (c->state[0] + a) & 0xffffffffUL;
    c->state[1] = (c->state[1] + b) & 0xffffffffUL;
    c->state[2] = (c->state[2] + cc) & 0xffffffffUL;
    c->state[3] = (c->state[3] + d) & 0xffffffffUL;
    c->state[4] = (c->state[4] + e) & 0xffffffffUL;
    c->state[5] = (c->state[5] + f) & 0xffffffffUL;
    c->state[6] = (c->state[6] + g) & 0xffffffffUL;
    c->state[7] = (c->state[7] + h) & 0xffffffffUL;
}

void vl_sha256_init(vl_sha256_ctx *c)
{
    c->state[0] = 0x6a09e667UL; c->state[1] = 0xbb67ae85UL;
    c->state[2] = 0x3c6ef372UL; c->state[3] = 0xa54ff53aUL;
    c->state[4] = 0x510e527fUL; c->state[5] = 0x9b05688cUL;
    c->state[6] = 0x1f83d9abUL; c->state[7] = 0x5be0cd19UL;
    c->bitlen_lo = 0;
    c->bitlen_hi = 0;
    c->buflen = 0;
}

static void add_bits(vl_sha256_ctx *c, uint32_t nbytes)
{
    uint32_t lo_before = c->bitlen_lo;
    c->bitlen_lo = (c->bitlen_lo + (nbytes << 3)) & 0xffffffffUL;
    c->bitlen_hi += (nbytes >> 29);
    if (c->bitlen_lo < lo_before) {
        c->bitlen_hi++;
    }
}

void vl_sha256_update(vl_sha256_ctx *c, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t take;

    while (len > 0) {
        take = 64 - c->buflen;
        if (take > len) {
            take = len;
        }
        memcpy(c->buf + c->buflen, p, take);
        c->buflen += take;
        p += take;
        len -= take;
        add_bits(c, (uint32_t)take);
        if (c->buflen == 64) {
            sha256_transform(c, c->buf);
            c->buflen = 0;
        }
    }
}

void vl_sha256_final(vl_sha256_ctx *c, uint8_t out[VL_SHA256_LEN])
{
    uint32_t hi = c->bitlen_hi;
    uint32_t lo = c->bitlen_lo;
    int i;

    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 56) {
        while (c->buflen < 64) {
            c->buf[c->buflen++] = 0;
        }
        sha256_transform(c, c->buf);
        c->buflen = 0;
    }
    while (c->buflen < 56) {
        c->buf[c->buflen++] = 0;
    }
    c->buf[56] = (uint8_t)(hi >> 24); c->buf[57] = (uint8_t)(hi >> 16);
    c->buf[58] = (uint8_t)(hi >> 8);  c->buf[59] = (uint8_t)hi;
    c->buf[60] = (uint8_t)(lo >> 24); c->buf[61] = (uint8_t)(lo >> 16);
    c->buf[62] = (uint8_t)(lo >> 8);  c->buf[63] = (uint8_t)lo;
    sha256_transform(c, c->buf);

    for (i = 0; i < 8; i++) {
        out[i * 4]     = (uint8_t)(c->state[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(c->state[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(c->state[i] >> 8);
        out[i * 4 + 3] = (uint8_t)c->state[i];
    }
    memset(c, 0, sizeof(*c));
}

void vl_sha256(const void *data, size_t len, uint8_t out[VL_SHA256_LEN])
{
    vl_sha256_ctx c;
    vl_sha256_init(&c);
    vl_sha256_update(&c, data, len);
    vl_sha256_final(&c, out);
}

void vl_hmac_sha256(const void *key, size_t keylen,
                    const void *m1, size_t l1,
                    const void *m2, size_t l2,
                    uint8_t out[VL_SHA256_LEN])
{
    uint8_t k[64];
    uint8_t pad[64];
    uint8_t inner[VL_SHA256_LEN];
    vl_sha256_ctx c;
    int i;

    memset(k, 0, sizeof(k));
    if (keylen > 64) {
        vl_sha256(key, keylen, k);
    } else if (keylen > 0) {
        memcpy(k, key, keylen);
    }

    for (i = 0; i < 64; i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x36);
    }
    vl_sha256_init(&c);
    vl_sha256_update(&c, pad, 64);
    if (m1 && l1) {
        vl_sha256_update(&c, m1, l1);
    }
    if (m2 && l2) {
        vl_sha256_update(&c, m2, l2);
    }
    vl_sha256_final(&c, inner);

    for (i = 0; i < 64; i++) {
        pad[i] = (uint8_t)(k[i] ^ 0x5c);
    }
    vl_sha256_init(&c);
    vl_sha256_update(&c, pad, 64);
    vl_sha256_update(&c, inner, VL_SHA256_LEN);
    vl_sha256_final(&c, out);

    memset(k, 0, sizeof(k));
    memset(pad, 0, sizeof(pad));
    memset(inner, 0, sizeof(inner));
}

void vl_hex_encode(const uint8_t *in, size_t len, char *out)
{
    static const char digits[] = "0123456789abcdef";
    size_t i;
    for (i = 0; i < len; i++) {
        out[i * 2] = digits[(in[i] >> 4) & 0xf];
        out[i * 2 + 1] = digits[in[i] & 0xf];
    }
    out[len * 2] = '\0';
}

int vl_ct_equal(const void *a, const void *b, size_t len)
{
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    uint8_t diff = 0;
    size_t i;
    for (i = 0; i < len; i++) {
        diff |= (uint8_t)(x[i] ^ y[i]);
    }
    return diff == 0;
}

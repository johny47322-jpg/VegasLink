/* bdisc.c - Demonware bdDiscovery codec. See bdisc.h. */
#include "bdisc.h"

#include <string.h>

uint64_t bdisc_read_bits(const uint8_t *buf, int len, int pos, int n) {
    uint64_t v = 0;
    int i;
    for (i = 0; i < n; i++) {
        int bit = pos + i;
        if ((bit >> 3) >= len) {
            break;
        }
        if (buf[bit >> 3] & (1u << (bit & 7))) {
            v |= (uint64_t)1 << i;
        }
    }
    return v;
}

static void put_bits(uint8_t *buf, int pos, uint64_t v, int n) {
    int i;
    for (i = 0; i < n; i++) {
        int bit = pos + i;
        if ((v >> i) & 1) {
            buf[bit >> 3] |= (uint8_t)(1u << (bit & 7));
        }
    }
}

int bdisc_build_request(uint8_t *out, int cap, uint64_t nonce, uint32_t game_id) {
    if (cap < BDISC_REQUEST_BYTES) {
        return 0;
    }
    memset(out, 0, BDISC_REQUEST_BYTES);
    /* bit 0: header (type checking off) = 0 */
    put_bits(out, 1, BDISC_REQUEST, 8);
    put_bits(out, 9, nonce, 64);
    put_bits(out, 73, game_id, 32);
    return BDISC_REQUEST_BYTES;
}

int bdisc_parse(const uint8_t *buf, int len, uint64_t *nonce, uint32_t *game_id) {
    int type;
    if (nonce) {
        *nonce = 0;
    }
    if (game_id) {
        *game_id = 0;
    }
    if (len < 10 || (buf[0] & 1) != 0) {
        return 0; /* need header + type + nonce; header bit must be 0 */
    }
    type = (int)bdisc_read_bits(buf, len, 1, 8);
    if (type == BDISC_REQUEST && len == BDISC_REQUEST_BYTES) {
        if (nonce) {
            *nonce = bdisc_read_bits(buf, len, 9, 64);
        }
        if (game_id) {
            *game_id = (uint32_t)bdisc_read_bits(buf, len, 73, 32);
        }
        return BDISC_REQUEST;
    }
    if (type == BDISC_REPLY && len > 10) {
        if (nonce) {
            *nonce = bdisc_read_bits(buf, len, 9, 64);
        }
        return BDISC_REPLY;
    }
    return 0;
}

int bdisc_reply_payload(const uint8_t *buf, int len, uint8_t *out, int cap) {
    int total_bits = len * 8 - BDISC_PAYLOAD_BIT;
    int nbytes = (total_bits + 7) / 8;
    int i;
    if (total_bits <= 0) {
        return 0;
    }
    if (nbytes > cap) {
        nbytes = cap;
    }
    for (i = 0; i < nbytes; i++) {
        out[i] = (uint8_t)bdisc_read_bits(buf, len, BDISC_PAYLOAD_BIT + 8 * i, 8);
    }
    return nbytes;
}

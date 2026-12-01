/* xbx_filter - see xbx_filter.h */
#include "xbx_filter.h"

#include <string.h>

void xbx_filter_reset_peer(xbx_filter *f, int peer, uint32_t now_ms) {
    xbxf_peer *p;
    if (!f || peer < 0 || peer >= XBXF_MAX_PEERS) {
        return;
    }
    p = &f->peers[peer];
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->pkt_milli = (uint64_t)XBXF_PKT_BURST * 1000u;
    p->byte_milli = (uint64_t)XBXF_BYTE_BURST * 1000u;
    p->last_ms = now_ms;
    p->window_ms = now_ms;
}

/* The packet's shape, for the port it's for (0: fine). */
static int shape(uint16_t port, const uint8_t *d, int len) {
    if (len < 1 || len > XBXF_MAX_LEN) {
        return XBXF_SIZE;
    }
    switch (port) {
    case XBXF_PORT_GAME:
        return d[len - 1] ? 0 : XBXF_SHAPE;
    case XBXF_PORT_AGORA:
        return len >= 2 && (int)((uint32_t)d[0] << 8 | d[1]) <= len - 2 ? 0 : XBXF_SHAPE;
    case XBXF_PORT_DISCOVERY:
        return len <= XBXF_DISCOVERY_MAX ? 0 : XBXF_SIZE;
    default:
        return 0;   /* (another port the game has bound: the size check alone) */
    }
}

static int count(xbx_filter *f, xbxf_peer *p, int verdict) {
    p->dropped[verdict]++;
    f->total[verdict]++;
    return verdict;
}

int xbx_filter_check(xbx_filter *f, int peer, uint32_t now_ms, uint16_t port, const uint8_t *data, int len,
                     int *newly_blocked) {
    xbxf_peer *p;
    uint32_t elapsed;
    int v;

    if (newly_blocked) {
        *newly_blocked = 0;
    }
    if (!f || peer < 0 || peer >= XBXF_MAX_PEERS || (!data && len > 0)) {
        if (f) {
            f->total[XBXF_SHAPE]++;
        }
        return XBXF_SHAPE;
    }
    p = &f->peers[peer];
    if (!p->used) {
        xbx_filter_reset_peer(f, peer, now_ms);
    }
    if (p->blocked) {
        if ((int32_t)(now_ms - p->blocked_until) < 0) {
            return count(f, p, XBXF_BLOCKED);
        }
        p->blocked = 0;                                   /* (served its time: a fresh start) */
        p->bad = p->flood = 0;
        p->window_ms = now_ms;
    }
    if (now_ms - p->window_ms >= XBXF_WINDOW_MS) {
        p->window_ms = now_ms;
        p->bad = p->flood = 0;
    }

    /* refill the buckets (a long idle refills them whole) */
    elapsed = now_ms - p->last_ms;
    if (elapsed > XBXF_WINDOW_MS) {
        elapsed = XBXF_WINDOW_MS;
    }
    p->last_ms = now_ms;
    p->pkt_milli += (uint64_t)elapsed * XBXF_PKTS_PER_S;
    if (p->pkt_milli > (uint64_t)XBXF_PKT_BURST * 1000u) {
        p->pkt_milli = (uint64_t)XBXF_PKT_BURST * 1000u;
    }
    p->byte_milli += (uint64_t)elapsed * XBXF_BYTES_PER_S;
    if (p->byte_milli > (uint64_t)XBXF_BYTE_BURST * 1000u) {
        p->byte_milli = (uint64_t)XBXF_BYTE_BURST * 1000u;
    }

    v = shape(port, data, len);
    if (v) {
        if (++p->bad >= XBXF_BAD_LIMIT) {
            goto block;
        }
        return count(f, p, v);
    }
    if (p->pkt_milli < 1000u || p->byte_milli < (uint64_t)len * 1000u) {
        if (++p->flood >= XBXF_FLOOD_LIMIT) {
            v = XBXF_FLOOD;
            goto block;
        }
        return count(f, p, XBXF_FLOOD);
    }
    p->pkt_milli -= 1000u;
    p->byte_milli -= (uint64_t)len * 1000u;
    return count(f, p, XBXF_PASS);

block:
    p->blocked = 1;
    p->blocked_until = now_ms + XBXF_BLOCK_MS;
    if (!p->blocked_until) {
        p->blocked_until = 1;
    }
    if (newly_blocked) {
        *newly_blocked = 1;
    }
    count(f, p, v);
    return XBXF_BLOCKED;
}

const char *xbx_filter_reason(int verdict) {
    switch (verdict) {
    case XBXF_PASS:    return "ok";
    case XBXF_SIZE:    return "wrong size";
    case XBXF_SHAPE:   return "malformed";
    case XBXF_FLOOD:   return "flood";
    case XBXF_BLOCKED: return "blocked";
    default:           return "?";
    }
}

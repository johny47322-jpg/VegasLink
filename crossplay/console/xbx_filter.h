/* xbx_filter - the console host's check on every packet a PC sends its game.
 *
 * A PC with the relay's key can sign whatever it likes, and Vegas's 2006 network code was never built for
 * hostile input. Before a PC's packet reaches the game, it must look like something a real Vegas peer could
 * send; anything else is dropped (and counted), and a PC that keeps sending such packets - or floods - is cut
 * off for a while. Rules (from measured traffic: ~35 packets / 1.5 KB a second per PC, 450 bytes at most):
 *   - size: 1..1264 bytes (XNet's largest datagram: no real peer can send more);
 *   - port 1000 (the game's own, Unreal's): the last byte is nonzero - every Unreal packet ends with its
 *     terminating bit;
 *   - port 1020 (Agora, a VDP socket): the game-data length in its first two bytes fits the packet;
 *   - port 45000 (System Link discovery): 128 bytes at most;
 *   - flood: 400 packets and 128 KB a second per PC (bursts of 800 and 256 KB) - ten times the busiest
 *     measured, so a firefight never comes near it;
 *   - a PC with 64 malformed packets, or 4000 flood drops, in 10 seconds is blocked for 5 minutes.
 * Portable C, no allocation; the plugin calls it under its lock. */
#ifndef XBX_FILTER_H
#define XBX_FILTER_H

#include <stdint.h>

#define XBXF_MAX_PEERS      32
#define XBXF_MAX_LEN        1264
#define XBXF_PORT_GAME      1000
#define XBXF_PORT_AGORA     1020
#define XBXF_PORT_DISCOVERY 45000
#define XBXF_DISCOVERY_MAX  128
#define XBXF_PKTS_PER_S     400u
#define XBXF_PKT_BURST      800u
#define XBXF_BYTES_PER_S    (128u * 1024u)
#define XBXF_BYTE_BURST     (256u * 1024u)
#define XBXF_WINDOW_MS      10000u
#define XBXF_BAD_LIMIT      64u
#define XBXF_FLOOD_LIMIT    4000u
#define XBXF_BLOCK_MS       300000u

enum {
    XBXF_PASS = 0,
    XBXF_SIZE,      /* empty, or bigger than any real peer sends */
    XBXF_SHAPE,     /* not shaped as the port's packets are */
    XBXF_FLOOD,     /* over the PC's rate */
    XBXF_BLOCKED,   /* the PC is cut off for now */
    XBXF_VERDICTS
};

typedef struct xbxf_peer {
    int      used;
    uint64_t pkt_milli;     /* packets left in the bucket, x1000 */
    uint64_t byte_milli;    /* bytes left, x1000 */
    uint32_t last_ms;       /* when the buckets were last refilled */
    uint32_t window_ms;     /* start of the current 10 s window */
    uint32_t bad, flood;    /* malformed / flood drops in it */
    uint32_t blocked_until; /* (0: not blocked) */
    int      blocked;
    uint32_t dropped[XBXF_VERDICTS];
} xbxf_peer;

typedef struct xbx_filter {
    xbxf_peer peers[XBXF_MAX_PEERS];
    uint32_t  total[XBXF_VERDICTS];
} xbx_filter;

/* A PC took peer slot `peer` (joined): its counts start over. */
void xbx_filter_reset_peer(xbx_filter *f, int peer, uint32_t now_ms);
/* The verdict on a packet from peer slot `peer` for the game's port `port`: XBXF_PASS lets it through.
 * *newly_blocked (optional) is set to 1 when this packet got the PC blocked. */
int xbx_filter_check(xbx_filter *f, int peer, uint32_t now_ms, uint16_t port, const uint8_t *data, int len,
                     int *newly_blocked);
const char *xbx_filter_reason(int verdict);

#endif

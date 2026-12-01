/*
 * xbx_host.h - console (host) side of VegasLink's crossplay relay protocol.
 *
 * Runs on the RGH Xbox 360 (inside the DashLaunch plugin) and is the mirror of
 * the PC's bridge (port/runtime/bridge.cpp): the relay sits between them. Each
 * PC player is a "virtual peer" keyed by its instance token; the platform layer
 * maps a virtual address (vaddr) to/from the hosted game's system-link peers.
 *
 * Wire format: a 14-byte big-endian header in front of each datagram. See
 * crossplay/README.md.
 *
 * The platform layer (real NetDll hooks on the 360, or the POSIX stand-in used
 * by the tests) must:
 *   - send our datagrams to the relay            -> plat.send_relay
 *   - deliver a relay datagram into the game as a packet from vaddr:src_port
 *                                                -> plat.inject
 *   - hand the game's outgoing packets addressed to a vaddr back to the core
 *                                                -> xbx_host_on_game_send()
 *
 * C89, no allocation, no stdio: compiles with GCC/Clang and the Xbox 360 SDK,
 * as C or C++.
 */
#ifndef XBX_HOST_H
#define XBX_HOST_H

#define XBX_ATTR_MAX 300 /* the session's slots, contexts and properties, bytes (party_attr) */
#define XBX_QOS_MAX 256 /* XNet's QoS data limit (cfgQosDataLimitDiv4 64) */
#include "../common/vltypes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XBX_HEADER_SIZE        14
#define XBX_PROTO              4   /* 4: every datagram signed (xbx_seal) */
#define XBX_FLAG_VDP           0x01
#define XBX_FLAG_CONTROL       0x02
#define XBX_SLOT_SHIFT         4
#define XBX_MAX_PEERS          32
#define XBX_HELLO_INTERVAL_MS  5000

typedef struct xbx_platform {
    void *ctx;
    /* Send a datagram to the relay (its address/socket is the platform's). */
    int (*send_relay)(void *ctx, const void *data, int len);
    /* Deliver a game packet from virtual peer vaddr:src_port to dst_port. */
    int (*inject)(void *ctx, uint32_t vaddr, uint16_t src_port, uint16_t dst_port,
                  const void *data, int len);
    uint32_t (*now_ms)(void *ctx);
    /* Optional: a virtual peer opened (1) or closed (0). */
    void (*peer_event)(void *ctx, uint32_t token, uint32_t vaddr, int opened);
    /* Optional diagnostics. */
    void (*log)(void *ctx, const char *msg);
    /* Optional: current unix time in seconds, for the authenticated hello's ts
     * (0/absent = no clock; the relay then relies on seq alone). */
    uint32_t (*unix_time)(void *ctx);
} xbx_platform;

typedef struct xbx_peer {
    int      used;
    uint32_t token;     /* the PC client's XB instance token */
    uint32_t vaddr;     /* virtual address presented to the hosted game */
    uint32_t last_rx;
} xbx_peer;

typedef struct xbx_host {
    xbx_platform plat;
    uint32_t key_tag;      /* FNV-1a of the shared passphrase (protocol 3) */
    uint8_t  auth[32];     /* the key datagrams are signed with (xbx_auth_key) */
    uint32_t title_id;
    uint32_t host_token;   /* our instance token, written in every header */
    uint8_t  slot;         /* our host slot (0 = home) */
    uint32_t vaddr_base;   /* first virtual peer address (host byte order) */
    uint16_t console_port; /* game's bound port; inject dst_port (0 = mirror) */
    uint16_t max_peers;
    xbx_peer peers[XBX_MAX_PEERS];
    uint32_t last_hello;
    int      hello_sent;
    uint32_t stat_in;
    uint32_t stat_out;
    uint32_t stat_drop;
    char     title_hex[9];
    char     secret[72];   /* host secret (relay --host-secret); "" = no auth */
    char     ina[16];      /* our address as the game sees it, e.g. 192.168.1.50 */
    /* the Xbox Live session the console hosts (XNKID, XNADDR, XNKEY as hex), for PCs to join it
     * (status party_xnkid/party_xnaddr/party_xnkey, joined from the Xbox Live menu); "" = none */
    char     party_kid[17];
    char     party_xnaddr[73];
    char     party_key[33];
    /* the session's QoS reply data (XNetQosListen SET_DATA), hex; "" = none */
    char     party_qos[2 * XBX_QOS_MAX + 1];
    /* its slots, contexts and properties (xbox360/plugin), hex; "" = none */
    char     party_attr[2 * XBX_ATTR_MAX + 1];
    uint32_t seq;          /* hello sequence number (replay protection) */
    /* one end-of-match report in flight (resent until the relay acks it) */
    int      match_pending;
    int      match_tries;
    uint32_t match_last;
    char     match_report[49];
    char     match_body[1200];
    int      match_len;
} xbx_host;

#define XBX_MATCH_RESEND_MS 2000
#define XBX_MATCH_MAX_TRIES 15

/* FNV-1a (32-bit) of the shared passphrase, matching the client/relay. */
uint32_t xbx_key_tag(const void *key, int len);
/* Protocol 4: the header's tag is a signature - the first 4 bytes of HMAC-SHA256, keyed by a key made
 * from the passphrase (xbx_auth_key), over the datagram with the tag zeroed. Whoever sees the traffic
 * can't make datagrams of their own without the passphrase. */
void xbx_auth_key(const char *passphrase, uint8_t out[32]);
void xbx_seal(uint8_t *pkt, int len, const uint8_t auth[32]);
int  xbx_verify(const uint8_t *pkt, int len, const uint8_t auth[32]);

/* 14-byte XB header helpers (big-endian on the wire). */
void xbx_write_header(uint8_t *out, uint8_t flags, uint16_t guest_port,
                      uint32_t token, uint32_t key_tag);
int  xbx_read_header(const uint8_t *buf, int len, uint8_t *proto, uint8_t *flags,
                     uint16_t *guest_port, uint32_t *token, uint32_t *key_tag);

void xbx_host_init(xbx_host *h, const xbx_platform *p, const char *key,
                   uint32_t vaddr_base, uint32_t title_id, uint32_t host_token,
                   uint16_t console_port, uint16_t max_peers);

/* Host authentication: with a secret, every hello carries seq/ts/auth =
 * HMAC-SHA256(secret, "vlhost1|<TOKEN8HEX>|<title>|<ina>|<seq>|<ts>") so only
 * consoles that know it can register as hosts (the bridge_key is public). */
void xbx_host_set_secret(xbx_host *h, const char *secret);
/* The console's own address as the game advertises it (XNADDR ina); published to
 * PCs in the relay's hosts= table so several hosts can share one relay. */
void xbx_host_set_ina(xbx_host *h, const char *dotted);

/* The Xbox Live session this console hosts (from the game's XSessionCreate), sent with every hello so PCs
 * can join it; NULL kid = none. */
void xbx_host_set_party_attr(xbx_host *h, const uint8_t *data, int len);
void xbx_host_set_party_qos(xbx_host *h, const uint8_t *data, int len);
void xbx_host_set_party(xbx_host *h, const uint8_t *kid8, const uint8_t *xnaddr36, const uint8_t *key16);

/* End-of-match report for the leaderboards (the 360's own leaderboards died with
 * Demonware). `fields` are newline-separated lines after the report id:
 *   mode=..\nmap=..\nranked=0|1\nduration=<s>\n
 *   p=<x360|xenia>|<gamertag>|<kills>|<deaths>|<score>|<won 0|1>   (one per player)
 * Sent at once and every XBX_MATCH_RESEND_MS until the relay answers matchack.
 * Returns 0, or -1 if a previous report is still pending / it doesn't fit. */
int  xbx_host_report_match(xbx_host *h, const char *report_id, const char *fields);

/* Call periodically; sends `hello role=host` to the relay every interval. */
void xbx_host_tick(xbx_host *h);

/* Feed every datagram received from the relay. */
void xbx_host_on_relay_packet(xbx_host *h, const uint8_t *data, int len);

/* Call from the console game's send hook. Returns 1 if the datagram was for a
 * virtual (PC) peer and has been forwarded to the relay (the game must NOT send
 * it), 0 if it is an ordinary LAN packet the game should send itself. */
int  xbx_host_on_game_send(xbx_host *h, uint32_t dst_vaddr, uint16_t dst_port,
                           uint16_t src_port, const void *data, int len);

/* The virtual address of the PC whose token this is, opening a peer for it if
 * it has none yet (the game may learn of a PC from its XNADDR before its first
 * packet arrives). Returns 0 if the table is full. */
uint32_t xbx_host_peer_open(xbx_host *h, uint32_t token);

int  xbx_host_peer_for_token(const xbx_host *h, uint32_t token);
int  xbx_host_peer_for_vaddr(const xbx_host *h, uint32_t vaddr);
int  xbx_host_peer_count(const xbx_host *h);

/* Builds the `hello` control body (no header) into out; returns its length.
 * Exposed for tests. */
int  xbx_host_build_hello(const xbx_host *h, char *out, int cap);

#ifdef __cplusplus
}
#endif

#endif /* XBX_HOST_H */

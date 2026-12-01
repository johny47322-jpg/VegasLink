/*
 * xbr_core.h - crossplay relay core in C (no sockets): VegasLink's relay protocol
 * (crossplay/README.md):
 *
 *   client game, slot s>0 -> host s; slot 0 -> the client's home host, except
 *       discovery requests (Vegas bdDiscovery 0x1A / IW getinfo) which fan out to
 *       every host so a PC's browser lists all lobbies behind the relay
 *   host game   -> the client named by the header token, framed with host slot
 *   hello       -> status / reject (key, title, full, hostauth, hostfull)
 *
 * Several hosts (protocol 3): each registered host gets slot 1..15; clients are
 * homed on the least-loaded host and told `hosts=<slot>:<ina>,...` + `home=`.
 *
 * Host authentication (our extension): with a host secret set, a host hello must
 * carry seq/ts/auth = hex HMAC-SHA256(secret,
 *   "vlhost1|<TOKEN8HEX>|<title>|<ina>|<seq>|<ts>"), seq increasing per token,
 * ts (if non-zero) within 5 minutes. Game datagrams are rate limited per
 * endpoint (token bucket).
 *
 * Every datagram is also reported to the capture hook as one decoded line.
 */
#ifndef XBR_CORE_H
#define XBR_CORE_H

#include "../common/vltypes.h"

#ifdef __cplusplus
extern "C" {
#endif

#define XBR_RELAY_BUILD       17   /* the client's kMinRelayBuild for protocol 3 */
#define XBR_MAX_CLIENTS       32
#define XBR_MAX_SLOTS         15
#define XBR_MAX_PORTS         8
#define XBR_HOST_TIMEOUT_MS   20000u
#define XBR_CLIENT_TIMEOUT_MS 30000u
#define XBR_HOST_TS_SKEW      300

typedef struct xbr_addr {
    uint32_t ip;    /* network byte order */
    uint16_t port;  /* network byte order */
} xbr_addr;

typedef struct xbr_bucket {
    uint32_t milli;  /* tokens x 1000 */
    uint32_t last;   /* ms */
} xbr_bucket;

typedef struct xbr_client {
    int        used;
    uint32_t   token;
    char       title[16];
    int        has_ctrl;
    xbr_addr   ctrl;
    int        nports;
    uint16_t   gp[XBR_MAX_PORTS];
    xbr_addr   gp_addr[XBR_MAX_PORTS];
    int        home;   /* host slot, 0 = none */
    uint32_t   last;
    xbr_bucket bucket;
} xbr_client;

typedef struct xbr_host {
    int        used;
    uint32_t   token;
    char       title[16];
    char       ina[16];   /* the host's address as the game sees it (XNADDR ina) */
    /* its Xbox Live session (hex), passed to its PCs in status for the fake-Live join; "" = none */
    char       party_kid[17];
    char       party_xnaddr[73];
    char       party_key[33];
    char       party_qos[513];
    char       party_attr[601];
    xbr_addr   ctrl;
    int        has_game;
    xbr_addr   game;
    uint32_t   last;
    uint32_t   last_seq;
    xbr_bucket bucket;
} xbr_host;

typedef void (*xbr_send_fn)(void *ctx, const uint8_t *data, int len, xbr_addr to);
/* A host's end-of-match report, already as the rank server's /api/matches JSON. */
typedef void (*xbr_match_fn)(void *ctx, const char *report_id, const char *json);
#define XBR_RECENT_REPORTS 32
typedef void (*xbr_log_fn)(void *ctx, const char *line);
typedef uint32_t (*xbr_now_fn)(void *ctx);

typedef struct xbr_core {
    uint32_t    key_tag;
    uint8_t     auth[32];       /* the key datagrams are signed with (xbx_auth_key) */
    uint8_t     cookie_key[32];
    int         no_cookies;     /* (tests: a client's status without the cookie round) */ /* for the address cookies that a client's status waits on */
    int         max_players;
    xbr_host    hosts[XBR_MAX_SLOTS + 1];  /* index = slot; [0] unused */
    xbr_client  clients[XBR_MAX_CLIENTS];
    char        host_secret[72];
    uint32_t    rate;   /* datagrams/s per endpoint */
    uint32_t    burst;
    xbr_send_fn send;
    xbr_log_fn  log;      /* events (joins, rejects, timeouts) */
    xbr_log_fn  capture;  /* one decoded line per datagram (optional) */
    xbr_now_fn  now;      /* monotonic ms */
    xbr_now_fn  wall;     /* unix seconds (optional; needed for ts checks) */
    void       *ctx;
    uint32_t    stat_in, stat_fwd, stat_drop;
    xbr_match_fn on_match;
    char         recent[XBR_RECENT_REPORTS][64];  /* report ids already handed on */
    int          recent_next;
} xbr_core;

/* Leaderboards: a registered host may send
 *   match / report=<id> / mode= / map= / ranked=0|1 / duration=<s> /
 *   p=<x360|xenia>|<gamertag>|<kills>|<deaths>|<score>|<won>  (one per player)
 * The relay acks `matchack report=<id>` and calls on_match once per report id. */
void xbr_set_match_handler(xbr_core *c, xbr_match_fn fn);

void xbr_init(xbr_core *c, const char *key, int max_players, xbr_send_fn send,
              xbr_log_fn log, xbr_log_fn capture, xbr_now_fn now, void *ctx);
void xbr_set_host_secret(xbr_core *c, const char *secret);  /* NULL/"" = off */
void xbr_set_rate(xbr_core *c, uint32_t per_second, uint32_t burst);
void xbr_set_wallclock(xbr_core *c, xbr_now_fn unix_seconds);

void xbr_handle(xbr_core *c, const uint8_t *data, int len, xbr_addr from);
void xbr_sweep(xbr_core *c);

int  xbr_client_count(const xbr_core *c);
int  xbr_host_count(const xbr_core *c);

/* "vlhost1|..." MAC for a host hello, as 64 lowercase hex chars + NUL. Shared
 * with the console core so both ends compute it the same way. */
void xbr_host_mac(const char *secret, uint32_t token, const char *title, const char *ina,
                  uint32_t seq, uint32_t ts, char out[65]);

/* Formats addr as "a.b.c.d:port" into out (>= 22 bytes). */
void xbr_addr_str(xbr_addr a, char *out);

#ifdef __cplusplus
}
#endif

#endif /* XBR_CORE_H */

/*
 * vlrelay_main.c - vegaslink_relay: the crossplay relay + Vegas discovery tools,
 * one small program for Windows and Linux.
 *
 *   vegaslink_relay [relay] [--port 31000] [--key vegaslink] [--max 16]
 *        the crossplay relay (crossplay/README.md), with a decoded capture
 *        of every datagram in vegaslink_relay.log.
 *   vegaslink_relay listen [--port 45000]
 *        Sniff System Link discovery broadcasts (Demonware bdDiscovery) and
 *        decode them: shows the game id the running game uses.
 *   vegaslink_relay query <ip|me> <game_id_hex> [--port 45000] [--wait 4]
 *        Send a discovery request to a host and dump its reply (the Vegas
 *        bdGameInfo bytes) -- the format a host-address parser needs.
 *
 * Everything is also appended to vegaslink_relay.log in the current folder.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../common/vlsock.h"
#include "bdisc.h"
#include "xbr_core.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#define VERSION "0.4.0"
#define LOG_FILE "vegaslink_relay.log"

static FILE *g_log;
static vl_socket_t g_sock = VL_INVALID_SOCKET;

static void out(const char *fmt, ...) {
    char line[2048], stamp[16];
    va_list ap;
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", tm);
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("%s  %s\n", stamp, line);
    fflush(stdout);
    if (g_log) {
        fprintf(g_log, "%s  %s\n", stamp, line);
        fflush(g_log);
    }
}

/* ---- sockets ---------------------------------------------------------- */

static int net_init(void) {
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return 1;
#endif
}

static vl_socket_t udp_bind(uint16_t port, int reuse, int broadcast) {
    struct sockaddr_in a;
    int one = 1;
    vl_socket_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == VL_INVALID_SOCKET) {
        return s;
    }
    if (reuse) {
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    }
    if (broadcast) {
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof(one));
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        vl_closesocket(s);
        return VL_INVALID_SOCKET;
    }
    vl_disable_udp_connreset(s);
    return s;
}

/* Waits up to ms for one datagram. Returns its length, 0 on timeout, <0 error. */
static int recv_wait(vl_socket_t s, uint8_t *buf, int cap, struct sockaddr_in *from, int ms) {
    fd_set rf;
    struct timeval tv;
    vl_socklen_t fl = sizeof(*from);
    int r;
    FD_ZERO(&rf);
    FD_SET(s, &rf);
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    r = select((int)s + 1, &rf, NULL, NULL, &tv);
    if (r <= 0) {
        return r;
    }
    return (int)recvfrom(s, (char *)buf, cap, 0, (struct sockaddr *)from, &fl);
}

/* The PC's primary LAN address (no packet is sent by a UDP connect). */
static void primary_ip(char *out, int cap) {
    struct sockaddr_in a, me;
    vl_socklen_t ml = sizeof(me);
    vl_socket_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    strncpy(out, "<your PC's IP>", (size_t)cap - 1);
    out[cap - 1] = '\0';
    if (s == VL_INVALID_SOCKET) {
        return;
    }
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(53);
    a.sin_addr.s_addr = inet_addr("8.8.8.8");
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 &&
        getsockname(s, (struct sockaddr *)&me, &ml) == 0 && me.sin_addr.s_addr != 0) {
        strncpy(out, inet_ntoa(me.sin_addr), (size_t)cap - 1);
    }
    vl_closesocket(s);
}

static void hexdump(const char *label, const uint8_t *p, int n) {
    char line[4096];
    int i, pos = 0;
    for (i = 0; i < n && pos < (int)sizeof(line) - 4; i++) {
        pos += sprintf(line + pos, "%02x ", p[i]);
    }
    line[pos] = '\0';
    out("%s (%d bytes): %s", label, n, line);
}

/* ---- leaderboard reporter (POST /api/matches, hub-signed) -------------- */

#include "../common/vlcrypto.h"

#define RQ_LEN 16
static struct {
    vl_mutex_t lock;
    char host[128];
    uint16_t port;
    char hub_id[64];
    char hub_secret[128];
    char json[RQ_LEN][6000];
    char rid[RQ_LEN][64];
    int head, count;
    int enabled;
} g_rank;

static void set_timeouts(vl_socket_t s, int ms) {
#ifdef _WIN32
    DWORD t = (DWORD)ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof(t));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof(t));
#else
    struct timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

/* One signed POST. Returns the HTTP status (0 = network error); resp gets the body start. */
static int rank_post(const char *json, char *resp, int cap) {
    struct hostent *he;
    struct sockaddr_in a;
    char hdr[1024], msg[512], bodyhash[65], sig[65], buf[2048];
    uint8_t d[VL_SHA256_LEN];
    vl_socket_t s;
    int n, total = 0, status = 0, blen = (int)strlen(json);
    unsigned long ts = (unsigned long)time(NULL);
    char *p;

    vl_sha256(json, (size_t)blen, d);
    vl_hex_encode(d, sizeof(d), bodyhash);
    sprintf(msg, "POST\n/api/matches\n%lu\n%s", ts, bodyhash);
    vl_hmac_sha256(g_rank.hub_secret, strlen(g_rank.hub_secret), msg, strlen(msg), NULL, 0, d);
    vl_hex_encode(d, sizeof(d), sig);

    he = gethostbyname(g_rank.host);
    if (!he) {
        return 0;
    }
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == VL_INVALID_SOCKET) {
        return 0;
    }
    set_timeouts(s, 8000);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(g_rank.port);
    memcpy(&a.sin_addr, he->h_addr_list[0], 4);
    if (connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        vl_closesocket(s);
        return 0;
    }
    n = sprintf(hdr, "POST /api/matches HTTP/1.0\r\nHost: %s:%u\r\nContent-Type: application/json\r\n"
                     "Content-Length: %d\r\nX-VL-Hub: %s\r\nX-VL-Time: %lu\r\nX-VL-Sig: %s\r\n"
                     "Connection: close\r\n\r\n",
                g_rank.host, g_rank.port, blen, g_rank.hub_id, ts, sig);
    if (send(s, hdr, n, 0) != n || send(s, json, blen, 0) != blen) {
        vl_closesocket(s);
        return 0;
    }
    while (total < (int)sizeof(buf) - 1 && (n = (int)recv(s, buf + total, (int)sizeof(buf) - 1 - total, 0)) > 0) {
        total += n;
    }
    vl_closesocket(s);
    buf[total] = '\0';
    if (sscanf(buf, "HTTP/%*d.%*d %d", &status) != 1) {
        return 0;
    }
    p = strstr(buf, "\r\n\r\n");
    snprintf(resp, (size_t)cap, "%s", p ? p + 4 : "");
    return status;
}

static void rank_thread(void *arg) {
    (void)arg;
    for (;;) {
        char json[6000], rid[64], resp[300];
        int have = 0, tries;
        vl_mutex_lock(&g_rank.lock);
        if (g_rank.count) {
            memcpy(json, g_rank.json[g_rank.head], sizeof(json));
            memcpy(rid, g_rank.rid[g_rank.head], sizeof(rid));
            g_rank.head = (g_rank.head + 1) % RQ_LEN;
            g_rank.count--;
            have = 1;
        }
        vl_mutex_unlock(&g_rank.lock);
        if (!have) {
            vl_sleep_ms(200);
            continue;
        }
        for (tries = 1; tries <= 3; tries++) {
            int st = rank_post(json, resp, sizeof(resp));
            char *nl;
            for (nl = resp; *nl; nl++) {
                if (*nl == '\n' || *nl == '\r') {
                    *nl = ' ';
                }
            }
            if (st == 200 || st == 201) {
                out("leaderboard: match %s recorded (%.160s)", rid, resp);
                break;
            }
            out("leaderboard: match %s not recorded (HTTP %d) %.120s; retry %d", rid, st, resp, tries);
            vl_sleep_ms(500u * (unsigned)tries);
        }
    }
}

static void rank_enqueue(void *ctx, const char *rid, const char *json) {
    (void)ctx;
    if (!g_rank.enabled) {
        out("match %s received (no --rank-url configured, not posted)", rid);
        return;
    }
    vl_mutex_lock(&g_rank.lock);
    if (g_rank.count < RQ_LEN) {
        int slot = (g_rank.head + g_rank.count) % RQ_LEN;
        snprintf(g_rank.json[slot], sizeof(g_rank.json[0]), "%s", json);
        snprintf(g_rank.rid[slot], sizeof(g_rank.rid[0]), "%s", rid);
        g_rank.count++;
    }
    vl_mutex_unlock(&g_rank.lock);
}

/* "http://host[:port]" -> g_rank. */
static int rank_config(const char *url, const char *hub_id, const char *hub_secret) {
    const char *h = url;
    const char *colon;
    size_t hl;
    if (!url[0] || !hub_id[0] || !hub_secret[0]) {
        return 0;
    }
    if (strncmp(h, "http://", 7) == 0) {
        h += 7;
    }
    colon = strchr(h, ':');
    hl = colon ? (size_t)(colon - h) : strcspn(h, "/");
    if (hl == 0 || hl >= sizeof(g_rank.host)) {
        return 0;
    }
    memcpy(g_rank.host, h, hl);
    g_rank.host[hl] = '\0';
    g_rank.port = (uint16_t)(colon ? atoi(colon + 1) : 80);
    snprintf(g_rank.hub_id, sizeof(g_rank.hub_id), "%s", hub_id);
    snprintf(g_rank.hub_secret, sizeof(g_rank.hub_secret), "%s", hub_secret);
    vl_mutex_init(&g_rank.lock);
    g_rank.enabled = 1;
    vl_thread_start(rank_thread, NULL);
    return 1;
}

/* ---- relay mode ------------------------------------------------------- */

static void relay_send(void *ctx, const uint8_t *data, int len, xbr_addr to) {
    struct sockaddr_in a;
    (void)ctx;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = to.ip;
    a.sin_port = to.port;
    sendto(g_sock, (const char *)data, len, 0, (struct sockaddr *)&a, sizeof(a));
}

static void relay_log(void *ctx, const char *line) { (void)ctx; out("%s", line); }

static void relay_capture(void *ctx, const char *line) {
    (void)ctx;
    if (g_log) {
        time_t t = time(NULL);
        char stamp[16];
        strftime(stamp, sizeof(stamp), "%H:%M:%S", localtime(&t));
        fprintf(g_log, "%s  cap %s\n", stamp, line);
        fflush(g_log);
    }
    if (strstr(line, "Vegas discovery")) {
        printf("            %s\n", line); /* the interesting ones also go to the screen */
        fflush(stdout);
    }
}

static uint32_t relay_now(void *ctx) { (void)ctx; return vl_now_ms(); }
static uint32_t relay_wall(void *ctx) { (void)ctx; return (uint32_t)time(NULL); }

static int run_relay(uint16_t port, const char *key, int max_players, const char *host_secret, int capture) {
    xbr_core core;
    uint8_t buf[2048];
    struct sockaddr_in from;
    char ip[64];
    uint32_t last_sweep = vl_now_ms(), last_stat = vl_now_ms();

    g_sock = udp_bind(port, 0, 0);
    if (g_sock == VL_INVALID_SOCKET) {
        out("ERROR: could not open UDP port %u (already in use?). Close other copies and retry.", port);
        return 1;
    }
    /* (--capture off: no per-datagram log - a server's log would grow with every match) */
    xbr_init(&core, key, max_players, relay_send, relay_log, capture ? relay_capture : NULL, relay_now, NULL);
    xbr_set_host_secret(&core, host_secret);
    xbr_set_wallclock(&core, relay_wall);
    xbr_set_match_handler(&core, rank_enqueue);
    if (g_rank.enabled) {
        out("Leaderboards ON: match reports go to http://%s:%u/api/matches as hub %s",
            g_rank.host, g_rank.port, g_rank.hub_id);
    }
    primary_ip(ip, sizeof(ip));
    if (host_secret && host_secret[0]) {
        out("Host authentication ON (consoles must use the same --host-secret).");
    } else {
        out("Host authentication OFF - fine on your own network; use --host-secret on the internet.");
    }
    out("VegasLink relay %s listening on UDP %u (key \"%s\", max %d players)", VERSION, port, key,
        max_players);
    out("Console: Hdd:\\vegaslink\\relay.txt = %s:%u, key.txt = %s%s", ip, port, key,
        host_secret && host_secret[0] ? ", secret.txt = the host secret" : "");
    out("PC (vegaslink.env): VEGAS_BRIDGE=1, VEGAS_BRIDGE_ADDRESS=%s:%u, VEGAS_BRIDGE_KEY=%s", ip, port, key);
    out("(on a cloud server use its public IP - this one is the machine's own)");
    out("%s is logged to %s. Leave this running.", capture ? "Everything the game sends here" : "Activity", LOG_FILE);
    for (;;) {
        int n = recv_wait(g_sock, buf, sizeof(buf), &from, 500);
        uint32_t now = vl_now_ms();
        if (n > 0) {
            xbr_addr a;
            a.ip = from.sin_addr.s_addr;
            a.port = from.sin_port;
            xbr_handle(&core, buf, n, a);
        }
        if (VL_ELAPSED(now, last_sweep) >= 2000) {
            xbr_sweep(&core);
            last_sweep = now;
        }
        if (VL_ELAPSED(now, last_stat) >= 15000) {
            out("status: %d console host(s), %d PC player(s), datagrams in %u / forwarded %u / dropped %u",
                xbr_host_count(&core), xbr_client_count(&core),
                (unsigned)core.stat_in, (unsigned)core.stat_fwd, (unsigned)core.stat_drop);
            last_stat = now;
        }
    }
}

/* ---- listen mode ------------------------------------------------------ */

static int run_listen(uint16_t port) {
    uint8_t buf[2048];
    struct sockaddr_in from;
    vl_socket_t s = udp_bind(port, 1, 1);
    if (s == VL_INVALID_SOCKET) {
        out("ERROR: could not listen on UDP %u.", port);
        return 1;
    }
    out("Listening for System Link discovery on UDP %u. Open the game's System Link menu now.", port);
    for (;;) {
        uint64_t nonce;
        uint32_t game;
        int kind, n = recv_wait(s, buf, sizeof(buf), &from, 1000);
        if (n <= 0) {
            continue;
        }
        kind = bdisc_parse(buf, n, &nonce, &game);
        if (kind == BDISC_REQUEST) {
            out("discovery REQUEST from %s:%u  game_id = %08X   (use this with `query`)",
                inet_ntoa(from.sin_addr), ntohs(from.sin_port), (unsigned)game);
        } else if (kind == BDISC_REPLY) {
            out("discovery REPLY from %s:%u", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        } else {
            out("other datagram from %s:%u", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
        }
        hexdump("  raw", buf, n);
    }
}

/* ---- query mode ------------------------------------------------------- */

static int run_query(const char *ip, uint32_t game_id, uint16_t port, int wait_s) {
    uint8_t req[BDISC_REQUEST_BYTES], buf[2048], payload[2048];
    struct sockaddr_in to, from;
    uint64_t nonce;
    uint32_t start;
    int got = 0;
    vl_socket_t s = udp_bind(0, 0, 1);
    if (s == VL_INVALID_SOCKET) {
        out("ERROR: could not open a UDP socket.");
        return 1;
    }
    srand((unsigned)time(NULL) ^ (unsigned)vl_now_ms());
    nonce = ((uint64_t)(rand() & 0xFFFF) << 48) ^ ((uint64_t)(rand() & 0xFFFF) << 32) ^
            ((uint64_t)(rand() & 0xFFFF) << 16) ^ (uint64_t)(rand() & 0xFFFF) ^ (uint64_t)vl_now_ms();
    bdisc_build_request(req, sizeof(req), nonce, game_id);
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = inet_addr(ip);
    sendto(s, (const char *)req, sizeof(req), 0, (struct sockaddr *)&to, sizeof(to));
    out("sent discovery request to %s:%u game_id=%08X", ip, port, (unsigned)game_id);
    hexdump("  request", req, sizeof(req));
    start = vl_now_ms();
    while (VL_ELAPSED(vl_now_ms(), start) < (uint32_t)wait_s * 1000u) {
        uint64_t rn;
        int n = recv_wait(s, buf, sizeof(buf), &from, 250);
        if (n <= 0) {
            continue;
        }
        if (bdisc_parse(buf, n, &rn, NULL) == BDISC_REPLY && rn == nonce) {
            int pl = bdisc_reply_payload(buf, n, payload, sizeof(payload));
            out("REPLY from %s:%u (%d bytes) -- this is the Vegas session info we need:",
                inet_ntoa(from.sin_addr), ntohs(from.sin_port), n);
            hexdump("  raw", buf, n);
            hexdump("  bdGameInfo (re-aligned)", payload, pl);
            got++;
        } else {
            out("other datagram from %s:%u", inet_ntoa(from.sin_addr), ntohs(from.sin_port));
            hexdump("  raw", buf, n);
        }
    }
    if (!got) {
        out("no reply. Is a System Link game being HOSTED at %s, and is the game id right?", ip);
    }
    vl_closesocket(s);
    return got ? 0 : 2;
}

/* ---- main ------------------------------------------------------------- */

static const char *opt(int argc, char **argv, const char *name, const char *def) {
    int i;
    for (i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], name) == 0) {
            return argv[i + 1];
        }
    }
    return def;
}

int main(int argc, char **argv) {
    const char *mode = (argc > 1 && argv[1][0] != '-') ? argv[1] : "relay";
    int rc;
    g_log = fopen(LOG_FILE, "a");
    if (!net_init()) {
        out("ERROR: networking failed to start.");
        return 1;
    }
    out("---- vegaslink_relay %s (%s) ----", VERSION, mode);
    if (strcmp(mode, "relay") == 0) {
        rank_config(opt(argc, argv, "--rank-url", ""), opt(argc, argv, "--hub-id", ""),
                    opt(argc, argv, "--hub-secret", ""));
        rc = run_relay((uint16_t)atoi(opt(argc, argv, "--port", "31000")),
                       opt(argc, argv, "--key", "vegaslink"),
                       atoi(opt(argc, argv, "--max", "16")),
                       opt(argc, argv, "--host-secret", ""),
                       strcmp(opt(argc, argv, "--capture", "on"), "off") != 0);
    } else if (strcmp(mode, "listen") == 0) {
        rc = run_listen((uint16_t)atoi(opt(argc, argv, "--port", "45000")));
    } else if (strcmp(mode, "query") == 0 && argc >= 4) {
        char me[64];
        const char *target = argv[2];
        if (strcmp(target, "me") == 0) { /* this PC's LAN address (where Xenia hosts) */
            primary_ip(me, sizeof(me));
            target = me;
        }
        rc = run_query(target, (uint32_t)strtoul(argv[3], NULL, 16),
                       (uint16_t)atoi(opt(argc, argv, "--port", "45000")),
                       atoi(opt(argc, argv, "--wait", "4")));
    } else {
        printf("usage:\n  %s [relay] [--port 31000] [--key vegaslink] [--max 16] [--host-secret S] [--capture on|off]\n                [--rank-url http://host:port --hub-id ID --hub-secret S]\n"
               "  %s listen [--port 45000]\n"
               "  %s query <ip|me> <game_id_hex> [--port 45000] [--wait 4]\n",
               argv[0], argv[0], argv[0]);
        rc = 2;
    }
    if (g_log) {
        fclose(g_log);
    }
    return rc;
}

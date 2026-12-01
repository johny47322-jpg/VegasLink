/*
 * test_relay_core.c - unit tests for the C relay core and the Vegas discovery
 * codec. Mirrors gateway/tests/test_xb.py RelayTest so the C and Python relays
 * are held to the same behaviour.
 */
#include <stdio.h>
#include <string.h>

#include "../../console/xbx_host.h"
#include "../bdisc.h"
#include "../xbr_core.h"

static int g_fail = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("  FAIL: %s\n", msg); g_fail++; } } while (0)

/* ---- mock transport ---- */
#define MAXOUT 16
typedef struct {
    int n;
    uint8_t data[MAXOUT][1600];
    int len[MAXOUT];
    xbr_addr to[MAXOUT];
    uint32_t now;
} mock;

static void m_send(void *ctx, const uint8_t *d, int len, xbr_addr to) {
    mock *m = (mock *)ctx;
    if (m->n < MAXOUT) {
        memcpy(m->data[m->n], d, (size_t)len);
        m->len[m->n] = len;
        m->to[m->n] = to;
        m->n++;
    }
}
static uint32_t m_now(void *ctx) { return ((mock *)ctx)->now; }

static xbr_addr A(uint32_t ip_be, uint16_t port_be) {
    xbr_addr a;
    a.ip = ip_be;
    a.port = port_be;
    return a;
}

#define KEY "relaykey"

/* (signed as protocol 4 does: with KEY when the tag given is KEY's, otherwise with another passphrase) */
static void sign(uint8_t *out, int len, uint32_t tag) {
    uint8_t auth[32];
    xbx_auth_key(tag == xbx_key_tag(KEY, 8) ? KEY : "not-the-key", auth);
    xbx_seal(out, len, auth);
}

static int signed_ok(const uint8_t *pkt, int len) {
    uint8_t auth[32];
    xbx_auth_key(KEY, auth);
    return xbx_verify(pkt, len, auth);
}

static int ctrl_pkt(uint8_t *out, uint32_t token, uint32_t tag, const char *body) {
    int n = (int)strlen(body);
    xbx_write_header(out, (uint8_t)XBX_FLAG_CONTROL, 0, token, tag);
    memcpy(out + XBX_HEADER_SIZE, body, (size_t)n);
    sign(out, XBX_HEADER_SIZE + n, tag);
    return XBX_HEADER_SIZE + n;
}

static int data_pkt(uint8_t *out, uint32_t token, uint32_t tag, uint16_t gp, const char *payload) {
    int n = (int)strlen(payload);
    xbx_write_header(out, 0, gp, token, tag);
    memcpy(out + XBX_HEADER_SIZE, payload, (size_t)n);
    sign(out, XBX_HEADER_SIZE + n, tag);
    return XBX_HEADER_SIZE + n;
}

static int body_has(const mock *m, int i, const char *needle) {
    char tmp[1700];
    int n = m->len[i] - XBX_HEADER_SIZE;
    memcpy(tmp, m->data[i] + XBX_HEADER_SIZE, (size_t)n);
    tmp[n] = '\0';
    return strstr(tmp, needle) != NULL;
}

static uint32_t hdr_token(const mock *m, int i) {
    uint32_t t = 0;
    xbx_read_header(m->data[i], m->len[i], 0, 0, 0, &t, 0);
    return t;
}

/* ---- discovery codec ---- */

static void test_bdisc(void) {
    /* The real 14-byte packet R6Vegas_Game.exe broadcast to UDP 45000. */
    static const uint8_t pc_capture[14] = {0x34, 0xb4, 0x89, 0xc7, 0x48, 0xec, 0xd2,
                                           0xf1, 0xbf, 0xe0, 0x81, 0x6b, 0x70, 0x00};
    uint8_t req[32], reply[64], payload[32];
    uint64_t nonce;
    uint32_t game;
    int n, i;
    printf("bdDiscovery codec vs real PC capture\n");
    n = bdisc_build_request(req, sizeof(req), 0x5FF8E9762463C4DAULL, 0x3835C0F0u);
    CHECK(n == 14, "request is 14 bytes");
    CHECK(memcmp(req, pc_capture, 14) == 0, "encoder reproduces the PC capture byte-for-byte");
    CHECK(bdisc_parse(pc_capture, 14, &nonce, &game) == BDISC_REQUEST, "capture parses as a request");
    CHECK(nonce == 0x5FF8E9762463C4DAULL, "nonce");
    CHECK(game == 0x3835C0F0u, "game id");

    /* A reply: [0][0x1B][nonce][payload bytes 0xA1 0xB2 0xC3], LSB-first. */
    memset(reply, 0, sizeof(reply));
    {
        uint64_t fields[5];
        int widths[5] = {8, 64, 8, 8, 8};
        int pos = 1, f;
        fields[0] = BDISC_REPLY; fields[1] = 0x1122334455667788ULL;
        fields[2] = 0xA1; fields[3] = 0xB2; fields[4] = 0xC3;
        for (f = 0; f < 5; f++) {
            for (i = 0; i < widths[f]; i++, pos++) {
                if ((fields[f] >> i) & 1) {
                    reply[pos >> 3] |= (uint8_t)(1u << (pos & 7));
                }
            }
        }
        n = (pos + 7) / 8;
    }
    CHECK(bdisc_parse(reply, n, &nonce, &game) == BDISC_REPLY, "reply classified");
    CHECK(nonce == 0x1122334455667788ULL, "reply nonce");
    i = bdisc_reply_payload(reply, n, payload, sizeof(payload));
    CHECK(i >= 3 && payload[0] == 0xA1 && payload[1] == 0xB2 && payload[2] == 0xC3,
          "payload re-aligned to bit 0");
    CHECK(bdisc_parse((const uint8_t *)"\x35\x00\x00\x00\x00\x00\x00\x00\x00\x00", 10, 0, 0) == 0,
          "header bit 1 is not discovery");
}

/* ---- relay core ---- */

static void setup(xbr_core *c, mock *m, int max) {
    memset(m, 0, sizeof(*m));
    xbr_init(c, KEY, max, m_send, NULL, NULL, m_now, m);
    c->no_cookies = 1;   /* (test_cookies has the cookie round) */
}

static void test_routing(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    uint32_t tag = xbx_key_tag(KEY, 8);
    xbr_addr host = A(0x0900000Au, 0x50C3), cctrl = A(0x04030201u, 0x409C),
             cgame = A(0x04030201u, 0x419C);
    int n;
    uint16_t gp = 0;
    printf("relay: status, client->host, host->client\n");
    setup(&c, &m, 16);

    n = ctrl_pkt(p, 0xBBBB0001u, tag, "hello\nrole=host\ntitle=555307D6");
    xbr_handle(&c, p, n, host);
    CHECK(m.n == 1 && body_has(&m, 0, "status") && hdr_token(&m, 0) == 0xBBBB0001u, "host status");

    m.n = 0;
    n = ctrl_pkt(p, 0xAAAA0001u, tag, "hello\ntitle=555307D6\nbuild=9");
    xbr_handle(&c, p, n, cctrl);
    CHECK(m.n == 1 && m.to[0].port == cctrl.port, "client status to control socket");
    CHECK(body_has(&m, 0, "host=up") && body_has(&m, 0, "players=1") &&
          body_has(&m, 0, "relay_build=17"), "status fields");

    m.n = 0;
    n = data_pkt(p, 0xAAAA0001u, tag, 3074, "PING");
    xbr_handle(&c, p, n, cgame);
    CHECK(m.n == 1 && m.to[0].ip == host.ip && m.to[0].port == host.port, "PING to host");
    CHECK(hdr_token(&m, 0) == 0xAAAA0001u, "re-framed with client token");
    CHECK(memcmp(m.data[0] + XBX_HEADER_SIZE, "PING", 4) == 0, "payload intact");

    m.n = 0;
    n = data_pkt(p, 0xAAAA0001u, tag, 3074, "PONG");
    xbr_handle(&c, p, n, host);
    CHECK(m.n == 1 && m.to[0].port == cgame.port, "PONG to the client's GAME socket");
    xbx_read_header(m.data[0], m.len[0], 0, 0, &gp, 0, 0);
    CHECK(gp == 3074 && memcmp(m.data[0] + XBX_HEADER_SIZE, "PONG", 4) == 0, "PONG framing");
}

static void test_two_clients(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    uint32_t tag = xbx_key_tag(KEY, 8);
    xbr_addr host = A(1, 1), c1 = A(2, 1), c1g = A(2, 2), c2 = A(3, 1), c2g = A(3, 2);
    int n;
    printf("relay: two clients route independently\n");
    setup(&c, &m, 16);
    n = ctrl_pkt(p, 0xB0, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, host);
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, c1);
    n = ctrl_pkt(p, 0xC2, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, c2);
    n = data_pkt(p, 0xC1, tag, 3074, "a"); xbr_handle(&c, p, n, c1g);
    n = data_pkt(p, 0xC2, tag, 3074, "b"); xbr_handle(&c, p, n, c2g);
    m.n = 0;
    n = data_pkt(p, 0xC2, tag, 3074, "to2"); xbr_handle(&c, p, n, host);
    CHECK(m.n == 1 && m.to[0].ip == c2g.ip && m.to[0].port == c2g.port, "only client 2 gets it");
}

static void test_rejects(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    uint32_t tag = xbx_key_tag(KEY, 8);
    int n;
    printf("relay: rejects (key, title, full) and wrong-key data\n");
    setup(&c, &m, 1);
    n = ctrl_pkt(p, 0xC0, xbx_key_tag("wrong", 5), "hello\ntitle=555307D6");
    xbr_handle(&c, p, n, A(9, 9));
    CHECK(m.n == 0, "wrong key: no answer at all (protocol 4)");

    n = ctrl_pkt(p, 0xB0, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));
    m.n = 0;
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=41560817"); xbr_handle(&c, p, n, A(2, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=title"), "title");

    n = ctrl_pkt(p, 0xC2, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(3, 1));
    m.n = 0;
    n = ctrl_pkt(p, 0xC3, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(4, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=full"), "full");

    m.n = 0;
    n = data_pkt(p, 0xC2, xbx_key_tag("nope", 4), 3074, "x"); xbr_handle(&c, p, n, A(3, 2));
    CHECK(m.n == 0, "wrong-key data dropped");
}

static void test_sweep(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    uint32_t tag = xbx_key_tag(KEY, 8);
    int n;
    printf("relay: sweep expires silent endpoints\n");
    setup(&c, &m, 16);
    m.now = 1000;
    n = ctrl_pkt(p, 0xB0, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(2, 1));
    m.now = 1000 + 60000;
    xbr_sweep(&c);
    CHECK(xbr_host_count(&c) == 0 && xbr_client_count(&c) == 0, "expired");
}

static uint32_t g_wall = 1700000000u;
static uint32_t m_wall(void *ctx) { (void)ctx; return g_wall; }

static int host_hello_auth(xbr_core *c, uint8_t *p, uint32_t token, const char *secret, uint32_t seq,
                           uint32_t ts, const char *ina, xbr_addr from) {
    char body[300], mac[65];
    int n;
    xbr_host_mac(secret, token, "555307D6", ina, seq, ts, mac);
    sprintf(body, "hello\nrole=host\ntitle=555307D6\nina=%s\nseq=%u\nts=%u\nauth=%s", ina,
            (unsigned)seq, (unsigned)ts, mac);
    n = ctrl_pkt(p, token, xbx_key_tag(KEY, 8), body);
    xbr_handle(c, p, n, from);
    return n;
}

static void test_host_auth(void) {
    xbr_core c;
    mock m;
    uint8_t p[400];
    uint32_t tag = xbx_key_tag(KEY, 8);
    int n;
    printf("relay: host authentication (MAC, replay, clock)\n");
    setup(&c, &m, 16);
    xbr_set_host_secret(&c, "console-only-secret");
    xbr_set_wallclock(&c, m_wall);

    n = ctrl_pkt(p, 0xB1, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=hostauth") && xbr_host_count(&c) == 0, "no MAC");

    m.n = 0;
    host_hello_auth(&c, p, 0xB1, "guessed-wrong", 1, 0, "", A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=hostauth"), "forged MAC");

    m.n = 0;
    host_hello_auth(&c, p, 0xB1, "console-only-secret", 5, 0, "", A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "status") && body_has(&m, 0, "slot=1"), "valid host");

    m.n = 0;
    host_hello_auth(&c, p, 0xB1, "console-only-secret", 5, 0, "", A(66, 6));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=hostauth") && c.hosts[1].ctrl.ip == 1,
          "replay from elsewhere refused, not hijacked");

    m.n = 0;
    host_hello_auth(&c, p, 0xB1, "console-only-secret", 6, g_wall - 600, "", A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "reason=hostauth"), "clock skew refused");

    m.n = 0;
    host_hello_auth(&c, p, 0xB1, "console-only-secret", 7, g_wall - 10, "", A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "status"), "fresh hello accepted");
}

static void test_multi_host(void) {
    static const uint8_t disc[14] = {0x34, 0xb4, 0x89, 0xc7, 0x48, 0xec, 0xd2,
                                     0xf1, 0xbf, 0xe0, 0x81, 0x6b, 0x70, 0x00};
    xbr_core c;
    mock m;
    uint8_t p[400];
    uint32_t tag = xbx_key_tag(KEY, 8);
    xbr_addr h1 = A(11, 1), h2 = A(12, 1), c1 = A(21, 1), c1g = A(21, 2);
    uint8_t flags = 0;
    int n;
    printf("relay: several hosts (slots, homes, fan-out)\n");
    setup(&c, &m, 16);
    n = ctrl_pkt(p, 0xB1, tag, "hello\nrole=host\ntitle=555307D6\nina=192.168.1.50");
    xbr_handle(&c, p, n, h1);
    n = ctrl_pkt(p, 0xB2, tag, "hello\nrole=host\ntitle=555307D6\nina=192.168.1.51");
    xbr_handle(&c, p, n, h2);
    m.n = 0;
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, c1);
    CHECK(body_has(&m, 0, "home=1") && body_has(&m, 0, "hosts=1:192.168.1.50,2:192.168.1.51"),
          "home + host table");
    m.n = 0;
    n = ctrl_pkt(p, 0xC2, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(22, 1));
    CHECK(body_has(&m, 0, "home=2"), "second client homed on the less-loaded host");

    m.n = 0;
    xbx_write_header(p, (uint8_t)(2 << XBX_SLOT_SHIFT), 3074, 0xC1, tag);
    memcpy(p + XBX_HEADER_SIZE, "to2", 3);
    sign(p, XBX_HEADER_SIZE + 3, tag);
    xbr_handle(&c, p, XBX_HEADER_SIZE + 3, c1g);
    CHECK(m.n == 1 && m.to[0].ip == h2.ip, "explicit slot 2");

    m.n = 0;
    n = data_pkt(p, 0xC1, tag, 3074, "game"); xbr_handle(&c, p, n, c1g);
    CHECK(m.n == 1 && m.to[0].ip == h1.ip, "slot 0 -> home host");

    m.n = 0;
    xbx_write_header(p, 0, 45000, 0xC1, tag);
    memcpy(p + XBX_HEADER_SIZE, disc, 14);
    sign(p, XBX_HEADER_SIZE + 14, tag);
    xbr_handle(&c, p, XBX_HEADER_SIZE + 14, A(21, 3));
    CHECK(m.n == 2, "Vegas discovery fans out to both hosts");

    m.n = 0;
    n = data_pkt(p, 0xC1, tag, 45000, "reply"); xbr_handle(&c, p, n, h2);
    xbx_read_header(m.data[0], m.len[0], 0, &flags, 0, 0, 0);
    CHECK(m.n == 1 && m.to[0].port == A(21, 3).port && (flags >> XBX_SLOT_SHIFT) == 2,
          "host 2 reply framed with slot 2");
}

static void test_cookies(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    char body[128], cookie[32];
    const char *at;
    uint32_t tag = xbx_key_tag(KEY, 8);
    int n, i;
    printf("relay: address cookies (no big reply to an address that hasn't answered)\n");
    memset(&m, 0, sizeof(m));
    xbr_init(&c, KEY, 4, m_send, NULL, NULL, m_now, &m);
    m.now = 1000000;
    n = ctrl_pkt(p, 0xB0, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));
    m.n = 0;
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(2, 1));
    CHECK(m.n == 0, "a hello shorter than the cookie: no answer");
    n = ctrl_pkt(p, 0xC1, tag, "hello\nproto=4\ntitle=555307D6\nbuild=1\nbuild_name=vegaslink");
    xbr_handle(&c, p, n, A(2, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "cookie\ncookie="), "first hello: a cookie");
    CHECK(m.n == 1 && m.len[0] <= n, "the cookie is no bigger than the hello");
    CHECK(signed_ok(m.data[0], m.len[0]), "relay's answer signed");
    memset(cookie, 0, sizeof(cookie));
    for (i = 0; i < m.len[0] - XBX_HEADER_SIZE && i < 60; i++) body[i] = (char)m.data[0][XBX_HEADER_SIZE + i];
    body[i] = 0;
    at = strstr(body, "cookie=");
    if (at) strncpy(cookie, at + 7, 16);
    sprintf(body, "hello\ntitle=555307D6\ncookie=%s", cookie);
    m.n = 0;
    n = ctrl_pkt(p, 0xC1, tag, body); xbr_handle(&c, p, n, A(2, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "status\nhost=up"), "with the cookie: the status");
    m.n = 0;
    n = ctrl_pkt(p, 0xC1, tag, body); xbr_handle(&c, p, n, A(3, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "cookie\ncookie=") && !body_has(&m, 0, "status"),
          "the same cookie from another address: only a cookie");
}

static void test_rate_limit(void) {
    xbr_core c;
    mock m;
    uint8_t p[256];
    uint32_t tag = xbx_key_tag(KEY, 8);
    int n, i, before;
    printf("relay: rate limit\n");
    setup(&c, &m, 16);
    xbr_set_rate(&c, 0, 3);
    n = ctrl_pkt(p, 0xB1, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));
    n = ctrl_pkt(p, 0xC1, tag, "hello\ntitle=555307D6"); xbr_handle(&c, p, n, A(2, 1));
    m.n = 0;
    before = (int)c.stat_drop;
    for (i = 0; i < 5; i++) {
        n = data_pkt(p, 0xC1, tag, 3074, "x"); xbr_handle(&c, p, n, A(2, 2));
    }
    CHECK(m.n == 3 && (int)c.stat_drop - before == 2, "burst of 3, then dropped");
}

static char g_json[8000];
static char g_rid[80];
static int g_matches;
static void m_match(void *ctx, const char *rid, const char *json) {
    (void)ctx;
    snprintf(g_rid, sizeof(g_rid), "%s", rid);
    snprintf(g_json, sizeof(g_json), "%s", json);
    g_matches++;
}

static void test_match_reports(void) {
    xbr_core c;
    mock m;
    uint8_t p[1200];
    uint32_t tag = xbx_key_tag(KEY, 8);
    const char *body =
        "match\nreport=42\nmode=TeamSurvival\nmap=Calypso\nranked=1\nduration=610\n"
        "p=x360|Logan|12|4|2300|1\np=xenia|PCGuy|7|9|1200|0\np=x360|Bad\"Na\\me|1|1|1|1\n"
        "p=x360|short\np=pc|X|1|2|3|0\np=x360|Too|1|2|3|4|5|6|7";
    int n;
    printf("relay: match reports -> rank server JSON\n");
    setup(&c, &m, 16);
    xbr_set_match_handler(&c, m_match);
    g_matches = 0;
    n = ctrl_pkt(p, 0xB1, tag, "hello\nrole=host\ntitle=555307D6"); xbr_handle(&c, p, n, A(1, 1));

    m.n = 0;
    n = ctrl_pkt(p, 0xB1, tag, body); xbr_handle(&c, p, n, A(1, 1));
    CHECK(m.n == 1 && body_has(&m, 0, "matchack\nreport=42"), "acked");
    CHECK(g_matches == 1 && strcmp(g_rid, "000000b1-42") == 0, "handed on with the report id");
    CHECK(strcmp(g_json,
                 "{\"report_id\":\"000000b1-42\",\"mode\":\"TeamSurvival\",\"map\":\"Calypso\","
                 "\"ranked\":true,\"duration_s\":610,\"players\":["
                 "{\"platform\":\"x360\",\"name\":\"Logan\",\"kills\":12,\"deaths\":4,\"score\":2300,\"won\":true},"
                 "{\"platform\":\"xenia\",\"name\":\"PCGuy\",\"kills\":7,\"deaths\":9,\"score\":1200,\"won\":false},"
                 "{\"platform\":\"x360\",\"name\":\"BadName\",\"kills\":1,\"deaths\":1,\"score\":1,\"won\":true},"
                 "{\"platform\":\"x360\",\"name\":\"X\",\"kills\":1,\"deaths\":2,\"score\":3,\"won\":false}]}") == 0,
          "exact JSON (sanitised names, bad rows skipped, unknown platform -> x360)");
    if (g_fail) {
        printf("    got: %s\n", g_json);
    }

    m.n = 0;
    n = ctrl_pkt(p, 0xB1, tag, body); xbr_handle(&c, p, n, A(1, 1));
    CHECK(m.n == 1 && g_matches == 1, "retry acked but not re-posted");

    m.n = 0;
    n = ctrl_pkt(p, 0xB1, tag, body); xbr_handle(&c, p, n, A(66, 6));
    CHECK(m.n == 0, "wrong address ignored");
    n = ctrl_pkt(p, 0xEE, tag, body); xbr_handle(&c, p, n, A(1, 1));
    CHECK(m.n == 0 && g_matches == 1, "non-host ignored");
}

int main(void) {
    printf("== test_relay_core ==\n");
    test_match_reports();
    test_bdisc();
    test_routing();
    test_two_clients();
    test_rejects();
    test_sweep();
    test_host_auth();
    test_multi_host();
    test_cookies();
    test_rate_limit();
    if (g_fail) {
        printf("FAILED: %d check(s)\n", g_fail);
        return 1;
    }
    printf("OK\n");
    return 0;
}

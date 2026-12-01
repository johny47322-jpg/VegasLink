/*
 * test_xbx_host.c - unit tests for the XB host core (console side).
 * Mirrors gateway/tests/test_xb.py so both ends are proven on one wire format.
 */
#include <stdio.h>
#include <string.h>

#include "../xbx_host.h"

static int g_fail = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("  FAIL: %s\n", msg); g_fail++; } \
    } while (0)

/* ---- mock platform ---- */
typedef struct {
    uint32_t now;
    uint8_t  relay[1600];
    int      relay_len;
    int      relay_count;
    uint32_t inj_vaddr;
    uint16_t inj_src;
    uint16_t inj_dst;
    uint8_t  inj_data[1600];
    int      inj_len;
    int      inj_count;
    int      peer_opens;
} mock;

static int m_send(void *ctx, const void *data, int len) {
    mock *m = (mock *)ctx;
    if (len > (int)sizeof(m->relay)) { len = (int)sizeof(m->relay); }
    memcpy(m->relay, data, (size_t)len);
    m->relay_len = len;
    m->relay_count++;
    return 0;
}
static int m_inject(void *ctx, uint32_t vaddr, uint16_t src, uint16_t dst,
                    const void *data, int len) {
    mock *m = (mock *)ctx;
    m->inj_vaddr = vaddr; m->inj_src = src; m->inj_dst = dst;
    if (len > (int)sizeof(m->inj_data)) { len = (int)sizeof(m->inj_data); }
    memcpy(m->inj_data, data, (size_t)len);
    m->inj_len = len; m->inj_count++;
    return 0;
}
static uint32_t m_now(void *ctx) { return ((mock *)ctx)->now; }
static void m_peer(void *ctx, uint32_t token, uint32_t vaddr, int opened) {
    (void)token; (void)vaddr;
    if (opened) { ((mock *)ctx)->peer_opens++; }
}

static xbx_platform mk_plat(mock *m) {
    xbx_platform p;
    memset(&p, 0, sizeof(p));
    p.ctx = m;
    p.send_relay = m_send;
    p.inject = m_inject;
    p.now_ms = m_now;
    p.peer_event = m_peer;
    p.log = 0;
    return p;
}

#define TAG_TEST_KEY "relaykey"

static void test_keytag(void) {
    printf("key_tag FNV-1a vectors\n");
    CHECK(xbx_key_tag("", 0) == 2166136261u, "fnv empty");
    CHECK(xbx_key_tag("a", 1) == 0xE40C292Cu, "fnv a");
    CHECK(xbx_key_tag("foobar", 6) == 0xBF9CF968u, "fnv foobar");
}

static void test_header(void) {
    uint8_t p[32];
    uint8_t proto = 0, flags = 0;
    uint16_t gp = 0;
    uint32_t token = 0, tag = 0;
    printf("header write/read + layout\n");
    xbx_write_header(p, (uint8_t)(XBX_FLAG_VDP | (5 << XBX_SLOT_SHIFT)), 3074,
                     0xDEADBEEFu, 0x11223344u);
    CHECK(p[0] == 'X' && p[1] == 'B' && p[2] == XBX_PROTO, "magic+proto");
    CHECK(p[3] == (XBX_FLAG_VDP | (5 << XBX_SLOT_SHIFT)), "flags+slot");
    CHECK(p[4] == 0x0C && p[5] == 0x02, "guest port 3074");
    CHECK(p[6] == 0xDE && p[9] == 0xEF, "token bytes");
    CHECK(p[10] == 0x11 && p[13] == 0x44, "key tag bytes");
    CHECK(xbx_read_header(p, 14, &proto, &flags, &gp, &token, &tag) == 1, "read ok");
    CHECK(proto == XBX_PROTO && gp == 3074 && token == 0xDEADBEEFu && tag == 0x11223344u,
          "read fields");
    CHECK((flags >> XBX_SLOT_SHIFT) == 5, "read slot");
    CHECK(xbx_read_header(p, 10, 0, 0, 0, 0, 0) == 0, "short rejected");
    p[0] = 'Z';
    CHECK(xbx_read_header(p, 14, 0, 0, 0, 0, 0) == 0, "bad magic rejected");
}

static void test_relay_to_game(void) {
    mock m;
    xbx_platform plat;
    xbx_host h;
    uint32_t tag;
    uint8_t pkt[64];
    printf("relay -> game inject + peer create\n");
    memset(&m, 0, sizeof(m));
    plat = mk_plat(&m);
    xbx_host_init(&h, &plat, TAG_TEST_KEY, 0xC6120001u, 0x555307D6u,
                  0x1234ABCDu, 0, 32);
    tag = xbx_key_tag(TAG_TEST_KEY, 8);

    xbx_write_header(pkt, 0, 3074, 0x0000C0DEu, tag);
    memcpy(pkt + XBX_HEADER_SIZE, "PING", 4);
    xbx_seal(pkt, XBX_HEADER_SIZE + 4, h.auth);
    xbx_host_on_relay_packet(&h, pkt, XBX_HEADER_SIZE + 4);

    CHECK(m.inj_count == 1, "one inject");
    CHECK(m.inj_vaddr == 0xC6120001u, "vaddr = base");
    CHECK(m.inj_src == 3074, "inject src = guest port");
    CHECK(m.inj_dst == 3074, "inject dst = mirror (console_port 0)");
    CHECK(m.inj_len == 4 && memcmp(m.inj_data, "PING", 4) == 0, "payload");
    CHECK(xbx_host_peer_for_token(&h, 0x0000C0DEu) >= 0, "peer by token");
    CHECK(xbx_host_peer_count(&h) == 1, "one peer");
    CHECK(m.peer_opens == 1, "peer_event fired");
}

static void test_game_to_relay(void) {
    mock m;
    xbx_platform plat;
    xbx_host h;
    uint32_t tag, token = 0;
    uint16_t gp = 0;
    uint8_t flags = 0;
    uint8_t pkt[64];
    int rc;
    printf("game -> relay frame\n");
    memset(&m, 0, sizeof(m));
    plat = mk_plat(&m);
    xbx_host_init(&h, &plat, TAG_TEST_KEY, 0xC6120001u, 0x555307D6u,
                  0x1234ABCDu, 0, 32);
    tag = xbx_key_tag(TAG_TEST_KEY, 8);

    /* learn the peer first (relay -> game) */
    xbx_write_header(pkt, 0, 3074, 0x0000C0DEu, tag);
    memcpy(pkt + XBX_HEADER_SIZE, "x", 1);
    xbx_seal(pkt, XBX_HEADER_SIZE + 1, h.auth);
    xbx_host_on_relay_packet(&h, pkt, XBX_HEADER_SIZE + 1);
    m.relay_count = 0;

    rc = xbx_host_on_game_send(&h, 0xC6120001u, 3074, 5000, "PONG", 4);
    CHECK(rc == 1, "consumed (virtual peer)");
    CHECK(m.relay_count == 1, "one relay send");
    CHECK(xbx_read_header(m.relay, m.relay_len, 0, &flags, &gp, &token, 0) == 1, "hdr");
    CHECK(token == 0x0000C0DEu, "token = peer");
    CHECK(gp == 3074, "guest port echoed");
    CHECK((flags >> XBX_SLOT_SHIFT) == 0, "home slot");
    CHECK(m.relay_len == XBX_HEADER_SIZE + 4, "len");
    CHECK(memcmp(m.relay + XBX_HEADER_SIZE, "PONG", 4) == 0, "payload");

    /* a datagram to a non-virtual address is left for the game */
    m.relay_count = 0;
    rc = xbx_host_on_game_send(&h, 0x08080808u, 1234, 1234, "LAN", 3);
    CHECK(rc == 0, "not consumed");
    CHECK(m.relay_count == 0, "nothing sent");
}

static void test_hello_and_badkey(void) {
    mock m;
    xbx_platform plat;
    xbx_host h;
    uint8_t flags = 0;
    int before;
    uint8_t pkt[64];
    uint32_t badtag;
    printf("hello + wrong-key drop\n");
    memset(&m, 0, sizeof(m));
    plat = mk_plat(&m);
    xbx_host_init(&h, &plat, TAG_TEST_KEY, 0xC6120001u, 0x555307D6u,
                  0x1234ABCDu, 0, 32);

    m.now = 10000;
    xbx_host_tick(&h);
    CHECK(m.relay_count == 1, "hello sent");
    CHECK(xbx_read_header(m.relay, m.relay_len, 0, &flags, 0, 0, 0) == 1, "hello hdr");
    CHECK((flags & XBX_FLAG_CONTROL) != 0, "control flag");
    CHECK(memcmp(m.relay + XBX_HEADER_SIZE, "hello", 5) == 0, "verb hello");
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "role=host") != 0, "role=host");
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "title=555307D6") != 0, "title");

    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "seq=1") != 0, "first hello seq=1");
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "auth=") == 0, "no auth without a secret");

    before = m.relay_count;
    xbx_host_tick(&h); /* same time: within interval, suppressed */
    CHECK(m.relay_count == before, "hello throttled");

    /* with a secret and an ina: authenticated hello, seq advances */
    xbx_host_set_secret(&h, "console-only-secret");
    xbx_host_set_ina(&h, "192.168.1.50");
    memset(m.relay, 0, sizeof(m.relay));
    m.now = 20000;
    xbx_host_tick(&h);
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "seq=2") != 0, "seq advanced");
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "ina=192.168.1.50") != 0, "ina sent");
    {
        const char *a = strstr((char *)(m.relay + XBX_HEADER_SIZE), "auth=");
        int i, hex = 1;
        CHECK(a != 0, "auth present");
        for (i = 0; a && i < 64; i++) {
            char ch = a[5 + i];
            hex &= (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        }
        CHECK(a && hex, "auth is 64 lowercase hex");
    }

    /* wrong key tag on a game datagram is dropped, nothing injected */
    badtag = xbx_key_tag("nope", 4);
    xbx_write_header(pkt, 0, 3074, 0x0000C0DEu, badtag);
    memcpy(pkt + XBX_HEADER_SIZE, "zz", 2);
    {
        uint8_t other[32];
        xbx_auth_key("nope", other);
        xbx_seal(pkt, XBX_HEADER_SIZE + 2, other);
    }
    xbx_host_on_relay_packet(&h, pkt, XBX_HEADER_SIZE + 2);
    CHECK(m.inj_count == 0, "wrong key not injected");
    CHECK(h.stat_drop >= 1, "drop counted");
}

static void test_match_report(void) {
    mock m;
    xbx_platform plat;
    xbx_host h;
    uint8_t ack[64];
    uint32_t tag = xbx_key_tag(TAG_TEST_KEY, 8);
    printf("match report: send, resend, ack\n");
    memset(&m, 0, sizeof(m));
    plat = mk_plat(&m);
    xbx_host_init(&h, &plat, TAG_TEST_KEY, 0xC6120001u, 0x555307D6u, 0x1234ABCDu, 0, 32);
    m.now = 100;
    xbx_host_tick(&h); /* first hello */
    m.relay_count = 0;
    memset(m.relay, 0, sizeof(m.relay));
    CHECK(xbx_host_report_match(&h, "42", "mode=TeamSurvival\nmap=Calypso\nranked=1\nduration=610\n"
                                          "p=x360|Logan|12|4|2300|1\np=xenia|PCGuy|7|9|1200|0") == 0,
          "queued");
    CHECK(m.relay_count == 1, "sent at once");
    CHECK(memcmp(m.relay + XBX_HEADER_SIZE, "match\nreport=42\nmode=TeamSurvival", 33) == 0, "body");
    CHECK(strstr((char *)(m.relay + XBX_HEADER_SIZE), "p=xenia|PCGuy|7|9|1200|0") != 0, "players");
    CHECK(xbx_host_report_match(&h, "43", "p=x360|A|1|1|1|1") == -1, "one at a time");

    m.now = 100 + XBX_MATCH_RESEND_MS;
    xbx_host_tick(&h);
    CHECK(m.relay_count == 2, "resent after 2 s");

    xbx_write_header(ack, (uint8_t)XBX_FLAG_CONTROL, 0, 0x1234ABCDu, tag);
    memcpy(ack + XBX_HEADER_SIZE, "matchack\nreport=4", 17);  /* different id: ignored */
    xbx_seal(ack, XBX_HEADER_SIZE + 17, h.auth);
    xbx_host_on_relay_packet(&h, ack, XBX_HEADER_SIZE + 17);
    CHECK(h.match_pending, "wrong id does not clear");
    memcpy(ack + XBX_HEADER_SIZE, "matchack\nreport=42", 18);
    xbx_seal(ack, XBX_HEADER_SIZE + 18, h.auth);
    xbx_host_on_relay_packet(&h, ack, XBX_HEADER_SIZE + 18);
    CHECK(!h.match_pending, "ack clears");
    m.now += 10 * XBX_MATCH_RESEND_MS;
    m.relay_count = 0;
    xbx_host_tick(&h);
    CHECK(m.relay_count <= 1 && !strstr((char *)(m.relay + XBX_HEADER_SIZE), "match"), "no more resends");
}

int main(void) {
    printf("== test_xbx_host ==\n");
    test_match_report();
    test_keytag();
    test_header();
    test_relay_to_game();
    test_game_to_relay();
    test_hello_and_badkey();
    if (g_fail) {
        printf("FAILED: %d check(s)\n", g_fail);
        return 1;
    }
    printf("OK\n");
    return 0;
}

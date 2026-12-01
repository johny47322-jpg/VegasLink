/* test_xbx_filter.c - the console host's packet filter (xbox/core/xbx_filter.c). */
#include <stdio.h>
#include <string.h>

#include "../xbx_filter.h"

static int g_fail = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("  FAIL: %s\n", msg); g_fail++; } } while (0)

static xbx_filter f;

static void test_shapes(void) {
    uint8_t game[40], agora[20], big[XBXF_MAX_LEN + 1];
    int i;
    memset(&f, 0, sizeof(f));
    for (i = 0; i < 40; i++) { game[i] = (uint8_t)(i + 1); }
    CHECK(xbx_filter_check(&f, 0, 0, 1000, game, 40, NULL) == XBXF_PASS, "an Unreal packet passes");
    game[39] = 0;
    CHECK(xbx_filter_check(&f, 0, 0, 1000, game, 40, NULL) == XBXF_SHAPE, "no terminating bit: malformed");
    CHECK(xbx_filter_check(&f, 0, 0, 1000, game, 0, NULL) == XBXF_SIZE, "empty: dropped");
    memset(big, 1, sizeof(big));
    CHECK(xbx_filter_check(&f, 0, 0, 1000, big, XBXF_MAX_LEN, NULL) == XBXF_PASS, "1264 bytes pass");
    CHECK(xbx_filter_check(&f, 0, 0, 1000, big, XBXF_MAX_LEN + 1, NULL) == XBXF_SIZE, "1265 bytes: too big");
    CHECK(xbx_filter_check(&f, 0, 0, 4242, big, 100, NULL) == XBXF_PASS, "another bound port: size only");

    memset(agora, 0, sizeof(agora));
    agora[1] = 18;                                       /* game data 18 = all of it */
    CHECK(xbx_filter_check(&f, 0, 0, 1020, agora, 20, NULL) == XBXF_PASS, "VDP: all game data");
    agora[1] = 5;                                        /* 5 of game data, 13 of voice */
    CHECK(xbx_filter_check(&f, 0, 0, 1020, agora, 20, NULL) == XBXF_PASS, "VDP: game data and voice");
    agora[1] = 19;
    CHECK(xbx_filter_check(&f, 0, 0, 1020, agora, 20, NULL) == XBXF_SHAPE, "VDP length past the end");
    agora[0] = 0xFF;
    CHECK(xbx_filter_check(&f, 0, 0, 1020, agora, 20, NULL) == XBXF_SHAPE, "VDP length way past the end");
    CHECK(xbx_filter_check(&f, 0, 0, 1020, agora, 1, NULL) == XBXF_SHAPE, "VDP shorter than its length");

    CHECK(xbx_filter_check(&f, 0, 0, 45000, big, 14, NULL) == XBXF_PASS, "a discovery request");
    CHECK(xbx_filter_check(&f, 0, 0, 45000, big, 129, NULL) == XBXF_SIZE, "an oversized discovery packet");
    CHECK(xbx_filter_check(&f, -1, 0, 1000, game, 10, NULL) != XBXF_PASS, "no such peer");
    CHECK(xbx_filter_check(&f, XBXF_MAX_PEERS, 0, 1000, game, 10, NULL) != XBXF_PASS, "peer out of range");
}

static void test_flood(void) {
    uint8_t p[60];
    uint32_t t;
    int i, pass = 0, flood = 0, blocked = 0;
    memset(&f, 0, sizeof(f));
    memset(p, 7, sizeof(p));
    /* normal play, a busy one: 100 packets a second for a minute - never touched */
    for (t = 0; t < 60000; t += 10) {
        pass += xbx_filter_check(&f, 1, t, 1000, p, 60, NULL) == XBXF_PASS;
    }
    CHECK(pass == 6000, "100 packets a second all pass");
    /* a burst of 800 at once passes too (a burst bucket) */
    xbx_filter_reset_peer(&f, 1, 100000);
    pass = 0;
    for (i = 0; i < 800; i++) {
        pass += xbx_filter_check(&f, 1, 100000, 1000, p, 60, NULL) == XBXF_PASS;
    }
    CHECK(pass == 800, "a burst of 800 passes");
    CHECK(xbx_filter_check(&f, 1, 100000, 1000, p, 60, NULL) == XBXF_FLOOD, "the 801st at once: flood");
    /* a flood: 6000 packets in a moment - the rest dropped, then the PC blocked */
    xbx_filter_reset_peer(&f, 2, 200000);
    pass = flood = blocked = 0;
    for (i = 0; i < 6000; i++) {
        int nb = 0, v = xbx_filter_check(&f, 2, 200000 + (uint32_t)i / 10, 1000, p, 60, &nb);
        pass += v == XBXF_PASS;
        flood += v == XBXF_FLOOD;
        blocked += nb;
    }
    CHECK(pass < 1100, "a flood mostly dropped");
    CHECK(blocked == 1, "a flooding PC is blocked once");
    CHECK(xbx_filter_check(&f, 2, 200600, 1000, p, 60, NULL) == XBXF_BLOCKED, "blocked: nothing gets through");
    CHECK(xbx_filter_check(&f, 3, 200600, 1000, p, 60, NULL) == XBXF_PASS, "other PCs aren't touched");
    CHECK(xbx_filter_check(&f, 2, 200000 + XBXF_BLOCK_MS + 1000, 1000, p, 60, NULL) == XBXF_PASS,
          "after 5 minutes the PC is let back in");
    /* bytes: big packets hit the byte rate first */
    {
        static uint8_t b[1200];
        memset(b, 1, sizeof(b));
        xbx_filter_reset_peer(&f, 4, 0);
        pass = 0;
        for (i = 0; i < 400; i++) {
            pass += xbx_filter_check(&f, 4, 0, 1000, b, 1200, NULL) == XBXF_PASS;
        }
        CHECK(pass == (int)(XBXF_BYTE_BURST / 1200), "the byte burst caps big packets");
    }
}

static void test_bad_block(void) {
    uint8_t p[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 0};
    int i, nb = 0, blocks = 0, v = 0;
    memset(&f, 0, sizeof(f));
    for (i = 0; i < (int)XBXF_BAD_LIMIT; i++) {
        v = xbx_filter_check(&f, 5, (uint32_t)i * 10, 1000, p, 10, &nb);
        blocks += nb;
    }
    CHECK(v == XBXF_BLOCKED && blocks == 1, "64 malformed packets in 10 s: blocked");
    p[9] = 1;
    CHECK(xbx_filter_check(&f, 5, 1000, 1000, p, 10, NULL) == XBXF_BLOCKED, "even good packets, while blocked");
    /* a few malformed now and then: never blocked (the 10 s window starts over) */
    memset(&f, 0, sizeof(f));
    p[9] = 0;
    blocks = 0;
    for (i = 0; i < 600; i++) {
        xbx_filter_check(&f, 6, (uint32_t)i * 1000, 1000, p, 10, &nb);
        blocks += nb;
    }
    CHECK(blocks == 0, "one malformed packet a second never blocks");
    /* a new PC in the slot starts clean */
    memset(&f, 0, sizeof(f));
    for (i = 0; i < (int)XBXF_BAD_LIMIT; i++) {
        xbx_filter_check(&f, 7, 0, 1000, p, 10, NULL);
    }
    xbx_filter_reset_peer(&f, 7, 10);
    p[9] = 1;
    CHECK(xbx_filter_check(&f, 7, 20, 1000, p, 10, NULL) == XBXF_PASS, "a PC joining a blocked slot is clean");
    CHECK(f.total[XBXF_PASS] >= 1 && strcmp(xbx_filter_reason(XBXF_FLOOD), "flood") == 0, "counts, reasons");
}

int main(void) {
    test_shapes();
    test_flood();
    test_bad_block();
    if (g_fail) {
        printf("test_xbx_filter: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("test_xbx_filter: ok\n");
    return 0;
}

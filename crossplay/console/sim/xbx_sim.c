/*
 * xbx_sim.c - run the XB host core (xbox/core/xbx_host.c) on a PC against a real
 * relay, so the console side of the crossplay transport can be proven end-to-end
 * without an Xbox. It acts as an ECHO host: every game packet a PC peer sends is
 * bounced straight back to that peer. Used by tools/xbx_interop_test.py.
 *
 *   usage: xbx_sim <relay_ip> <relay_port> <key> <title_id_hex> <seconds>
 *                  [host_secret] [ina]
 *
 * POSIX only (tests); the real console glue is platform/x360/vegaslink_x360.cpp.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#include "../xbx_host.h"

static int                g_sock;
static struct sockaddr_in g_relay;
static xbx_host           g_host;

static int plat_send(void *ctx, const void *data, int len) {
    (void)ctx;
    return (int)sendto(g_sock, data, (size_t)len, 0,
                       (struct sockaddr *)&g_relay, sizeof(g_relay));
}

/* Echo: reply to the peer on the port it used (its guest port = src). */
static int plat_inject(void *ctx, uint32_t vaddr, uint16_t src, uint16_t dst,
                       const void *data, int len) {
    (void)ctx; (void)dst;
    xbx_host_on_game_send(&g_host, vaddr, src, 0, data, len);
    return 0;
}

static uint32_t plat_now(void *ctx) {
    struct timeval tv;
    (void)ctx;
    gettimeofday(&tv, 0);
    return (uint32_t)((uint32_t)tv.tv_sec * 1000u + (uint32_t)(tv.tv_usec / 1000));
}

static uint32_t plat_unix(void *ctx) {
    (void)ctx;
    return (uint32_t)time(0);
}

static void plat_log(void *ctx, const char *msg) {
    (void)ctx;
    fprintf(stderr, "[xbx_sim] %s\n", msg);
}

int main(int argc, char **argv) {
    const char *ip, *key;
    int port, seconds, flags;
    unsigned long title;
    xbx_platform plat;
    struct timeval start, now;

    if (argc < 6) {
        fprintf(stderr, "usage: %s <relay_ip> <relay_port> <key> <title_hex> <seconds>\n", argv[0]);
        return 2;
    }
    ip = argv[1];
    port = atoi(argv[2]);
    key = argv[3];
    title = strtoul(argv[4], 0, 16);
    seconds = atoi(argv[5]);

    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock < 0) {
        perror("socket");
        return 1;
    }
    flags = fcntl(g_sock, F_GETFL, 0);
    fcntl(g_sock, F_SETFL, flags | O_NONBLOCK);

    memset(&g_relay, 0, sizeof(g_relay));
    g_relay.sin_family = AF_INET;
    g_relay.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, ip, &g_relay.sin_addr) != 1) {
        fprintf(stderr, "bad relay ip %s\n", ip);
        return 1;
    }

    memset(&plat, 0, sizeof(plat));
    plat.send_relay = plat_send;
    plat.inject = plat_inject;
    plat.now_ms = plat_now;
    plat.log = plat_log;
    plat.unix_time = plat_unix;

    xbx_host_init(&g_host, &plat, key, 0xC6120001u, (uint32_t)title,
                  (uint32_t)(getpid() ^ 0xA5A5u) | 1u, 0, 15);
    if (argc > 6) {
        xbx_host_set_secret(&g_host, argv[6]);
    }
    if (argc > 7) {
        xbx_host_set_ina(&g_host, argv[7]);
    }

    gettimeofday(&start, 0);
    for (;;) {
        /* "report" mode: once registered, send a sample end-of-match report. */
        if (argc > 8 && strcmp(argv[8], "report") == 0 && g_host.seq >= 1 && !g_host.match_pending &&
            g_host.match_tries == 0) {
            xbx_host_report_match(&g_host, "sim-1",
                                  "mode=TeamSurvival\nmap=Calypso\nranked=1\nduration=610\n"
                                  "p=x360|Logan|12|4|2300|1\np=xenia|PCGuy|7|9|1200|0");
        }
        unsigned char buf[1600];
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n;

        xbx_host_tick(&g_host);
        for (;;) {
            n = (int)recvfrom(g_sock, buf, sizeof(buf), 0,
                              (struct sockaddr *)&from, &fl);
            if (n <= 0) {
                break;
            }
            if (from.sin_addr.s_addr == g_relay.sin_addr.s_addr &&
                from.sin_port == g_relay.sin_port) {
                xbx_host_on_relay_packet(&g_host, buf, n);
            }
        }
        gettimeofday(&now, 0);
        if ((long)(now.tv_sec - start.tv_sec) >= seconds) {
            break;
        }
        usleep(1000);
    }

    printf("xbx_sim: peers=%d in=%u out=%u drop=%u\n",
           xbx_host_peer_count(&g_host), g_host.stat_in, g_host.stat_out,
           g_host.stat_drop);
    return 0;
}

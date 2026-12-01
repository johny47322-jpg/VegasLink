// bridge_test.cpp - the crossplay bridge (port/runtime/bridge.cpp) against the
// archive's relay and its simulated console host (an echo), over real UDP:
// the control channel learns the host from the relay's status, a datagram
// to the host's own address goes through the relay with the XB header, and
// the echo comes back presented as the host on the socket's own port.
//
// Run by tests/bridge_test.sh (builds the relay and the console simulator).
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "bridge.h"

void log_info(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } else { printf("ok: " __VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char** argv) {
    if (argc < 2) { printf("usage: bridge_test <host ina>\n"); return 2; }
    const char* host_ip = argv[1];
    CHECK(bridge::enabled(), "bridge on from the environment");
    bridge::start();

    // the game's socket, bound to a port of its own
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{};
    me.sin_family = AF_INET;
    bind(s, (sockaddr*)&me, sizeof me);
    socklen_t ml = sizeof me;
    getsockname(s, (sockaddr*)&me, &ml);
    const uint16_t port = ntohs(me.sin_port);
    timeval tv{0, 300000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    // wait until the relay has told us the host (status hosts=1:<ina>)
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    inet_pton(AF_INET, host_ip, &to.sin_addr);
    bool learned = false;
    for (int i = 0; i < 100 && !learned; i++) {
        sockaddr_in t = to;
        uint8_t slot = 0;
        learned = bridge::redirect(t, slot) && slot == 1;
        if (!learned) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(learned, "the host %s learned from the relay as slot 1", host_ip);

    // a game datagram to the host's own address, as net.cpp sends it
    const char payload[] = "R6V-PING\x01\x02\xff";
    sockaddr_in t = to;
    uint8_t slot = 0;
    CHECK(bridge::redirect(t, slot), "a datagram to the host is redirected to the relay");
    std::string pkt(bridge::HEADER, '\0');
    bridge::header((uint8_t*)&pkt[0], port, true, slot);
    pkt.append(payload, sizeof payload - 1);
    bridge::seal((uint8_t*)&pkt[0], pkt.size());
    CHECK(pkt[0] == 'X' && pkt[1] == 'B' && pkt[2] == 4 && ((uint8_t)pkt[3] & 1) && ((uint8_t)pkt[3] >> 4) == 1,
          "XB header: protocol 4, VDP flag, slot 1");
    CHECK(bridge::verify((const uint8_t*)pkt.data(), pkt.size()), "signed: it verifies");
    {
        std::string bad = pkt;
        bad[bad.size() - 1] ^= 1;
        CHECK(!bridge::verify((const uint8_t*)bad.data(), bad.size()), "a changed byte doesn't verify");
    }

    bool echoed = false;
    for (int tries = 0; tries < 10 && !echoed; tries++) {
        sendto(s, pkt.data(), pkt.size(), 0, (sockaddr*)&t, sizeof t);
        char buf[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        const int n = recvfrom(s, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
        if (n <= 0) continue;
        const size_t strip = bridge::map_source(from, port, (const uint8_t*)buf, n);
        char fip[32];
        inet_ntop(AF_INET, &from.sin_addr, fip, sizeof fip);
        echoed = true;
        CHECK(strip == bridge::HEADER, "the relay's framing is dropped (%zu bytes)", strip);
        CHECK((size_t)n - strip == sizeof payload - 1 && !memcmp(buf + strip, payload, sizeof payload - 1), "the echo is the datagram we sent");
        CHECK(!strcmp(fip, host_ip) && ntohs(from.sin_port) == port, "it comes from the host %s on our own port (%s:%u)", host_ip, fip, ntohs(from.sin_port));
    }
    CHECK(echoed, "an echo came back through the relay");

    // anything else goes out as it is
    sockaddr_in other{};
    other.sin_family = AF_INET;
    inet_pton(AF_INET, "10.1.2.3", &other.sin_addr);
    CHECK(!bridge::redirect(other, slot), "a datagram to someone else isn't redirected");
    sockaddr_in bc = other;
    bc.sin_addr.s_addr = INADDR_BROADCAST;
    CHECK(bridge::redirect(bc, slot), "the LAN broadcast (System Link discovery) is redirected");

    printf(fails ? "FAILED (%d)\n" : "PASS\n", fails);
    return fails ? 1 : 0;
}

// fuzz.cpp - see fuzz.h
#include "fuzz.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <string>

void log_info(const char* fmt, ...);

namespace fuzz {
namespace {
struct Config {
    bool recv = false, send = false;
    uint32_t one_in = 50;
    uint64_t seed = 0;
};
const Config& config() {
    static const Config c = [] {
        Config c;
        const char* v = getenv("VEGAS_FUZZ");
        if (!v || !*v) return c;
        c.recv = !strncmp(v, "recv", 4) || !strncmp(v, "both", 4);
        c.send = !strncmp(v, "send", 4) || !strncmp(v, "both", 4);
        if (const char* r = strchr(v, ':')) c.one_in = std::max(1, atoi(r + 1));
        const char* s = getenv("VEGAS_FUZZ_SEED");
        c.seed = s && *s ? strtoull(s, nullptr, 10) : (uint64_t)std::random_device{}();
        if (c.recv || c.send)
            log_info("fuzz: ON - damaging 1 in %u of the packets %s (seed %llu), each written to vegaslink_fuzz.log",
                     c.one_in, c.recv && c.send ? "received and sent" : c.recv ? "received" : "sent",
                     (unsigned long long)c.seed);
        return c;
    }();
    return c;
}

std::mutex g_lock;
std::mt19937_64 g_rng;
bool g_seeded = false;
FILE* g_log = nullptr;
std::atomic<uint32_t> g_case{0};
// earlier packets, for replays and splices
constexpr int kKeep = 32;
std::string g_seen[kKeep];
int g_seen_at = 0;

uint32_t pick(uint32_t n) { return n ? (uint32_t)(g_rng() % n) : 0; }

const char* const kNames[] = {"bit flips",  "boundary bytes", "truncated", "extended",  "empty",
                              "length field", "last byte 0",  "random",    "replay",    "splice",
                              "duplicated run", "huge"};
}  // namespace

bool recv_on() { return config().recv; }
bool send_on() { return config().send; }
uint32_t last_case() { return g_case.load(); }

size_t mutate(bool receiving, uint16_t port, uint8_t* d, size_t len, size_t cap) {
    const Config& c = config();
    if (receiving ? !c.recv : !c.send) return len;
    std::lock_guard<std::mutex> lk(g_lock);
    if (!g_seeded) { g_rng.seed(c.seed); g_seeded = true; }
    // (every packet seen is kept for replays, damaged or not)
    const std::string original((const char*)d, len);
    g_seen[g_seen_at] = original;
    g_seen_at = (g_seen_at + 1) % kKeep;
    if (pick(c.one_in) != 0) return len;

    const size_t limit = std::min<size_t>(cap, 1400);
    const int kind = (int)pick(sizeof kNames / sizeof *kNames);
    switch (kind) {
    case 0:                                            // a few bits flipped
        for (uint32_t i = 0, n = 1 + pick(8); i < n && len; i++) d[pick((uint32_t)len)] ^= (uint8_t)(1u << pick(8));
        break;
    case 1: {                                          // bytes set to boundary values
        static const uint8_t b[] = {0x00, 0xFF, 0x7F, 0x80, 0x01, 0xFE};
        for (uint32_t i = 0, n = 1 + pick(4); i < n && len; i++) d[pick((uint32_t)len)] = b[pick(sizeof b)];
        break;
    }
    case 2: len = len ? pick((uint32_t)len) : 0; break;  // cut short
    case 3: {                                          // random bytes on the end
        const size_t add = std::min<size_t>(limit - std::min(limit, len), 1 + pick(300));
        for (size_t i = 0; i < add; i++) d[len + i] = (uint8_t)g_rng();
        len += add;
        break;
    }
    case 4: len = 0; break;
    case 5:                                            // the first two bytes (a VDP length, a header) wrong
        if (len >= 2) { const uint16_t v = (uint16_t)g_rng(); d[0] = (uint8_t)(v >> 8); d[1] = (uint8_t)v; }
        break;
    case 6: if (len) d[len - 1] = 0; break;
    case 7:                                            // all random, of a random size
        len = 1 + pick((uint32_t)limit);
        for (size_t i = 0; i < len; i++) d[i] = (uint8_t)g_rng();
        break;
    case 8: {                                          // an earlier packet again
        const std::string& o = g_seen[pick(kKeep)];
        len = std::min(o.size(), limit);
        memcpy(d, o.data(), len);
        break;
    }
    case 9: {                                          // this one's head, an earlier one's tail
        const std::string& o = g_seen[pick(kKeep)];
        const size_t keep = std::min<size_t>(len ? pick((uint32_t)len) : 0, limit), from = o.empty() ? 0 : pick((uint32_t)o.size());
        const size_t tail = std::min(o.size() - from, limit - keep);
        memcpy(d + keep, o.data() + from, tail);
        len = keep + tail;
        break;
    }
    case 10: {                                         // a run of it repeated
        if (!len) break;
        const size_t at = pick((uint32_t)len), run = 1 + pick((uint32_t)std::min<size_t>(len - at, 64));
        size_t out = len;
        for (uint32_t r = 0, n = 1 + pick(8); r < n && out + run <= limit; r++, out += run)
            memmove(d + out, d + at, run);
        len = out;
        break;
    }
    default:                                           // as big as a datagram gets
        while (len < limit) d[len++] = (uint8_t)g_rng();
        break;
    }

    const uint32_t id = ++g_case;
    if (!g_log) g_log = fopen("vegaslink_fuzz.log", "a");
    if (g_log) {
        fprintf(g_log, "#%u %s port %u: %s, %zu -> %zu bytes:", id, receiving ? "recv" : "send", (unsigned)port,
                kNames[kind], original.size(), len);
        for (size_t i = 0; i < len; i++) fprintf(g_log, " %02x", d[i]);
        fputc('\n', g_log);
        fflush(g_log);                                  // (before the game sees it: a crash can't lose it)
    }
    static int told = 0;
    if (told++ < 5 || id % 500 == 0) log_info("fuzz: packet #%u damaged (%s)", id, kNames[kind]);
    return len;
}
}  // namespace fuzz

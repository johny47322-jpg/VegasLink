// bridge.cpp - the crossplay bridge (see bridge.h): the relay header, the
// redirect rule, the source mapping and the control channel's hello/status.
#include "bridge.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#include <ws2tcpip.h>
typedef SOCKET bsock_t;
#define BSOCK_INVALID INVALID_SOCKET
static void bclose(bsock_t s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int bsock_t;
#define BSOCK_INVALID (-1)
static void bclose(bsock_t s) { close(s); }
#endif

void log_info(const char* fmt, ...);

// (SHA-256 and HMAC, shared with the relay and the console plugin: protocol 4 signs every datagram)
#include "../../crossplay/common/vlcrypto.c"

namespace bridge {
namespace {

constexpr uint8_t PROTOCOL = 4, FLAG_VDP = 1, FLAG_CONTROL = 2;   // (4: signed - seal / verify)
constexpr int SLOT_SHIFT = 4;
constexpr uint32_t BUILD = 1;                    // (VegasLink's bridge build, in every hello)
constexpr uint32_t TITLE_ID = 0x555307D6;

struct Config {
    bool on = false;
    sockaddr_in relay{};
    uint32_t peer = 0;                           // (the 360 host's address, network order; 0 = from the relay)
    uint32_t key_tag = 0;
    uint8_t auth[32] = {};                       // (the key datagrams are signed with: from the passphrase)
};

const Config& config() {
    static const Config c = [] {
        Config r;
        const char* on = getenv("VEGAS_BRIDGE");
        if (!on || !(!strcmp(on, "1") || !strcmp(on, "on"))) return r;
        const char* address = getenv("VEGAS_BRIDGE_ADDRESS");
        std::string a = address ? address : "";
        const size_t colon = a.rfind(':');
        const int port = colon == std::string::npos ? 0 : atoi(a.c_str() + colon + 1);
        const std::string host = a.substr(0, colon);
        r.relay.sin_family = AF_INET;
        r.relay.sin_port = htons((uint16_t)port);
        bool ok = port > 0 && port < 65536 && inet_pton(AF_INET, host.c_str(), &r.relay.sin_addr) == 1;
        if (!ok && port > 0 && !host.empty()) {
#ifdef _WIN32
            WSADATA w;   // (a name: looked up before the game starts its network, perhaps)
            WSAStartup(MAKEWORD(2, 2), &w);
#endif
            addrinfo hints{}, *res = nullptr;
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0 && res) {
                r.relay.sin_addr = ((sockaddr_in*)res->ai_addr)->sin_addr;
                freeaddrinfo(res);
                ok = true;
            }
        }
        if (!ok) {
            log_info("bridge: VEGAS_BRIDGE_ADDRESS '%s' isn't host:port, or its name can't be found - the bridge is off",
                     a.c_str());
            return r;
        }
        if (const char* p = getenv("VEGAS_BRIDGE_PEER_IP"); p && *p) {
            in_addr pa{};
            if (inet_pton(AF_INET, p, &pa) == 1) r.peer = pa.s_addr;
        }
        // (FNV-1a of the passphrase: the relay drops datagrams with another tag)
        const char* key = getenv("VEGAS_BRIDGE_KEY");
        uint32_t h = 2166136261u;
        for (const char* k = key ? key : ""; *k; k++) h = (h ^ (uint8_t)*k) * 16777619u;
        r.key_tag = h;
        // (protocol 4's signing key: HMAC-SHA256 keyed "vegaslink-xb4", of the passphrase - xbx_auth_key)
        static const char label[] = "vegaslink-xb4";
        const char* k = key ? key : "";
        vl_hmac_sha256(label, sizeof label - 1, k, strlen(k), nullptr, 0, r.auth);
        r.on = true;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &r.relay.sin_addr, ip, sizeof ip);
        log_info("bridge: on - the 360 host is reached through the relay %s:%d", ip, port);
        return r;
    }();
    return c;
}

// (random for each run: the relay tells PCs behind one NAT apart by it)
uint32_t token() {
    static const uint32_t t = [] {
        std::random_device rd;
        uint32_t v = 0;
        while (!v) v = rd();
        return v;
    }();
    return t;
}

// the home host's Xbox Live session (XSESSION_INFO), as the last status had it
std::mutex g_party_lock;
uint8_t g_party[60];
std::vector<uint8_t> g_party_attr;  // (its slots, contexts and properties: party_attr, hex)
std::vector<uint8_t> g_party_qos;   // (its QoS reply data: party_qos, hex)
std::chrono::steady_clock::time_point g_party_seen;

// the hosts behind the relay: their game address (network order) by slot 1..15
std::array<std::atomic<uint32_t>, 16> g_host_ina{};
// The host's game instance: a new generation when its game restarts (home_token changes) or it has been gone
// 10 s - a game this PC was in is then over, and net.cpp stops talking to it (host_generation)
std::atomic<uint32_t> g_host_gen{0};

// Protocol 4: the header's tag is the first 4 bytes of HMAC-SHA256(auth, the datagram with the tag zeroed)
// - whoever sees the traffic can't make datagrams of their own without the passphrase.
void mac4(const uint8_t* pkt, size_t len, uint8_t out[4]) {
    uint8_t hdr[HEADER], mac[VL_SHA256_LEN];
    memcpy(hdr, pkt, HEADER);
    hdr[10] = hdr[11] = hdr[12] = hdr[13] = 0;
    vl_hmac_sha256(config().auth, 32, hdr, HEADER, pkt + HEADER, len - HEADER, mac);
    memcpy(out, mac, 4);
}

void write_header(uint8_t* out, uint16_t guest_port, uint8_t flags) {
    const uint32_t t = token(), tag = config().key_tag;
    out[0] = 'X';
    out[1] = 'B';
    out[2] = PROTOCOL;
    out[3] = flags;
    out[4] = (uint8_t)(guest_port >> 8);
    out[5] = (uint8_t)guest_port;
    for (int i = 0; i < 4; i++) {
        out[6 + i] = (uint8_t)(t >> (24 - 8 * i));
        out[10 + i] = (uint8_t)(tag >> (24 - 8 * i));
    }
}


// ---------------------------------------------------------- the control --
// hello every 5 s (and at once); the relay's status lists the hosts.
void control_thread() {
    const Config& c = config();
    bsock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BSOCK_INVALID) { log_info("bridge: no control socket"); return; }
    std::string install;
    {
        std::random_device rd;
        static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        for (int i = 0; i < 32; i++) install += abc[rd() % (sizeof abc - 1)];
    }
    std::string state, hosts_seen, cookie;
    auto last_hello = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    auto last_reply = std::chrono::steady_clock::now();
    bool silent_told = false;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_hello >= std::chrono::seconds(5)) {
            last_hello = now;
            char body[256];
            snprintf(body, sizeof body, "hello\nproto=%u\ntitle=%08X\nbuild=%u\nbuild_name=vegaslink\ninput=controller\naim_assist=on\ninstall=%s",
                     PROTOCOL, TITLE_ID, BUILD, install.c_str());
            std::string pkt(HEADER, '\0');
            write_header((uint8_t*)&pkt[0], 0, FLAG_CONTROL);
            pkt += body;
            if (!cookie.empty()) pkt += "\ncookie=" + cookie;   // (the relay's proof of our address)
            seal((uint8_t*)&pkt[0], pkt.size());
            sendto(s, pkt.data(), (int)pkt.size(), 0, (const sockaddr*)&c.relay, sizeof c.relay);
        }
        if (!silent_told && now - last_reply > std::chrono::seconds(15)) {
            silent_told = true;
            log_info("bridge: no answer from the relay (is it running, the address and key right?)");
        }
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        timeval tv{1, 0};
        if (select((int)s + 1, &rd, nullptr, nullptr, &tv) <= 0) continue;
        uint8_t buf[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        const int n = (int)recvfrom(s, (char*)buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n < (int)HEADER || buf[0] != 'X' || buf[1] != 'B' || !(buf[3] & FLAG_CONTROL)) continue;
        if (!verify(buf, (size_t)n)) continue;           // (not signed with our passphrase)
        const uint32_t t = (uint32_t)buf[6] << 24 | (uint32_t)buf[7] << 16 | (uint32_t)buf[8] << 8 | buf[9];
        if (t != token()) continue;
        last_reply = now;
        silent_told = false;
        // verb, then key=value lines
        std::string text((const char*)buf + HEADER, (size_t)n - HEADER), verb;
        std::map<std::string, std::string> f;
        size_t pos = 0;
        bool first = true;
        while (pos <= text.size()) {
            size_t nl = text.find('\n', pos);
            if (nl == std::string::npos) nl = text.size();
            const std::string line = text.substr(pos, nl - pos);
            if (first) { verb = line; first = false; }
            else if (const size_t eq = line.find('='); eq != std::string::npos) f[line.substr(0, eq)] = line.substr(eq + 1);
            pos = nl + 1;
        }
        if (verb == "cookie") {                          // (the relay asks for proof of our address)
            const bool first_cookie = cookie.empty();
            cookie = f["cookie"];
            if (first_cookie) last_hello = now - std::chrono::seconds(10);    // (at once, with it)
            continue;
        }
        if (verb == "reject") {
            const std::string st = "reject:" + f["reason"];
            if (st != state) { state = st; log_info("bridge: the relay refused this player (%s): %s", f["reason"].c_str(), f["text"].c_str()); }
            continue;
        }
        if (verb != "status") continue;
        // hosts=<slot>:<ip>,...
        std::array<uint32_t, 16> table{};
        const std::string hosts = f["hosts"];
        for (size_t i = 0; i < hosts.size();) {
            size_t comma = hosts.find(',', i);
            if (comma == std::string::npos) comma = hosts.size();
            const std::string item = hosts.substr(i, comma - i);
            const size_t colon = item.find(':');
            if (colon != std::string::npos) {
                const int slot = atoi(item.c_str());
                in_addr a{};
                if (slot >= 1 && slot <= 15 && inet_pton(AF_INET, item.c_str() + colon + 1, &a) == 1) table[slot] = a.s_addr;
            }
            i = comma + 1;
        }
        // (a host the relay briefly lost - a missed hello - is kept: its game traffic still goes to the relay
        // rather than straight to a console that drops it; it is replaced only when its slot or address is reused)
        for (int i = 1; i < 16; i++) {
            uint32_t v = table[i];
            if (!v) {
                v = g_host_ina[i].load();
                for (int k = 1; k < 16 && v; k++)
                    if (k != i && table[k] == v) v = 0;
            }
            g_host_ina[i].store(v);
        }
        {   // (the host's Xbox Live session: party_xnkid / party_xnaddr / party_xnkey, hex)
            uint8_t info[60];
            auto hex = [](const std::string& h, uint8_t* out, size_t n) {
                if (h.size() != 2 * n) return false;
                for (size_t i = 0; i < n; i++) {
                    unsigned v;
                    if (sscanf(h.c_str() + 2 * i, "%2x", &v) != 1) return false;
                    out[i] = (uint8_t)v;
                }
                return true;
            };
            const bool ok = hex(f["party_xnkid"], info, 8) && hex(f["party_xnaddr"], info + 8, 36) &&
                            hex(f["party_xnkey"], info + 44, 16);
            std::lock_guard<std::mutex> lk(g_party_lock);
            if (ok) {
                if (memcmp(g_party, info, 60) != 0)
                    log_info("bridge: the host has an Xbox Live session (%s) - it shows in the Xbox Live search",
                             f["party_xnkid"].c_str());
                memcpy(g_party, info, 60);
                g_party_seen = std::chrono::steady_clock::now();
                const std::string& q = f["party_qos"];
                std::vector<uint8_t> qos(q.size() / 2);
                if (!hex(q, qos.data(), qos.size())) qos.clear();
                if (qos != g_party_qos)
                    log_info("bridge: the host's session answers QoS with %zu bytes", qos.size());
                g_party_qos = std::move(qos);
                const std::string& a = f["party_attr"];
                std::vector<uint8_t> attr(a.size() / 2);
                if (!hex(a, attr.data(), attr.size())) attr.clear();
                if (attr != g_party_attr)
                    log_info("bridge: the host's session details: %zu bytes", attr.size());
                g_party_attr = std::move(attr);
            }
        }
        {
            static uint32_t last_token = 0;
            static std::chrono::steady_clock::time_point down_since{};
            static bool down_counted = false;
            const auto now = std::chrono::steady_clock::now();
            if (f["host"] == "up") {
                down_since = {};
                down_counted = false;
                const uint32_t tok = (uint32_t)strtoul(f["home_token"].c_str(), nullptr, 16);
                if (tok) {
                    if (last_token && tok != last_token) {
                        g_host_gen++;
                        log_info("bridge: the host's game restarted - a game this PC was in with it is over");
                    }
                    last_token = tok;
                }
            } else if (down_since.time_since_epoch().count() == 0) {
                down_since = now;
            } else if (!down_counted && now - down_since > std::chrono::seconds(10)) {
                down_counted = true;
                g_host_gen++;
                log_info("bridge: the host has been gone 10 s - a game this PC was in with it is over");
            }
        }
        const std::string st = "status:" + f["host"];
        if (st != state || hosts != hosts_seen) {
            state = st;
            hosts_seen = hosts;
            log_info("bridge: relay says host %s, players %s/%s, hosts [%s], home %s", f["host"].c_str(), f["players"].c_str(),
                     f["max"].c_str(), hosts.c_str(), f["home"].c_str());
        }
    }
}

}  // namespace

uint32_t own_token() { return token(); }

bool host_party(uint8_t info[60]) {
    std::lock_guard<std::mutex> lk(g_party_lock);
    if (g_party_seen.time_since_epoch().count() == 0 ||
        std::chrono::steady_clock::now() - g_party_seen > std::chrono::seconds(15))
        return false;
    memcpy(info, g_party, 60);
    return true;
}

bool host_party_attr(PartyAttr& out) {
    std::lock_guard<std::mutex> lk(g_party_lock);
    const std::vector<uint8_t>& b = g_party_attr;
    out = PartyAttr{};
    size_t n = 0;
    auto u32 = [&](uint32_t& v) {
        if (n + 4 > b.size()) return false;
        v = (uint32_t)b[n] << 24 | (uint32_t)b[n + 1] << 16 | (uint32_t)b[n + 2] << 8 | b[n + 3];
        n += 4;
        return true;
    };
    if (!u32(out.public_slots) || !u32(out.private_slots) || n >= b.size()) return false;
    for (uint32_t k = 0, c = b[n++]; k < c; k++) {
        uint32_t id, v;
        if (!u32(id) || !u32(v)) return false;
        out.contexts.push_back({id, v});
    }
    if (n >= b.size()) return true;
    for (uint32_t k = 0, c = b[n++]; k < c; k++) {
        uint32_t id;
        if (!u32(id) || n + 2 > b.size()) return false;
        const size_t size = (size_t)b[n] << 8 | b[n + 1];
        n += 2;
        if (n + size > b.size()) return false;
        out.properties.push_back({id, std::vector<uint8_t>(b.begin() + n, b.begin() + n + size)});
        n += size;
    }
    return true;
}

bool host_party_qos(const uint8_t kid[8], std::vector<uint8_t>& data) {
    std::lock_guard<std::mutex> lk(g_party_lock);
    if (g_party_seen.time_since_epoch().count() == 0 || memcmp(kid, g_party, 8) != 0) return false;
    data = g_party_qos;
    return true;
}

bool enabled() { return config().on; }

uint32_t host_generation() { return g_host_gen.load(); }

bool is_host(uint32_t addr) {
    if (!config().on || !addr) return false;
    for (int s = 1; s < 16; s++)
        if (g_host_ina[s].load() == addr) return true;
    return false;
}

void start() {
    if (!enabled()) return;
    static std::once_flag once;
    std::call_once(once, [] { std::thread(control_thread).detach(); });
}

bool redirect(sockaddr_in& to, uint8_t& slot) {
    const Config& c = config();
    if (!c.on || to.sin_family != AF_INET) return false;
    slot = 0;
    for (uint8_t s = 1; s < 16 && to.sin_addr.s_addr; s++)
        if (g_host_ina[s].load() == to.sin_addr.s_addr) { slot = s; break; }
    if (slot || (c.peer && to.sin_addr.s_addr == c.peer) || to.sin_addr.s_addr == INADDR_BROADCAST) {
        to.sin_addr = c.relay.sin_addr;
        to.sin_port = c.relay.sin_port;
        return true;
    }
    return false;
}

void seal(uint8_t* pkt, size_t len) {
    if (len >= HEADER) mac4(pkt, len, pkt + 10);
}

bool verify(const uint8_t* pkt, size_t len) {
    if (len < HEADER || pkt[2] != PROTOCOL) return false;
    uint8_t want[4];
    mac4(pkt, len, want);
    return vl_ct_equal(want, pkt + 10, 4) != 0;
}

void header(uint8_t out[HEADER], uint16_t guest_port, bool vdp, uint8_t slot) {
    write_header(out, guest_port, (uint8_t)((vdp ? FLAG_VDP : 0) | (slot << SLOT_SHIFT)));
}

size_t map_source(sockaddr_in& from, uint16_t local_port, const uint8_t* data, size_t len) {
    const Config& c = config();
    if (!c.on || from.sin_addr.s_addr != c.relay.sin_addr.s_addr || from.sin_port != c.relay.sin_port) return 0;
    size_t strip = 0;
    uint8_t slot = 0;
    if (data && !verify(data, len)) return DROP;
    if (data && len >= HEADER && data[0] == 'X' && data[1] == 'B' && !(data[3] & FLAG_CONTROL)) {
        const uint32_t t = (uint32_t)data[6] << 24 | (uint32_t)data[7] << 16 | (uint32_t)data[8] << 8 | data[9];
        if (t == token()) {
            strip = HEADER;
            slot = (uint8_t)(data[3] >> SLOT_SHIFT);
        }
    }
    uint32_t ina = slot ? g_host_ina[slot].load() : 0;
    if (!ina) ina = c.peer;
    if (!ina) {                                      // (the home host, or the only one)
        for (int s = 1; s < 16 && !ina; s++) ina = g_host_ina[s].load();
    }
    if (ina) {
        from.sin_addr.s_addr = ina;
        from.sin_port = htons(local_port);
    }
    return strip;
}

}  // namespace bridge

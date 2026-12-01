// net.cpp - the console's network (xam.xex's NetDll_ exports) on the PC's.
//
// System Link: the game's sockets are the PC's sockets (UDP, TCP; the 360's
// VDP is UDP underneath, sent as it is), and its secure-network calls (XNet)
// answer as a console on a LAN does, with this PC's address: XNADDRs carry
// the PC's IP, keys are made and accepted, and peers are reached by their own
// IPs. No encryption between PCs: that is what the 360's XNet layer adds
// below the game, and the bridge to a real console (bridge.cpp, later) works
// above it, on the game's plaintext.
//
// Datagrams go out as the game sends them, so PCs on a LAN play each other
// directly and the crossplay relay (bridge.cpp) can carry them unchanged.
//
// vegaslink.env: VEGAS_NET=off (the old behaviour: no network), VEGAS_NET_IP
// (the address to use, when the PC has several).
//
// Every NetDll_ call takes the caller's ID first (r3), except inet_addr.
#include <algorithm>
#include <map>
#include <atomic>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
typedef SOCKET hsock_t;
#define HOST_INVALID INVALID_SOCKET
static int host_error() { return WSAGetLastError(); }
static int host_close(hsock_t s) { return closesocket(s); }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hsock_t;
#define HOST_INVALID (-1)
static int host_close(hsock_t s) { return close(s); }
// (errno as the Winsock code the game expects)
static int host_error() {
    switch (errno) {
        case EWOULDBLOCK: return 10035;
        case EINPROGRESS: return 10036;
        case EALREADY: return 10037;
        case ENOTSOCK: return 10038;
        case EMSGSIZE: return 10040;
        case EADDRINUSE: return 10048;
        case EADDRNOTAVAIL: return 10049;
        case ENETDOWN: return 10050;
        case ENETUNREACH: return 10051;
        case ECONNABORTED: return 10053;
        case ECONNRESET: return 10054;
        case ENOBUFS: return 10055;
        case EISCONN: return 10056;
        case ENOTCONN: return 10057;
        case ETIMEDOUT: return 10060;
        case ECONNREFUSED: return 10061;
        case EHOSTUNREACH: return 10065;
        case EINVAL: return 10022;
        default: return 10022;
    }
}
#endif

#include "bridge.h"
#include "fuzz.h"
#include "ppc_recomp_shared.h"

PPC_EXTERN_FUNC(__imp__NtSetEvent);
#include "runtime.h"

// (with VEGAS_NET_LOG: every call of the game's into the network layer, its first arguments and where from;
// the first 30 of each, then every 1000th)
void net_trace_call(const char* name, const PPCContext& ctx);
#define KERNEL_FUNC(name)                                                       \
    static void name##_body(PPCContext& __restrict ctx, uint8_t* base);         \
    PPC_FUNC(__imp__##name) {                                                   \
        net_trace_call(#name, ctx);                                             \
        name##_body(ctx, base);                                                 \
    }                                                                           \
    static void name##_body(PPCContext& __restrict ctx, uint8_t* base)

namespace {
constexpr uint32_t X_WSAENETDOWN = 10050, X_WSAEINVAL = 10022, X_WSAENOTSOCK = 10038, X_WSAHOST_NOT_FOUND = 11001,
                   X_WSAEFAULT = 10014, X_WSAEMFILE = 10024;
constexpr uint32_t X_SOCKET_ERROR = 0xFFFFFFFF, INVALID_SOCKET_G = 0xFFFFFFFF;
constexpr uint32_t X_IPPROTO_TCP = 6, X_IPPROTO_UDP = 17, X_IPPROTO_VDP = 254;
constexpr uint32_t X_SOCK_STREAM = 1, X_SOCK_DGRAM = 2;
thread_local uint32_t t_last_error = 0;

bool verbose();
void fail(PPCContext& ctx, uint32_t err, uint32_t result = X_SOCKET_ERROR) {
    t_last_error = err;
    ctx.r3.u64 = result;
    static int logged;
    if (err != 10035 && verbose() && logged < 200) {   // (WSAEWOULDBLOCK: a poll with nothing waiting)
        logged++;
        log_info("net: a call on socket %x failed: error %u (from %08llx)", ctx.r4.u32, err, (unsigned long long)ctx.lr);
    }
}

bool net_on() {
    static const bool on = [] {
        const char* v = getenv("VEGAS_NET");
        return !(v && (!strcmp(v, "off") || !strcmp(v, "0")));
    }();
    return on;
}

// ------------------------------------------------------------- this PC --
struct Local {
    uint32_t ip = 0x7F000001;        // (host order)
    uint8_t mac[6] = {};
};
Local& local() {
    static Local l = [] {
        Local r;
#ifdef _WIN32
        WSADATA w;
        WSAStartup(MAKEWORD(2, 2), &w);
#endif
        if (const char* v = getenv("VEGAS_NET_IP")) {
            in_addr a{};
            if (inet_pton(AF_INET, v, &a) == 1) r.ip = ntohl(a.s_addr);
        } else {
            // (the address the PC would use to reach the internet: a UDP
            // socket "connected" sends nothing)
            hsock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s != HOST_INVALID) {
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = htons(53);
                inet_pton(AF_INET, "8.8.8.8", &to.sin_addr);
                if (connect(s, (sockaddr*)&to, sizeof to) == 0) {
                    sockaddr_in me{};
                    socklen_t n = sizeof me;
                    if (getsockname(s, (sockaddr*)&me, &n) == 0 && me.sin_addr.s_addr) r.ip = ntohl(me.sin_addr.s_addr);
                }
                host_close(s);
            }
        }
        // (a made-up MAC, the same on every run of this PC and different
        // between PCs: a hash of the address and the machine's name; the
        // locally administered bit set. The game keys players by it.)
        char name[256] = "vegaslink";
        gethostname(name, sizeof name - 1);
        uint64_t h = 1469598103934665603ull ^ r.ip;
        for (const char* p = name; *p; p++) h = (h ^ (uint8_t)*p) * 1099511628211ull;
        for (int i = 0; i < 6; i++) r.mac[i] = (uint8_t)(h >> (8 * i));
        r.mac[0] = (uint8_t)((r.mac[0] & 0xFC) | 0x02);
        log_info("net: this PC is %u.%u.%u.%u, %02x:%02x:%02x:%02x:%02x:%02x%s", r.ip >> 24, (r.ip >> 16) & 255, (r.ip >> 8) & 255,
                 r.ip & 255, r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5], net_on() ? "" : " (network off: VEGAS_NET)");
        return r;
    }();
    return l;
}

// XNADDR: ina @0, inaOnline @4, wPortOnline @8, abEnet[6] @10, abOnline[20] @16 (36 bytes)
// (with the crossplay bridge on, the MAC is 02 56 <bridge token>: the host
// console's plugin knows a PC by it - xbox360/plugin)
const uint8_t* own_mac() {
    static uint8_t m[6];
    static const bool once = [] {
        memcpy(m, local().mac, 6);
        if (bridge::enabled()) {
            const uint32_t t = bridge::own_token();
            m[0] = 0x02;
            m[1] = 0x56;
            for (int i = 0; i < 4; i++) m[2 + i] = (uint8_t)(t >> (24 - 8 * i));
        }
        return true;
    }();
    (void)once;
    return m;
}
void write_own_xnaddr(uint32_t p) {
    memset(g_base + p, 0, 36);
    g_w32(p, local().ip);
    memcpy(g_base + p + 10, own_mac(), 6);
}

// the peers the game told us of (XNetXnAddrToInAddr): their XNADDR and session key id
struct Peer { uint8_t xnaddr[36]; uint8_t kid[8]; };
std::mutex g_peers_lock;
std::unordered_map<uint32_t, Peer> g_peers;   // (by IP, host order)

// ------------------------------------------------------------- sockets --
struct Sock {
    hsock_t h = HOST_INVALID;
    bool udp = false, vdp = false;
    uint16_t port = 0;               // (its bound port, host order; 0 = not known yet)
};
std::mutex g_socks_lock;
std::unordered_map<uint32_t, Sock> g_socks;
uint32_t g_next_sock = 0x100;

bool sock_of(uint32_t id, Sock& out) {
    std::lock_guard<std::mutex> lk(g_socks_lock);
    auto it = g_socks.find(id);
    if (it == g_socks.end()) return false;
    out = it->second;
    return true;
}
#define SOCK_OR_FAIL(id, s)                       \
    Sock s;                                       \
    if (!sock_of(id, s)) { fail(ctx, X_WSAENOTSOCK); return; }

// a socket's own port (bound, or implicitly on its first send), kept
uint16_t port_of(uint32_t id, Sock& s) {
    if (s.port) return s.port;
    sockaddr_in a{};
    socklen_t n = sizeof a;
    if (getsockname(s.h, (sockaddr*)&a, &n) != 0 || !a.sin_port) return 0;
    s.port = ntohs(a.sin_port);
    std::lock_guard<std::mutex> lk(g_socks_lock);
    auto it = g_socks.find(id);
    if (it != g_socks.end()) it->second.port = s.port;
    return s.port;
}

// a guest sockaddr_in (family big-endian; port and address in network order, as on the wire)
sockaddr_in from_guest(uint32_t p) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    memcpy(&a.sin_port, g_base + p + 2, 2);
    memcpy(&a.sin_addr, g_base + p + 4, 4);
    return a;
}
void to_guest(uint32_t p, uint32_t len_p, const sockaddr_in& a) {
    if (!p) return;
    g_w16(p, 2);
    memcpy(g_base + p + 2, &a.sin_port, 2);
    memcpy(g_base + p + 4, &a.sin_addr, 4);
    memset(g_base + p + 8, 0, 8);
    if (len_p) g_w32(len_p, 16);
}
std::string addr_text(const sockaddr_in& a) {
    const uint32_t ip = ntohl(a.sin_addr.s_addr);
    char b[32];
    snprintf(b, sizeof b, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255, ntohs(a.sin_port));
    return b;
}
bool verbose() {
    static const bool v = getenv("VEGAS_NET_LOG") != nullptr;
    return v;
}
}  // namespace
void net_trace_call(const char* name, const PPCContext& ctx) {
    if (!verbose()) return;
    static std::mutex m;
    static std::unordered_map<std::string, uint32_t> counts;
    uint32_t n;
    {
        std::lock_guard<std::mutex> lk(m);
        n = ++counts[name];
    }
    if (n <= 30 || n % 1000 == 0)
        log_info("net: call %s(%x, %x, %x, %x) #%u from %08llx", name, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, n,
                 (unsigned long long)ctx.lr);
}
namespace {
}  // namespace

// (for the sessions in xam_content.cpp)
bool net_enabled() { return net_on(); }
void net_own_xnaddr(uint32_t p) { write_own_xnaddr(p); }

// ------------------------------------------------------------ the stack --
KERNEL_FUNC(NetDll_WSAStartup) {               // (Caller, Version, *WSADATA)
    local();
    if (net_on()) bridge::start();
    if (ctx.r5.u32) {
        memset(g_base + ctx.r5.u32, 0, 0x190);
        g_w16(ctx.r5.u32, 0x0202);
        g_w16(ctx.r5.u32 + 2, 0x0202);
    }
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_WSACleanup) { ctx.r3.u64 = 0; }
KERNEL_FUNC(NetDll_WSAGetLastError) { ctx.r3.u64 = t_last_error; }
KERNEL_FUNC(NetDll_WSACreateEvent) {
    // (an event object, as the game waits on it with the kernel's calls)
    PPCContext c = ctx;
    const uint32_t ph = guest_alloc(4);
    c.r3.u64 = ph;
    c.r4.u64 = 0;
    c.r5.u64 = 0;                                // (notification event, unset)
    c.r6.u64 = 0;
    __imp__NtCreateEvent(c, base);
    ctx.r3.u64 = g_r32(ph);
}
KERNEL_FUNC(NetDll_XNetStartup) { local(); ctx.r3.u64 = 0; }
KERNEL_FUNC(NetDll_XNetCleanup) { ctx.r3.u64 = 0; }
// XNET_ETHERNET_LINK_ACTIVE | 100MBPS | FULL_DUPLEX
KERNEL_FUNC(NetDll_XNetGetEthernetLinkStatus) { ctx.r3.u64 = net_on() ? 0x0B : 0; }
// XNetGetTitleXnAddr(Caller, *XNADDR): ETHERNET | STATIC | GATEWAY | DNS - a LAN, not Live
KERNEL_FUNC(NetDll_XNetGetTitleXnAddr) {
    if (!net_on()) {
        if (ctx.r4.u32) memset(g_base + ctx.r4.u32, 0, 36);
        ctx.r3.u64 = 1;                           // XNET_GET_XNADDR_NONE
        return;
    }
    if (ctx.r4.u32) write_own_xnaddr(ctx.r4.u32);
    // (VEGAS_FAKE_LIVE=1: also ONLINE, as the Xbox Live menu expects of a signed-in console; see xam.cpp)
    static const bool live = getenv("VEGAS_FAKE_LIVE") && getenv("VEGAS_FAKE_LIVE")[0] == '1';
    ctx.r3.u64 = 0x02 | 0x04 | 0x20 | 0x40 | (live ? 0x80 : 0);
}
// XNET_CONNECT_STATUS_CONNECTED (no secure handshake here: reachable at once)
static bool host_stale(uint32_t ip);
// XNetGetConnectStatus(Caller, IN_ADDR): connected (2), or lost (3) - a host whose game has ended (HostReg)
KERNEL_FUNC(NetDll_XNetGetConnectStatus) {
    ctx.r3.u64 = net_on() && !host_stale(ctx.r4.u32) ? 2 : 3;
}
// XNetRandom(Caller, *Buffer, Length)
KERNEL_FUNC(NetDll_XNetRandom) {
    static thread_local std::mt19937 rng{std::random_device{}()};
    for (uint32_t i = 0; i < ctx.r5.u32; i++) g_base[ctx.r4.u32 + i] = (uint8_t)rng();
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(XNetLogonGetTitleID) { ctx.r3.u64 = 0x555307D6; }

// ------------------------------------------------------- keys, addresses --
// XNetCreateKey(Caller, *XNKID, *XNKEY): a System Link key (XNKID's top nibble 0)
KERNEL_FUNC(NetDll_XNetCreateKey) {
    if (!net_on()) { fail(ctx, X_WSAENETDOWN); return; }
    static std::mt19937_64 rng{std::random_device{}()};
    const uint64_t kid = rng() & 0x0FFFFFFFFFFFFFFFull;
    g_w64(ctx.r4.u32, kid);
    for (int i = 0; i < 16; i += 8) g_w64(ctx.r5.u32 + i, rng());
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_XNetRegisterKey) { ctx.r3.u64 = net_on() ? 0 : X_WSAENETDOWN; }
KERNEL_FUNC(NetDll_XNetUnregisterKey) { ctx.r3.u64 = 0; }
// A 360 host reached through the bridge, as the game registered it: the host generation it was registered in
// (bridge::host_generation) and the sessions (XNKIDs) it was registered for then. When the host's game
// restarts or goes, its generation moves on: the connection reads as lost (XNetGetConnectStatus) and sends to
// it are dropped, until the game registers the host again for a session it didn't have before - a new join.
struct HostReg {
    uint32_t gen = 0;
    std::vector<uint64_t> kids;
};
static std::mutex g_hostreg_lock;
static std::map<uint32_t, HostReg> g_hostreg;      // (by IP, as the game sees it: 0xC0A801BB)

static void host_registered(uint32_t ip, uint32_t kid_ptr) {
    if (!bridge::enabled() || !bridge::is_host(htonl(ip))) return;
    const uint32_t gen = bridge::host_generation();
    const uint64_t kid = kid_ptr ? (uint64_t)g_r32(kid_ptr) << 32 | g_r32(kid_ptr + 4) : 0;
    std::lock_guard<std::mutex> lk(g_hostreg_lock);
    auto [it, fresh] = g_hostreg.try_emplace(ip);
    HostReg& r = it->second;
    if (fresh) r.gen = gen;
    if (r.gen == gen) {
        if (kid && std::find(r.kids.begin(), r.kids.end(), kid) == r.kids.end()) r.kids.push_back(kid);
    } else if (kid && std::find(r.kids.begin(), r.kids.end(), kid) == r.kids.end()) {
        r.gen = gen;                                                     // (a new join)
        r.kids.assign(1, kid);
        log_info("net: joined the host's new game");
    }
}

static bool host_stale(uint32_t ip) {
    std::lock_guard<std::mutex> lk(g_hostreg_lock);
    const auto it = g_hostreg.find(ip);
    return it != g_hostreg.end() && it->second.gen != bridge::host_generation();
}

KERNEL_FUNC(NetDll_XNetUnregisterInAddr) { ctx.r3.u64 = 0; }
KERNEL_FUNC(NetDll_XNetConnect) { ctx.r3.u64 = net_on() ? 0 : X_WSAENETDOWN; }
// XNetXnAddrToInAddr(Caller, *XNADDR, *XNKID, *IN_ADDR): on a LAN, the peer's own IP
KERNEL_FUNC(NetDll_XNetXnAddrToInAddr) {
    if (!net_on()) { fail(ctx, X_WSAENETDOWN); return; }
    const uint32_t xna = ctx.r4.u32, kid = ctx.r5.u32, out = ctx.r6.u32;
    uint32_t ip = g_r32(xna);
    if (memcmp(g_base + xna + 10, own_mac(), 6) == 0) ip = local().ip;     // (ourselves)
    else {
        Peer p{};
        memcpy(p.xnaddr, g_base + xna, 36);
        if (kid) memcpy(p.kid, g_base + kid, 8);
        std::lock_guard<std::mutex> lk(g_peers_lock);
        g_peers[ip] = p;
    }
    host_registered(ip, kid);
    if (verbose()) log_info("net: XNetXnAddrToInAddr -> %u.%u.%u.%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    g_w32(out, ip);
    ctx.r3.u64 = 0;
}
// XNetInAddrToXnAddr(Caller, IN_ADDR, *XNADDR, *XNKID)
KERNEL_FUNC(NetDll_XNetInAddrToXnAddr) {
    if (!net_on()) { fail(ctx, X_WSAEINVAL); return; }
    const uint32_t ip = ctx.r4.u32, xna = ctx.r5.u32, kid = ctx.r6.u32;
    if (xna) memset(g_base + xna, 0, 36);
    if (kid) memset(g_base + kid, 0, 8);
    if (ip == local().ip || ip == 0x7F000001 || ip == 0xFFFFFFFF) {
        if (xna) write_own_xnaddr(xna);
        ctx.r3.u64 = 0;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_peers_lock);
        auto it = g_peers.find(ip);
        if (it != g_peers.end()) {
            if (xna) memcpy(g_base + xna, it->second.xnaddr, 36);
            if (kid) memcpy(g_base + kid, it->second.kid, 8);
            ctx.r3.u64 = 0;
            return;
        }
    }
    if (xna) g_w32(xna, ip);                     // (known only by its IP)
    ctx.r3.u64 = 0;
}
// XNetXnAddrToMachineId(Caller, *XNADDR, *MachineId)
KERNEL_FUNC(NetDll_XNetXnAddrToMachineId) {
    uint64_t id = 0xFA00000000000000ull;
    for (int i = 0; i < 6; i++) id |= (uint64_t)g_base[ctx.r4.u32 + 10 + i] << (8 * (5 - i));
    g_w64(ctx.r5.u32, id);
    ctx.r3.u64 = 0;
}
// (Xbox Live's servers, names and quality-of-service probes: online only)
KERNEL_FUNC(NetDll_XNetServerToInAddr) { fail(ctx, X_WSAENETDOWN); }
KERNEL_FUNC(NetDll_XNetTsAddrToInAddr) { fail(ctx, X_WSAENETDOWN); }
// XNetDnsLookup(Caller, *Name, hEvent, **XNDNS): not offered (the game's online services are gone) - logged
KERNEL_FUNC(NetDll_XNetDnsLookup) {
    std::string name;
    for (uint32_t p = ctx.r4.u32; p && g_base[p] && name.size() < 128; p++) name.push_back((char)g_base[p]);
    log_info("net: XNetDnsLookup(\"%s\"): not offered", name.c_str());
    fail(ctx, X_WSAHOST_NOT_FOUND);
}
KERNEL_FUNC(NetDll_XNetQosListen) { ctx.r3.u64 = 0; }
// XNetQosLookup(Caller, cxna, apxna, apxnkid, apxnkey, cina, aina, adwServiceId, | stack: cProbes,
// dwBitsPerSec, dwFlags, hEvent, ppxnqos): the console host's session answers at once, with the QoS data
// its plugin reported (bridge::host_party_qos), for the Xbox Live menu's join; anything else, not contacted
KERNEL_FUNC(NetDll_XNetQosLookup) {
    const uint32_t n = ctx.r4.u32, kids = ctx.r6.u32, ngw = ctx.r8.u32, sp = ctx.r1.u32;
    const uint32_t probes = g_r32(sp + 0x54), ev = g_r32(sp + 0x6C), out = g_r32(sp + 0x74);
    if (!out) { fail(ctx, X_WSAEINVAL); return; }
    const uint32_t count = n + ngw;
    const uint32_t q = guest_alloc(8 + 0x18 * std::max<uint32_t>(count, 1));
    memset(g_base + q, 0, 8 + 0x18 * std::max<uint32_t>(count, 1));
    g_w32(q, count);                                       // cxnqos (all done), cxnqosPending 0
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t r = q + 8 + 0x18 * i;
        std::vector<uint8_t> data;
        const bool host = i < n && kids && bridge::host_party_qos(g_base + g_r32(kids + 4 * i), data);
        uint8_t flags = 0x01;                              // COMPLETE
        if (host) {
            flags |= 0x02;                                 // TARGET_CONTACTED
            g_w16(r + 2, probes ? probes : 1);             // probes sent / received
            g_w16(r + 4, probes ? probes : 1);
            g_w16(r + 12, 30);                             // RTT min / median (ms)
            g_w16(r + 14, 30);
            g_w32(r + 16, 5u << 20);                       // up / down bits a second
            g_w32(r + 20, 5u << 20);
            if (!data.empty()) {
                const uint32_t d = guest_alloc((uint32_t)data.size());
                memcpy(g_base + d, data.data(), data.size());
                g_w16(r + 6, (uint16_t)data.size());
                g_w32(r + 8, d);
                flags |= 0x08;                             // DATA_RECEIVED
            }
        }
        g_base[r] = flags;
        static std::atomic<int> logged{0};
        if (logged++ < 24) log_info("net: QoS lookup %u/%u: %s (%zu bytes of data)", i + 1, count,
                 host ? "the console host's session" : "not reached", data.size());
    }
    g_w32(out, q);
    if (ev) {
        PPCContext c = ctx;
        c.r3.u64 = ev;
        c.r4.u64 = 0;
        __imp__NtSetEvent(c, g_base);
    }
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_XNetDnsRelease) { ctx.r3.u64 = 0; }
// XNetQosRelease(Caller, *XNQOS)
KERNEL_FUNC(NetDll_XNetQosRelease) {
    if (const uint32_t q = ctx.r4.u32) {
        const uint32_t count = g_r32(q);
        for (uint32_t i = 0; i < count && i < 64; i++)
            if (const uint32_t d = g_r32(q + 8 + 0x18 * i + 8)) guest_free(d);
        guest_free(q);
    }
    ctx.r3.u64 = 0;
}
// XNetInAddrToString(Caller, InAddr, *Buffer, Size)
KERNEL_FUNC(NetDll_XNetInAddrToString) {
    const uint32_t a = ctx.r4.u32;
    char s[16];
    snprintf(s, sizeof s, "%u.%u.%u.%u", a >> 24, (a >> 16) & 255, (a >> 8) & 255, a & 255);
    if (ctx.r6.u32 > strlen(s)) { strcpy((char*)g_base + ctx.r5.u32, s); ctx.r3.u64 = 0; }
    else fail(ctx, X_WSAEINVAL);
}

// --------------------------------------------------------------- sockets --
// socket(Caller, AF, Type, Protocol)
KERNEL_FUNC(NetDll_socket) {
    if (!net_on()) { fail(ctx, X_WSAENETDOWN, INVALID_SOCKET_G); return; }
    local();
    uint32_t type = ctx.r5.u32, proto = ctx.r6.u32;
    if (!type) type = (proto == X_IPPROTO_TCP) ? X_SOCK_STREAM : X_SOCK_DGRAM;
    const bool vdp = proto == X_IPPROTO_VDP;
    if (!proto || vdp) proto = type == X_SOCK_STREAM ? X_IPPROTO_TCP : X_IPPROTO_UDP;
    const bool udp = proto == X_IPPROTO_UDP;
    hsock_t h = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, udp ? IPPROTO_UDP : IPPROTO_TCP);
    if (h == HOST_INVALID) { fail(ctx, host_error(), INVALID_SOCKET_G); return; }
#ifdef _WIN32
    if (udp) {
        // (a datagram to a port nobody listens on is not an error on the
        // 360; on Windows the ICMP reply fails the next recvfrom)
        BOOL report = FALSE;
        DWORD n = 0;
        WSAIoctl(h, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &n, nullptr, nullptr);
    }
#endif
    uint32_t id;
    {
        std::lock_guard<std::mutex> lk(g_socks_lock);
        id = g_next_sock;
        g_next_sock += 4;
        g_socks[id] = Sock{h, udp, vdp};
    }
    log_info("net: socket %x (%s%s)", id, udp ? "UDP" : "TCP", vdp ? ", VDP" : "");
    ctx.r3.u64 = id;
}
KERNEL_FUNC(NetDll_closesocket) {
    Sock s;
    {
        std::lock_guard<std::mutex> lk(g_socks_lock);
        auto it = g_socks.find(ctx.r4.u32);
        if (it == g_socks.end()) { fail(ctx, X_WSAENOTSOCK); return; }
        s = it->second;
        g_socks.erase(it);
    }
    host_close(s.h);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_shutdown) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    if (shutdown(s.h, (int)ctx.r5.u32) != 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = 0;
}
// bind(Caller, s, *name, namelen)
KERNEL_FUNC(NetDll_bind) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a = from_guest(ctx.r5.u32);
    if (ntohl(a.sin_addr.s_addr) == local().ip) a.sin_addr.s_addr = INADDR_ANY;   // (any interface: broadcasts too)
    if (s.udp) {
        int on = 1;
        setsockopt(s.h, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof on);
    }
    if (bind(s.h, (sockaddr*)&a, sizeof a) != 0) {
        log_info("net: bind %x to %s failed (%d)", ctx.r4.u32, addr_text(a).c_str(), host_error());
        fail(ctx, host_error());
        return;
    }
    log_info("net: bind %x to %s", ctx.r4.u32, addr_text(a).c_str());
    port_of(ctx.r4.u32, s);
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_connect) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a = from_guest(ctx.r5.u32);
    uint8_t slot = 0;
    if (s.udp && bridge::enabled()) bridge::redirect(a, slot);   // (no header on send(): the bridge adds the relay's)
    if (connect(s.h, (const sockaddr*)&a, sizeof a) != 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(NetDll_listen) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    if (listen(s.h, (int)ctx.r5.u32) != 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = 0;
}
// accept(Caller, s, *addr, *addrlen)
KERNEL_FUNC(NetDll_accept) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a{};
    socklen_t n = sizeof a;
    hsock_t h = accept(s.h, (sockaddr*)&a, &n);
    if (h == HOST_INVALID) { fail(ctx, host_error(), INVALID_SOCKET_G); return; }
    uint32_t id;
    {
        std::lock_guard<std::mutex> lk(g_socks_lock);
        id = g_next_sock;
        g_next_sock += 4;
        g_socks[id] = Sock{h, false, false};
    }
    to_guest(ctx.r5.u32, ctx.r6.u32, a);
    ctx.r3.u64 = id;
}
// send(Caller, s, *buf, len, flags)
KERNEL_FUNC(NetDll_send) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    const int n = (int)send(s.h, (const char*)g_base + ctx.r5.u32, (int)ctx.r6.u32, 0);
    if (n < 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = (uint32_t)n;
}
// recv(Caller, s, *buf, len, flags)
KERNEL_FUNC(NetDll_recv) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    const int n = (int)recv(s.h, (char*)g_base + ctx.r5.u32, (int)ctx.r6.u32, (int)(ctx.r7.u32 & 2));   // (MSG_PEEK)
    if (n < 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = (uint32_t)n;
}
// sendto(Caller, s, *buf, len, flags, *to, tolen)
KERNEL_FUNC(NetDll_sendto) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    int n;
    if (ctx.r8.u32) {
        sockaddr_in a = from_guest(ctx.r8.u32);
        const uint16_t to_port = ntohs(a.sin_port);
        uint8_t slot = 0;
        if (s.udp && bridge::enabled() && host_stale(ntohl(a.sin_addr.s_addr))) {
            // (to a host whose game has ended: dropped, as a lost connection's packets would be)
            static std::atomic<int> told{0};
            if (told++ % 500 == 0) log_info("net: not sending to the host's ended game");
            ctx.r3.u64 = ctx.r6.u32;
            return;
        }
        if (s.udp && bridge::enabled() && bridge::redirect(a, slot)) {
            // (to a 360 host, through the relay: the XB header, then the datagram)
            if (!port_of(ctx.r4.u32, s)) {                // (bound implicitly by a first send)
                sockaddr_in any{};
                any.sin_family = AF_INET;
                bind(s.h, (sockaddr*)&any, sizeof any);
                port_of(ctx.r4.u32, s);
            }
            static thread_local std::string pkt;
            pkt.assign(bridge::HEADER, '\0');
            bridge::header((uint8_t*)&pkt[0], s.port, s.vdp, slot);
            // (then the port it's for on the console: the header carries only ours, and
            // Vegas' ports differ between the ends - xbox360/plugin takes it off)
            pkt.push_back((char)(to_port >> 8));
            pkt.push_back((char)to_port);
            pkt.append((const char*)g_base + ctx.r5.u32, ctx.r6.u32);
            if (fuzz::send_on()) {                        // (VEGAS_FUZZ=send: a stress test of the console)
                const size_t at = bridge::HEADER + 2;
                pkt.resize(at + std::max<size_t>(ctx.r6.u32, 1400));
                pkt.resize(at + fuzz::mutate(false, to_port, (uint8_t*)&pkt[at], ctx.r6.u32, pkt.size() - at));
            }
            bridge::seal((uint8_t*)&pkt[0], pkt.size());
            n = (int)sendto(s.h, pkt.data(), (int)pkt.size(), 0, (const sockaddr*)&a, sizeof a);
            if (n >= 0) n = (int)ctx.r6.u32;
            if (verbose()) log_info("net: sendto %x %u bytes to the relay (host slot %u)%s", ctx.r4.u32, ctx.r6.u32, slot, n < 0 ? " FAILED" : "");
            if (n < 0) { fail(ctx, host_error()); return; }
            ctx.r3.u64 = (uint32_t)n;
            return;
        }
        n = (int)sendto(s.h, (const char*)g_base + ctx.r5.u32, (int)ctx.r6.u32, 0, (const sockaddr*)&a, sizeof a);
        if (verbose()) log_info("net: sendto %x %u bytes to %s%s", ctx.r4.u32, ctx.r6.u32, addr_text(a).c_str(), n < 0 ? " FAILED" : "");
    } else {
        n = (int)send(s.h, (const char*)g_base + ctx.r5.u32, (int)ctx.r6.u32, 0);
    }
    if (n < 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = (uint32_t)n;
}
// recvfrom(Caller, s, *buf, len, flags, *from, *fromlen)
KERNEL_FUNC(NetDll_recvfrom) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a{};
    socklen_t al = sizeof a;
    int n;
    if (s.udp && bridge::enabled()) {
        // (a datagram from the relay: its framing dropped, presented as the
        // 360 host answering on this socket's own port)
        static thread_local std::string buf;
        buf.resize(ctx.r6.u32 + bridge::HEADER + 2);
        n = (int)recvfrom(s.h, &buf[0], (int)buf.size(), (int)(ctx.r7.u32 & 2), (sockaddr*)&a, &al);
        if (n < 0) { fail(ctx, host_error()); return; }
        size_t strip = bridge::map_source(a, port_of(ctx.r4.u32, s), (const uint8_t*)buf.data(), (size_t)n);
        if (strip == bridge::DROP) { fail(ctx, 10035); return; }    // (unsigned: as if nothing had come)
        // (a VegasLink console host puts the port it sent from first: xbox360/plugin)
        if (strip == bridge::HEADER && n >= (int)strip + 2) {
            a.sin_port = htons((uint16_t)((uint8_t)buf[strip] << 8 | (uint8_t)buf[strip + 1]));
            strip += 2;
        }
        n = std::min<int>(n - (int)strip, (int)ctx.r6.u32);
        if (fuzz::recv_on() && strip == bridge::HEADER + 2 && n >= 0)   // (VEGAS_FUZZ=recv: from the host only)
            n = std::min<int>((int)fuzz::mutate(true, port_of(ctx.r4.u32, s), (uint8_t*)&buf[strip], (size_t)n,
                                                buf.size() - strip), (int)ctx.r6.u32);
        memcpy(g_base + ctx.r5.u32, buf.data() + strip, (size_t)std::max(n, 0));
    } else {
        n = (int)recvfrom(s.h, (char*)g_base + ctx.r5.u32, (int)ctx.r6.u32, (int)(ctx.r7.u32 & 2), (sockaddr*)&a, &al);
        if (n < 0) { fail(ctx, host_error()); return; }
    }
    to_guest(ctx.r8.u32, ctx.r9.u32, a);
    if (verbose()) log_info("net: recvfrom %x %d bytes from %s", ctx.r4.u32, n, addr_text(a).c_str());
    ctx.r3.u64 = (uint32_t)n;
}
// select(Caller, nfds, *readfds, *writefds, *exceptfds, *timeout): guest fd_sets
// are { u32 count; u32 sockets[64] } big-endian, the timeout { s32 sec, usec }
KERNEL_FUNC(NetDll_select) {
    const uint32_t sets[3] = {ctx.r5.u32, ctx.r6.u32, ctx.r7.u32};
    fd_set host[3];
    std::unordered_map<hsock_t, uint32_t> back;
    int maxfd = 0;
    for (int k = 0; k < 3; k++) {
        FD_ZERO(&host[k]);
        if (!sets[k]) continue;
        const uint32_t n = std::min<uint32_t>(g_r32(sets[k]), 64);
        for (uint32_t i = 0; i < n; i++) {
            const uint32_t id = g_r32(sets[k] + 4 + 4 * i);
            Sock s;
            if (!sock_of(id, s)) continue;
            FD_SET(s.h, &host[k]);
            back[s.h] = id;
            maxfd = std::max(maxfd, (int)s.h + 1);
        }
    }
    timeval tv{}, *ptv = nullptr;
    if (ctx.r8.u32) {
        tv.tv_sec = (int32_t)g_r32(ctx.r8.u32);
        tv.tv_usec = (int32_t)g_r32(ctx.r8.u32 + 4);
        ptv = &tv;
    }
    const int r = select(maxfd, sets[0] ? &host[0] : nullptr, sets[1] ? &host[1] : nullptr, sets[2] ? &host[2] : nullptr, ptv);
    if (r < 0) { fail(ctx, host_error()); return; }
    for (int k = 0; k < 3; k++) {
        if (!sets[k]) continue;
        uint32_t out = 0;
        for (const auto& [h, id] : back)
            if (FD_ISSET(h, &host[k]) && out < 64) g_w32(sets[k] + 4 + 4 * out++, id);
        g_w32(sets[k], out);
    }
    ctx.r3.u64 = (uint32_t)r;
}
// setsockopt(Caller, s, level, optname, *optval, optlen)
KERNEL_FUNC(NetDll_setsockopt) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    const uint32_t level = ctx.r5.u32, name = ctx.r6.u32, val = ctx.r7.u32, len = ctx.r8.u32;
    int hl = -1, hn = -1;
    if (level == 0xFFFF) {
        hl = SOL_SOCKET;
        switch (name) {
            case 0x0004: hn = SO_REUSEADDR; break;
            case 0x0020: hn = SO_BROADCAST; break;
            case 0x0080: hn = SO_LINGER; break;
            case 0x1001: hn = SO_SNDBUF; break;
            case 0x1002: hn = SO_RCVBUF; break;
            case 0x1005: hn = SO_SNDTIMEO; break;
            case 0x1006: hn = SO_RCVTIMEO; break;
            default: break;
        }
    } else if (level == X_IPPROTO_TCP && name == 1) {
        hl = IPPROTO_TCP;
        hn = TCP_NODELAY;
    }
    if (hn < 0) {                                // (the 360's own options - VDP, security: nothing to do here)
        if (verbose()) log_info("net: setsockopt %x level %x option %x: ignored", ctx.r4.u32, level, name);
        ctx.r3.u64 = 0;
        return;
    }
    int r;
    if (hn == SO_LINGER && len >= 4) {
        linger l{};
        l.l_onoff = g_r16(val);
        l.l_linger = g_r16(val + 2);
        r = setsockopt(s.h, hl, hn, (const char*)&l, sizeof l);
    } else {
        const int v = len >= 4 ? (int)g_r32(val) : len >= 1 ? g_base[val] : 0;
        r = setsockopt(s.h, hl, hn, (const char*)&v, sizeof v);
    }
    if (r != 0) { fail(ctx, host_error()); return; }
    ctx.r3.u64 = 0;
}
// getsockopt(Caller, s, level, optname, *optval, *optlen)
KERNEL_FUNC(NetDll_getsockopt) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    const uint32_t level = ctx.r5.u32, name = ctx.r6.u32, val = ctx.r7.u32, lenp = ctx.r8.u32;
    int v = 0;
    if (level == 0xFFFF) {
        int hn = -1;
        switch (name) {
            case 0x0004: hn = SO_REUSEADDR; break;
            case 0x0020: hn = SO_BROADCAST; break;
            case 0x1001: hn = SO_SNDBUF; break;
            case 0x1002: hn = SO_RCVBUF; break;
            case 0x1008: v = s.udp ? X_SOCK_DGRAM : X_SOCK_STREAM; break;   // SO_TYPE
            default: break;
        }
        if (hn >= 0) {
            socklen_t n = sizeof v;
            getsockopt(s.h, SOL_SOCKET, hn, (char*)&v, &n);
        }
    }
    if (val) g_w32(val, (uint32_t)v);
    if (lenp) g_w32(lenp, 4);
    ctx.r3.u64 = 0;
}
// getsockname(Caller, s, *name, *namelen)
KERNEL_FUNC(NetDll_getsockname) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a{};
    socklen_t n = sizeof a;
    if (getsockname(s.h, (sockaddr*)&a, &n) != 0) { fail(ctx, host_error()); return; }
    to_guest(ctx.r5.u32, ctx.r6.u32, a);
    ctx.r3.u64 = 0;
}
// getpeername(Caller, s, *name, *namelen): a connected socket's peer (the title update's game asks)
KERNEL_FUNC(NetDll_getpeername) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    sockaddr_in a{};
    socklen_t n = sizeof a;
    if (getpeername(s.h, (sockaddr*)&a, &n) != 0) { fail(ctx, host_error()); return; }
    to_guest(ctx.r5.u32, ctx.r6.u32, a);
    ctx.r3.u64 = 0;
}
// ioctlsocket(Caller, s, cmd, *arg): FIONBIO, FIONREAD
KERNEL_FUNC(NetDll_ioctlsocket) {
    SOCK_OR_FAIL(ctx.r4.u32, s);
    const uint32_t cmd = ctx.r5.u32, argp = ctx.r6.u32;
    if (cmd == 0x8004667E) {                     // FIONBIO
        const uint32_t on = argp ? g_r32(argp) : 0;
#ifdef _WIN32
        u_long v = on;
        if (ioctlsocket(s.h, FIONBIO, &v) != 0) { fail(ctx, host_error()); return; }
#else
        const int fl = fcntl(s.h, F_GETFL, 0);
        fcntl(s.h, F_SETFL, on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK));
#endif
        if (verbose()) log_info("net: ioctlsocket %x FIONBIO %u", ctx.r4.u32, on);
        ctx.r3.u64 = 0;
        return;
    }
    if (cmd == 0x4004667F) {                     // FIONREAD
#ifdef _WIN32
        u_long v = 0;
        ioctlsocket(s.h, FIONREAD, &v);
#else
        int v = 0;
        ioctl(s.h, FIONREAD, &v);
#endif
        if (argp) g_w32(argp, (uint32_t)v);
        ctx.r3.u64 = 0;
        return;
    }
    fail(ctx, X_WSAEINVAL);
}
// inet_addr(String): the 360's takes no caller ID
KERNEL_FUNC(NetDll_inet_addr) {
    unsigned a, b, c, d;
    const char* s = (const char*)g_base + ctx.r3.u32;
    ctx.r3.u64 = sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 && a < 256 && b < 256 && c < 256 && d < 256
                     ? (a << 24 | b << 16 | c << 8 | d)
                     : 0xFFFFFFFFu;
}

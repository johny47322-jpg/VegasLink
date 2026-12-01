// xam.cpp - the system's title services (xam.xex exports): the console's
// settings, the signed-in profile, notifications, launch data. One local
// player, signed in offline, on an English 720p console.
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <cstdio>
#include <string>

#include "ppc_recomp_shared.h"
#include "player.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace {
constexpr uint32_t X_ERROR_SUCCESS = 0, X_ERROR_NO_SUCH_USER = 0x525, X_ERROR_NOT_FOUND = 0x490,
                   X_ERROR_INSUFFICIENT_BUFFER = 0x7A;
// The player: a gamertag and an offline XUID (0xE...) of this PC's own, so two PCs in one System Link match are
// two players (the same XUID on both made them one). Both from the data folder's player.txt (player.h: the
// setup window sets the name; the XUID is pinned once and never changes, so saves stay the player's).
// vegaslink.env's VEGAS_GAMERTAG (15 characters at most) and VEGAS_XUID (hex) override them, for testing.
struct Player { uint64_t xuid; std::string name; };
const Player& the_player() {
    static const Player p = [] {
        const player::File f = player::load_pinned();
        Player r{f.xuid, f.name};
        if (const char* g = getenv("VEGAS_GAMERTAG"); g && *g) r.name = g;
        if (r.name.empty()) r.name = "Player";
        if (r.name.size() > 15) r.name.resize(15);
        if (const char* x = getenv("VEGAS_XUID"); x && *x) r.xuid = strtoull(x, nullptr, 16);
        log_info("player: %s, XUID %016llx", r.name.c_str(), (unsigned long long)r.xuid);
        return r;
    }();
    return p;
}
#define PLAYER_XUID (the_player().xuid)
#define PLAYER_NAME (the_player().name.c_str())

uint32_t g_execution_id;                // XEX_EXECUTION_ID, made once
std::mutex g_launch_lock;
std::string g_launch_data;              // XamLoaderSetLaunchData, for the next title (kept for this run)
}  // namespace

uint64_t player_xuid() { return PLAYER_XUID; }

// ------------------------------------------------------------- console --
KERNEL_FUNC(XGetAVPack) { ctx.r3.u64 = 6; }                 // HDMI
KERNEL_FUNC(XGetGameRegion) { ctx.r3.u64 = 0xFFFF; }        // (every region)
KERNEL_FUNC(XGetLanguage) { ctx.r3.u64 = 1; }               // English
// XGetVideoMode(*XVIDEO_MODE): width, height, interlaced, widescreen, HD, refresh (float), standard
KERNEL_FUNC(XGetVideoMode) {
    const uint32_t m = ctx.r3.u32;
    memset(g_base + m, 0, 0x30);
    g_w32(m + 0, 1280);
    g_w32(m + 4, 720);
    g_w32(m + 8, 0);
    g_w32(m + 12, 1);
    g_w32(m + 16, 1);
    const float hz = 60.0f;
    uint32_t bits;
    memcpy(&bits, &hz, 4);
    g_w32(m + 20, bits);
    g_w32(m + 24, 1);                                        // NTSC-M
}
KERNEL_FUNC(XamGetSystemVersion) { ctx.r3.u64 = 0x20096B00; }   // (a 2.0 dashboard)
// XamGetExecutionId(**XEX_EXECUTION_ID): the title's, from its header
KERNEL_FUNC(XamGetExecutionId) {
    if (!g_execution_id) {
        g_execution_id = guest_alloc(0x18);
        g_w32(g_execution_id + 12, 0x555307D6);              // TitleID (the rest: zero)
    }
    g_w32(ctx.r3.u32, g_execution_id);
    ctx.r3.u64 = 0;
}

// ------------------------------------------------------------ profiles --
// signed in locally; VEGAS_FAKE_LIVE=1: as signed in to Xbox Live (2), so the game's Xbox Live menu opens - for
// finding out what its online play asks for. Nothing here reaches Microsoft's service: the network layer answers.
KERNEL_FUNC(XamUserGetSigninState) {
    static const bool live = getenv("VEGAS_FAKE_LIVE") && getenv("VEGAS_FAKE_LIVE")[0] == '1';
    ctx.r3.u64 = ctx.r3.u32 == 0 ? (live ? 2 : 1) : 0;
    static int logged;
    if (live && logged++ < 3) log_info("xam: XamUserGetSigninState -> 2 (VEGAS_FAKE_LIVE)");
}
// XamUserGetXUID(UserIndex, Type, *Xuid)
KERNEL_FUNC(XamUserGetXUID) {
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = X_ERROR_NO_SUCH_USER; return; }
    g_w64(ctx.r5.u32, PLAYER_XUID);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamUserGetName(UserIndex, *Buffer, BufferSize)
KERNEL_FUNC(XamUserGetName) {
    if (ctx.r3.u32 != 0) { ctx.r3.u64 = X_ERROR_NO_SUCH_USER; return; }
    const uint32_t buf = ctx.r4.u32, size = ctx.r5.u32;
    if (size) {
        const size_t n = std::min<size_t>(strlen(PLAYER_NAME), size - 1);
        memcpy(g_base + buf, PLAYER_NAME, n);
        g_base[buf + n] = 0;
    }
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamUserCheckPrivilege(UserIndex, Privilege, *Result): everything allowed
KERNEL_FUNC(XamUserCheckPrivilege) {
    if (ctx.r3.u32 != 0 && ctx.r3.u32 != 0xFF) { ctx.r3.u64 = X_ERROR_NO_SUCH_USER; return; }
    g_w32(ctx.r5.u32, 1);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamUserAreUsersFriends(UserIndex, *Xuids, Count, *Result, Overlapped)
KERNEL_FUNC(XamUserAreUsersFriends) {
    if (ctx.r6.u32) g_w32(ctx.r6.u32, 0);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}

// ------------------------------------------------------- notifications --
// XamNotifyCreateListener(Mask (64-bit: the areas), MaxVersion): a listener, with what a console tells a new one
// waiting in it - who is signed in (XN_SYS_SIGNINCHANGED, the users' mask: player 1). Games learn the sign-in
// from that: without it Vegas says nobody is signed in and won't save.
namespace {
struct Listener { uint64_t mask; std::deque<std::pair<uint32_t, uint32_t>> queue; };
std::mutex g_notify_lock;
std::map<uint32_t, Listener> g_listeners;
uint32_t g_next_listener = 0xF7000004;
constexpr uint32_t XN_SYS_SIGNINCHANGED = 0x0000000A;
}  // namespace

KERNEL_FUNC(XamNotifyCreateListener) {
    std::lock_guard<std::mutex> lk(g_notify_lock);
    const uint32_t h = g_next_listener;
    g_next_listener += 4;
    Listener& l = g_listeners[h];
    l.mask = ctx.r3.u64;
    if (l.mask & 1) {                                                   // (XNOTIFY_SYSTEM)
        // (only that: a storage-change notification makes Vegas think the profile's device was pulled out)
        l.queue.push_back({XN_SYS_SIGNINCHANGED, 1});
    }
    log_info("xam: notification listener %08x (areas %llx): the player is signed in", h,
             (unsigned long long)l.mask);
    ctx.r3.u64 = h;
}
// XNotifyGetNext(Handle, MatchId, *Id, *Param): the next notification (that one, if MatchId), TRUE; else FALSE
KERNEL_FUNC(XNotifyGetNext) {
    const uint32_t h = ctx.r3.u32, match = ctx.r4.u32, pid = ctx.r5.u32, pparam = ctx.r6.u32;
    std::lock_guard<std::mutex> lk(g_notify_lock);
    const auto it = g_listeners.find(h);
    if (it != g_listeners.end()) {
        auto& q = it->second.queue;
        for (auto n = q.begin(); n != q.end(); ++n) {
            if (match && n->first != match) continue;
            if (pid) g_w32(pid, n->first);
            if (pparam) g_w32(pparam, n->second);
            q.erase(n);
            ctx.r3.u64 = 1;
            return;
        }
    }
    if (pid) g_w32(pid, 0);
    if (pparam) g_w32(pparam, 0);
    ctx.r3.u64 = 0;
}

// --------------------------------------------------------- launch data --
// XamLoaderGetLaunchDataSize(*Size)
KERNEL_FUNC(XamLoaderGetLaunchDataSize) {
    std::lock_guard<std::mutex> lk(g_launch_lock);
    g_w32(ctx.r3.u32, (uint32_t)g_launch_data.size());
    ctx.r3.u64 = g_launch_data.empty() ? X_ERROR_NOT_FOUND : X_ERROR_SUCCESS;
}
// XamLoaderGetLaunchData(*Buffer, Size)
KERNEL_FUNC(XamLoaderGetLaunchData) {
    std::lock_guard<std::mutex> lk(g_launch_lock);
    if (g_launch_data.empty()) { ctx.r3.u64 = X_ERROR_NOT_FOUND; return; }
    if (ctx.r4.u32 < g_launch_data.size()) { ctx.r3.u64 = X_ERROR_INSUFFICIENT_BUFFER; return; }
    memcpy(g_base + ctx.r3.u32, g_launch_data.data(), g_launch_data.size());
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamLoaderSetLaunchData(*Data, Size)
KERNEL_FUNC(XamLoaderSetLaunchData) {
    std::lock_guard<std::mutex> lk(g_launch_lock);
    g_launch_data.assign((const char*)g_base + ctx.r3.u32, ctx.r4.u32);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// leaving the game for the dashboard or another title: the program ends
KERNEL_FUNC(XamLoaderTerminateTitle) {
    log_info("the game asked to quit (XamLoaderTerminateTitle)");
    fflush(stderr);
    std::_Exit(0);                  // (no destructors: other threads still run)
}
KERNEL_FUNC(XamLoaderLaunchTitle) {
    log_info("the game asked to launch another title (XamLoaderLaunchTitle): quitting");
    fflush(stderr);
    std::_Exit(0);                  // (no destructors: other threads still run)
}

// ------------------------------------------------------------- memory --
// XamAlloc(Flags, Size, *Address) / XamFree(Address)
KERNEL_FUNC(XamAlloc) {
    const uint32_t a = guest_alloc(ctx.r4.u32);
    g_w32(ctx.r5.u32, a);
    ctx.r3.u64 = a ? X_ERROR_SUCCESS : 0x8007000E;             // (E_OUTOFMEMORY)
}
KERNEL_FUNC(XamFree) {
    guest_free(ctx.r3.u32);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}

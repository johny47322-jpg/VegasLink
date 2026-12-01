// xam_content.cpp - saves (the 360's content packages), the dashboard's
// dialogs, the controller, voice and the camera, and XAM's messages.
//
// Saves: a content package is a folder, userdata/content/<user>/<type>/<name>;
// XamContentCreateEx mounts it as the device the game names ("save:\..."),
// so the file calls reach it. There's one storage device, the hard disk.
//
// Calls with an XOVERLAPPED finish at once: the result goes in the
// structure, its event (if any) is set, and the call says it's pending.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <filesystem>
#include <map>
#include <random>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <xinput.h>
#endif

#include "ppc_recomp_shared.h"
#include "runtime.h"
#include "bridge.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace fs = std::filesystem;

PPC_EXTERN_FUNC(__imp__NtSetEvent);

namespace {
constexpr uint32_t X_ERROR_SUCCESS = 0, X_ERROR_IO_PENDING = 997, X_ERROR_NO_MORE_FILES = 18, X_ERROR_INVALID_PARAMETER = 87,
                   X_ERROR_INSUFFICIENT_BUFFER = 122, X_ERROR_ALREADY_EXISTS = 183, X_ERROR_PATH_NOT_FOUND = 3,
                   X_ERROR_DEVICE_NOT_CONNECTED = 1167, X_ERROR_CANCELLED = 1223, X_ERROR_FUNCTION_FAILED = 1627,
                   X_ERROR_NO_SUCH_USER = 0x525;
constexpr uint32_t HDD_DEVICE = 1;

// XOVERLAPPED: InternalLow (result), InternalHigh (length), InternalContext, hEvent,
// pCompletionRoutine, dwCompletionContext, dwExtendedError
uint32_t complete(PPCContext& ctx, uint32_t ov, uint32_t result, uint32_t length = 0) {
    if (!ov) return result;
    g_w32(ov + 0, result);
    g_w32(ov + 4, length);
    // dwExtendedError is an HRESULT: titles test it with FAILED(), so a Win32 code
    // (positive) would read as success - give failures as HRESULT_FROM_WIN32
    g_w32(ov + 24, result == 0 || (result & 0x80000000) ? result : 0x80070000u | (result & 0xFFFF));
    if (const uint32_t ev = g_r32(ov + 12)) {
        PPCContext c = ctx;
        c.r3.u64 = ev;
        c.r4.u64 = 0;
        __imp__NtSetEvent(c, g_base);
    }
    return X_ERROR_IO_PENDING;
}

std::string ascii(uint32_t p, size_t max) {
    std::string s;
    for (size_t i = 0; i < max && g_base[p + i]; i++) s.push_back((char)g_base[p + i]);
    return s;
}
std::string safe_name(std::string s) {                 // (a folder name on any PC)
    for (char& c : s)
        if (strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32) c = '_';
    return s.empty() ? "_" : s;
}

// XCONTENT_DATA: DeviceID, ContentType, DisplayName (128 UTF-16), FileName (42 chars) = 0x134 bytes
constexpr uint32_t CD_SIZE = 0x134, CD_NAME = 0x108;
fs::path content_dir(uint32_t user, uint32_t type, const std::string& file) {
    return files_user_root() / "content" / std::to_string(user) / std::to_string(type) / safe_name(file);
}

std::mutex g_lock;
struct Enumerator {
    std::vector<std::vector<uint8_t>> items;
    size_t next = 0;
    uint32_t item_size = 0;
};
std::map<uint32_t, Enumerator> g_enums;
uint32_t g_next_enum = 0xF6000004;
}  // namespace

// ---------------------------------------------------------------- devices --
// XamContentGetDeviceState(DeviceID, *Overlapped)
KERNEL_FUNC(XamContentGetDeviceState) {
    ctx.r3.u64 = complete(ctx, ctx.r4.u32, ctx.r3.u32 == HDD_DEVICE ? X_ERROR_SUCCESS : X_ERROR_DEVICE_NOT_CONNECTED);
}
// XamContentGetDeviceData(DeviceID, *XDEVICE_DATA): ID, type, total and free bytes, name
KERNEL_FUNC(XamContentGetDeviceData) {
    if (ctx.r3.u32 != HDD_DEVICE) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; return; }
    const uint32_t d = ctx.r4.u32;
    memset(g_base + d, 0, 0x50);
    g_w32(d + 0, HDD_DEVICE);
    g_w32(d + 4, 1);                                       // XCONTENTDEVICETYPE_HDD
    g_w64(d + 8, 20ull << 30);
    g_w64(d + 16, 10ull << 30);
    const char* name = "Hard Drive";
    for (size_t i = 0; name[i]; i++) g_w16(d + 24 + i * 2, (uint8_t)name[i]);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamShowDeviceSelectorUI(UserIndex, ContentType, ContentFlags, BytesRequested (64-bit), *DeviceID, *Overlapped):
// the hard disk, without asking
KERNEL_FUNC(XamShowDeviceSelectorUI) {
    if (ctx.r7.u32) g_w32(ctx.r7.u32, HDD_DEVICE);
    ctx.r3.u64 = complete(ctx, ctx.r8.u32, X_ERROR_SUCCESS);
}

// ---------------------------------------------------------------- content --
// XamContentCreateEx(UserIndex, *RootName, *XCONTENT_DATA, Flags, *Disposition, *LicenseMask,
//                    CacheSize, ContentSize (64-bit), *Overlapped (on the stack))
KERNEL_FUNC(XamContentCreateEx) {
    const uint32_t user = ctx.r3.u32, cd = ctx.r5.u32, flags = ctx.r6.u32;
    const uint32_t ov = g_r32(ctx.r1.u32 + 0x54);
    const std::string root = ascii(ctx.r4.u32, 32), file = ascii(cd + CD_NAME, 42);
    const fs::path dir = content_dir(user, g_r32(cd + 4), file);
    std::error_code ec;
    const bool exists = fs::exists(dir, ec);
    // creation: 1 create new, 2 create always, 3 open existing, 4 open always, 5 truncate existing
    const uint32_t how = flags & 0xF;
    uint32_t result = X_ERROR_SUCCESS, disposition = exists ? 2 : 1;   // (2: opened, 1: created)
    if (how == 1 && exists) result = X_ERROR_ALREADY_EXISTS;
    else if ((how == 3 || how == 5) && !exists) result = X_ERROR_PATH_NOT_FOUND;
    if (result == X_ERROR_SUCCESS) {
        if (how == 2 && exists) { fs::remove_all(dir, ec); disposition = 1; }
        files_mount(root, dir);
        log_info("content \"%s\" mounted as %s: (%s)", file.c_str(), root.c_str(), dir.string().c_str());
    }
    if (ctx.r7.u32) g_w32(ctx.r7.u32, disposition);
    if (ctx.r8.u32) g_w32(ctx.r8.u32, 0xFFFFFFFF);
    ctx.r3.u64 = complete(ctx, ov, result);
}
// XamContentClose(*RootName, *Overlapped)
KERNEL_FUNC(XamContentClose) {
    files_unmount(ascii(ctx.r3.u32, 32));
    ctx.r3.u64 = complete(ctx, ctx.r4.u32, X_ERROR_SUCCESS);
}
// XamContentDelete(UserIndex, *XCONTENT_DATA, *Overlapped)
KERNEL_FUNC(XamContentDelete) {
    const uint32_t cd = ctx.r4.u32;
    std::error_code ec;
    fs::remove_all(content_dir(ctx.r3.u32, g_r32(cd + 4), ascii(cd + CD_NAME, 42)), ec);
    ctx.r3.u64 = complete(ctx, ctx.r5.u32, X_ERROR_SUCCESS);
}
// XamContentCreateEnumerator(UserIndex, DeviceID, ContentType, ContentFlags, MaxItems, *BufferSize, *Handle):
// one XCONTENT_DATA for each package of the type
KERNEL_FUNC(XamContentCreateEnumerator) {
    const uint32_t user = ctx.r3.u32, type = ctx.r5.u32, max = ctx.r7.u32;
    Enumerator e;
    e.item_size = CD_SIZE;
    std::error_code ec;
    const fs::path dir = files_user_root() / "content" / std::to_string(user == 0xFF ? 0 : user) / std::to_string(type);
    for (const auto& d : fs::directory_iterator(dir, ec)) {
        if (!d.is_directory() || e.items.size() >= max) continue;
        std::vector<uint8_t> it(CD_SIZE, 0);
        const std::string name = d.path().filename().string();
        auto w32 = [&](size_t o, uint32_t v) { for (int k = 0; k < 4; k++) it[o + k] = (uint8_t)(v >> (24 - 8 * k)); };
        w32(0, HDD_DEVICE);
        w32(4, type);
        for (size_t i = 0; i < name.size() && i < 127; i++) it[8 + i * 2 + 1] = (uint8_t)name[i];
        memcpy(it.data() + CD_NAME, name.data(), std::min<size_t>(name.size(), 42));
        e.items.push_back(std::move(it));
    }
    if (ctx.r8.u32) g_w32(ctx.r8.u32, CD_SIZE * std::max<uint32_t>(max, 1));
    std::lock_guard<std::mutex> lk(g_lock);
    const uint32_t h = g_next_enum;
    g_next_enum += 4;
    g_enums[h] = std::move(e);
    g_w32(ctx.r9.u32, h);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamEnumerate(Handle, Flags, *Buffer, BufferSize, *ItemsReturned, *Overlapped)
KERNEL_FUNC(XamEnumerate) {
    std::unique_lock<std::mutex> lk(g_lock);
    auto it = g_enums.find(ctx.r3.u32);
    if (it == g_enums.end()) { ctx.r3.u64 = X_ERROR_INVALID_PARAMETER; return; }
    Enumerator& e = it->second;
    const uint32_t buf = ctx.r5.u32, size = ctx.r6.u32;
    uint32_t n = 0;
    while (e.next < e.items.size() && (n + 1) * e.item_size <= size) {
        memcpy(g_base + buf + n * e.item_size, e.items[e.next].data(), e.item_size);
        e.next++;
        n++;
    }
    lk.unlock();
    if (ctx.r7.u32) g_w32(ctx.r7.u32, n);
    ctx.r3.u64 = complete(ctx, ctx.r8.u32, n ? X_ERROR_SUCCESS : X_ERROR_NO_MORE_FILES, n);
}
// XamCreateEnumeratorHandle / XamGetPrivateEnumStructureFromHandle: XAM's own
// enumerators (achievements, stats: none here)
KERNEL_FUNC(XamCreateEnumeratorHandle) {
    std::lock_guard<std::mutex> lk(g_lock);
    const uint32_t h = g_next_enum;
    g_next_enum += 4;
    g_enums[h] = Enumerator{{}, 0, 1};
    if (ctx.r9.u32) g_w32(ctx.r9.u32, h);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
KERNEL_FUNC(XamGetPrivateEnumStructureFromHandle) {
    if (ctx.r4.u32) g_w32(ctx.r4.u32, 0);
    ctx.r3.u64 = X_ERROR_INVALID_PARAMETER;
}
// XamUserCreateAchievementEnumerator / XamUserCreateStatsEnumerator(TitleId, UserIndex, ..., *BufferSize, *Handle): empty
static void empty_enumerator(PPCContext& ctx, uint32_t psize, uint32_t phandle) {
    std::lock_guard<std::mutex> lk(g_lock);
    const uint32_t h = g_next_enum;
    g_next_enum += 4;
    g_enums[h] = Enumerator{{}, 0, 1};
    if (psize) g_w32(psize, 0);
    if (phandle) g_w32(phandle, h);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
KERNEL_FUNC(XamUserCreateAchievementEnumerator) { empty_enumerator(ctx, ctx.r9.u32, ctx.r10.u32); }
KERNEL_FUNC(XamUserCreateStatsEnumerator) {
    log_info("XamUserCreateStatsEnumerator (a leaderboard read): none kept");
    empty_enumerator(ctx, ctx.r9.u32, ctx.r10.u32);
}

// --------------------------------------------------------- profile settings --
// The player's profile settings, kept as the console's profile keeps them: what the game writes
// (XamUserWriteProfileSettings) is read back (XamUserReadProfileSettings), across runs. Vegas keeps its own
// data - its campaign and multiplayer progress among it - in the three title-specific settings (0x63E83FFF/E/D,
// 1000 bytes each). Kept in userdata/profile/<title id>.bin: for each setting, its id, its data type, the
// length and the value (the number, or the bytes a string or binary setting points to).
//
// XUSER_PROFILE_SETTING, 0x28 bytes: Source (+0: 0 none, 1 default, 2 title), UserIndex or XUID (+8),
// SettingId (+0x10), XUSER_DATA (+0x18: type; the value at +0x20 - a number, or {length, pointer})
namespace {
std::mutex g_profile_lock;
struct Setting { uint8_t type = 0; std::vector<uint8_t> value; };
std::map<uint32_t, std::map<uint32_t, Setting>> g_profiles;     // (by title, then setting id)
std::map<uint32_t, bool> g_profile_loaded;

constexpr uint32_t VEGAS_TITLE = 0x555307D6;
uint32_t title_of(uint32_t t) { return t ? t : VEGAS_TITLE; }
bool is_pointer_type(uint8_t type) { return type == 4 || type == 6; }      // (a UTF-16 string, binary)
uint32_t setting_max(uint32_t id) { return (id >> 16) & 0xFFF; }            // (the size in the setting's id)
// The three title-specific settings (XPROFILE_TITLE_SPECIFIC1..3): the title's own; no value until written.
bool title_specific(uint32_t id) { return id == 0x63E83FFF || id == 0x63E83FFE || id == 0x63E83FFD; }
// A system setting nobody has written comes back as the console's default (Source 1), never "no value":
// Vegas's profile object (vtable 82159990, slot 4) counts the profile as loaded only if its first setting
// has a source, and saves nothing - rank and progress among it - until then.
uint32_t setting_default(uint32_t id) {
    switch (id) {
    case 0x10040003: return 3;      // XPROFILE_OPTION_CONTROLLER_VIBRATION (on)
    case 0x10040022: return 1;      // XPROFILE_GAMER_ACTION_AUTO_AIM
    case 0x10040024: return 1;      // XPROFILE_GAMER_ACTION_MOVEMENT_CONTROL
    default:         return 0;
    }
}

fs::path profile_file(uint32_t title) {
    char name[32];
    snprintf(name, sizeof name, "%08X.bin", title);
    return files_user_root() / "profile" / name;
}

std::map<uint32_t, Setting>& profile(uint32_t title) {              // (g_profile_lock held)
    auto& p = g_profiles[title];
    if (!g_profile_loaded[title]) {
        g_profile_loaded[title] = true;
        if (FILE* f = fopen(profile_file(title).string().c_str(), "rb")) {
            uint8_t h[9];
            while (fread(h, 1, 9, f) == 9) {
                const uint32_t id = (uint32_t)h[0] << 24 | h[1] << 16 | h[2] << 8 | h[3];
                const uint32_t len = (uint32_t)h[5] << 24 | h[6] << 16 | h[7] << 8 | h[8];
                if (len > 0x10000) break;
                Setting s;
                s.type = h[4];
                s.value.resize(len);
                if (len && fread(s.value.data(), 1, len, f) != len) break;
                if (is_pointer_type((uint8_t)(id >> 28)) && !is_pointer_type(s.type)) continue;  // (saved wrong)
                p[id] = std::move(s);
            }
            fclose(f);
            log_info("profile: %zu setting(s) of title %08X read from %s", p.size(), title,
                     profile_file(title).string().c_str());
        }
    }
    return p;
}

void save_profile(uint32_t title) {                                   // (g_profile_lock held)
    std::error_code ec;
    const fs::path path = profile_file(title), tmp = path.string() + ".new";
    fs::create_directories(path.parent_path(), ec);
    FILE* f = fopen(tmp.string().c_str(), "wb");
    if (!f) { log_info("profile: can't write %s", tmp.string().c_str()); return; }
    for (const auto& [id, s] : g_profiles[title]) {
        const uint32_t len = (uint32_t)s.value.size();
        const uint8_t h[9] = {(uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id, s.type,
                              (uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len};
        fwrite(h, 1, 9, f);
        if (len) fwrite(s.value.data(), 1, len, f);
    }
    const bool ok = fflush(f) == 0;
    fclose(f);
    if (ok) fs::rename(tmp, path, ec);                                // (whole, or not at all)
    if (!ok || ec) log_info("profile: saving %s failed", path.string().c_str());
}
}  // namespace

// XamUserReadProfileSettings(TitleId, UserIndex, XuidCount, *Xuids, SettingCount, *SettingIds,
//                            *BufferSize, *Results, *Overlapped (on the stack)):
// Results: SettingCount (for each XUID), *Settings; then the settings; then the strings' and binaries' bytes.
// A setting the game hasn't written comes back without a value (Source 0), so it uses its default.
KERNEL_FUNC(XamUserReadProfileSettings) {
    const uint32_t title = title_of(ctx.r3.u32), user = ctx.r4.u32, nxuids = ctx.r5.u32, xuids = ctx.r6.u32,
                   count = ctx.r7.u32, ids = ctx.r8.u32, psize = ctx.r9.u32, out = ctx.r10.u32,
                   ov = g_r32(ctx.r1.u32 + 0x54);
    if (!nxuids && user != 0 && user != 0xFF) { ctx.r3.u64 = complete(ctx, ov, X_ERROR_NO_SUCH_USER); return; }
    const uint32_t people = nxuids ? nxuids : 1, total = people * count;
    uint32_t need = 8 + total * 0x28;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t id = g_r32(ids + i * 4);
        if (is_pointer_type((uint8_t)(id >> 28))) need += people * ((setting_max(id) + 3) & ~3u);
    }
    if (!out || g_r32(psize) < need) {
        g_w32(psize, need);
        ctx.r3.u64 = X_ERROR_INSUFFICIENT_BUFFER;
        return;
    }
    memset(g_base + out, 0, need);
    g_w32(out, total);
    g_w32(out + 4, out + 8);
    uint32_t extra = out + 8 + total * 0x28;
    std::lock_guard<std::mutex> lk(g_profile_lock);
    auto& prof = profile(title);
    uint32_t found = 0;
    for (uint32_t p = 0; p < people; p++) {
        const uint64_t xuid = nxuids ? g_r64(xuids + p * 8) : 0;
        const bool mine = !nxuids || xuid == player_xuid();
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t id = g_r32(ids + i * 4), s = out + 8 + (p * count + i) * 0x28;
            if (nxuids) g_w64(s + 8, xuid);
            else g_w32(s + 8, user);
            g_w32(s + 0x10, id);
            const auto it = mine ? prof.find(id) : prof.end();
            if (it == prof.end()) {
                if (title_specific(id)) continue;                      // (Source 0: no value yet)
                const uint8_t type = (uint8_t)(id >> 28);
                g_w32(s, 1);                                           // (XSOURCE_DEFAULT)
                g_base[s + 0x18] = type;
                if (is_pointer_type(type)) {                           // (empty, with room for the setting)
                    g_w32(s + 0x20, 0);
                    g_w32(s + 0x24, extra);
                    extra += (setting_max(id) + 3) & ~3u;
                } else if (type == 2 || type == 3 || type == 7) {      // (Int64, Double, DateTime)
                    g_w64(s + 0x20, setting_default(id));
                } else {
                    g_w32(s + 0x20, setting_default(id));              // (Int32, and Float 0.0)
                }
                continue;
            }
            const Setting& v = it->second;
            g_w32(s, 2);                                               // (XSOURCE_TITLE: set by the title)
            g_base[s + 0x18] = v.type;
            if (is_pointer_type(v.type)) {
                const uint32_t len = std::min<uint32_t>((uint32_t)v.value.size(), setting_max(id));
                memcpy(g_base + extra, v.value.data(), len);
                g_w32(s + 0x20, len);
                g_w32(s + 0x24, extra);
                extra += (setting_max(id) + 3) & ~3u;
            } else {
                memcpy(g_base + s + 0x20, v.value.data(), std::min<size_t>(v.value.size(), 8));
            }
            found++;
        }
    }
    static int told = 0;
    if (told++ < 40)
        log_info("profile: read %u setting(s) of title %08X, %u of them set (the rest: the console's defaults)",
                 total, title, found);
    static bool listed = false;
    if (!listed && title == VEGAS_TITLE && count > 20) {
        listed = true;
        std::string all;
        for (uint32_t i = 0; i < count; i++) { char t[12]; snprintf(t, sizeof t, " %08X", g_r32(ids + i * 4)); all += t; }
        log_info("profile: the game's settings:%s", all.c_str());
    }
    ctx.r3.u64 = complete(ctx, ov, X_ERROR_SUCCESS);
}
// XamUserWriteProfileSettings(TitleId, UserIndex, Count, *Settings, *Overlapped): kept (above)
KERNEL_FUNC(XamUserWriteProfileSettings) {
    const uint32_t title = title_of(ctx.r3.u32), count = ctx.r5.u32, settings = ctx.r6.u32;
    {
        std::lock_guard<std::mutex> lk(g_profile_lock);
        auto& prof = profile(title);
        std::string ids;
        for (uint32_t i = 0; i < count && i < 64; i++) {
            const uint32_t s = settings + i * 0x28, id = g_r32(s + 0x10);
            Setting v;
            // (Vegas leaves XUSER_DATA's type 0: the type in the setting's id is the one that counts)
            v.type = (id >> 28) ? (uint8_t)(id >> 28) : g_base[s + 0x18];
            if (is_pointer_type(v.type)) {
                const uint32_t len = std::min<uint32_t>(g_r32(s + 0x20), setting_max(id) ? setting_max(id) : 0x1000);
                const uint32_t ptr = g_r32(s + 0x24);
                if (ptr && len) v.value.assign(g_base + ptr, g_base + ptr + len);
            } else {
                v.value.assign(g_base + s + 0x20, g_base + s + 0x28);
            }
            char t[32];
            snprintf(t, sizeof t, " %08X(%zu)", id, v.value.size());
            ids += t;
            prof[id] = std::move(v);
        }
        save_profile(title);
        static int told = 0;
        if (told++ < 40) log_info("profile: wrote%s - saved", ids.c_str());
    }
    ctx.r3.u64 = complete(ctx, ctx.r7.u32, X_ERROR_SUCCESS);
}

// ------------------------------------------------------------- the dashboard --
// XamShowSigninUI(Panes, Flags): the player is signed in already
KERNEL_FUNC(XamShowSigninUI) { ctx.r3.u64 = X_ERROR_SUCCESS; }
// XamShowMessageBoxUIEx(UserIndex, *Title, *Text, ButtonCount, *Buttons, FocusButton, Flags,
//                       *Result, *Overlapped (on the stack)): the first button, logged
KERNEL_FUNC(XamShowMessageBoxUIEx) {
    std::string text;
    for (uint32_t p = ctx.r6.u32; p && g_r16(p) && text.size() < 400; p += 2) text.push_back((char)(g_r16(p) & 0x7F));
    log_info("message box: %s (answered with the first button)", text.c_str());
    if (ctx.r10.u32) g_w32(ctx.r10.u32, 0);
    ctx.r3.u64 = complete(ctx, g_r32(ctx.r1.u32 + 0x54), X_ERROR_SUCCESS);
}
// XamShowKeyboardUI(UserIndex, Flags, *Default, *Title, *Description, *Result, MaxChars, *Overlapped):
// cancelled (no keyboard dialog yet)
KERNEL_FUNC(XamShowKeyboardUI) { ctx.r3.u64 = complete(ctx, g_r32(ctx.r1.u32 + 0x54), X_ERROR_CANCELLED); }
KERNEL_FUNC(XamShowGamerCardUIForXUID) { ctx.r3.u64 = X_ERROR_SUCCESS; }
KERNEL_FUNC(XamShowPlayerReviewUI) { ctx.r3.u64 = X_ERROR_SUCCESS; }
KERNEL_FUNC(XamShowDirtyDiscErrorUI) {
    log_info("the game couldn't read its files (XamShowDirtyDiscErrorUI): check the installed game folder");
    // (the console shows the message for good; with the software renderer on, its queued frames are drawn first)
    if (getenv("VEGAS_SOFT_GPU")) std::this_thread::sleep_for(std::chrono::seconds(600));
    fflush(stderr);
    std::_Exit(1);                  // (no destructors: other threads still run)
}

// -------------------------------------------------------------- controller --
#ifdef _WIN32
namespace {
// Without a controller, the keyboard plays the first one (when one of
// VegasLink's windows has the focus): arrows the D-pad, WASD the left stick,
// IJKL the right one, Enter A, Backspace or Escape B, R X, Tab Y, Q and E the
// shoulder buttons, Z and C the triggers, P Start, O Back.
bool keyboard_pad(XINPUT_STATE& s) {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return false;
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    static DWORD packet = 0;
    WORD b = 0;
    if (down(VK_UP)) b |= XINPUT_GAMEPAD_DPAD_UP;
    if (down(VK_DOWN)) b |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (down(VK_LEFT)) b |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (down(VK_RIGHT)) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
    if (down('P')) b |= XINPUT_GAMEPAD_START;
    if (down('O')) b |= XINPUT_GAMEPAD_BACK;
    if (down('Q')) b |= XINPUT_GAMEPAD_LEFT_SHOULDER;
    if (down('E')) b |= XINPUT_GAMEPAD_RIGHT_SHOULDER;
    if (down(VK_RETURN)) b |= XINPUT_GAMEPAD_A;
    if (down(VK_BACK) || down(VK_ESCAPE)) b |= XINPUT_GAMEPAD_B;
    if (down('R')) b |= XINPUT_GAMEPAD_X;
    if (down(VK_TAB)) b |= XINPUT_GAMEPAD_Y;
    auto axis = [&](int neg, int pos) { return (SHORT)((down(pos) ? 32767 : 0) - (down(neg) ? 32767 : 0)); };
    s.Gamepad.wButtons = b;
    s.Gamepad.bLeftTrigger = down('Z') ? 255 : 0;
    s.Gamepad.bRightTrigger = down('C') ? 255 : 0;
    s.Gamepad.sThumbLX = axis('A', 'D');
    s.Gamepad.sThumbLY = axis('S', 'W');
    s.Gamepad.sThumbRX = axis('J', 'L');
    s.Gamepad.sThumbRY = axis('K', 'I');
    s.dwPacketNumber = ++packet;
    return true;
}
}  // namespace
#endif

// VEGAS_PAD="12:start,20:a,24:down": a scripted first controller for
// testing (seconds since start: the button, held for a quarter second)
namespace {
bool scripted_pad(uint16_t& buttons) {
    static const char* spec = getenv("VEGAS_PAD");
    if (!spec) return false;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    static const struct { const char* name; uint16_t bit; } names[] = {
        {"up", 0x0001}, {"down", 0x0002}, {"left", 0x0004}, {"right", 0x0008}, {"start", 0x0010}, {"back", 0x0020},
        {"a", 0x1000}, {"b", 0x2000}, {"x", 0x4000}, {"y", 0x8000}};
    buttons = 0;
    for (const char* p = spec; *p;) {
        char* end;
        const double at = strtod(p, &end);
        if (*end != ':') break;
        const char* name = end + 1;
        size_t n = strcspn(name, ",");
        for (const auto& b : names)
            if (strlen(b.name) == n && strncmp(b.name, name, n) == 0 && t >= at && t < at + 0.25) buttons |= b.bit;
        p = name + n + (name[n] == ',');
    }
    return true;
}
}  // namespace

// XamInputGetState(UserIndex, Flags, *XINPUT_STATE): PacketNumber, Buttons, triggers, sticks
KERNEL_FUNC(XamInputGetState) {
    uint16_t scripted;
    if (ctx.r3.u32 == 0 && scripted_pad(scripted)) {
        static uint32_t packet = 0;
        const uint32_t o = ctx.r5.u32;
        static uint16_t last = 0xFFFF;
        if (scripted != last) { packet++; last = scripted; }
        g_w32(o, packet);
        g_w16(o + 4, scripted);
        for (int i = 6; i < 16; i++) g_base[o + i] = 0;
        ctx.r3.u64 = X_ERROR_SUCCESS;
        return;
    }
#ifdef _WIN32
    XINPUT_STATE s{};
    if (ctx.r3.u32 < 4 && (XInputGetState(ctx.r3.u32, &s) == X_ERROR_SUCCESS || (ctx.r3.u32 == 0 && keyboard_pad(s)))) {
        const uint32_t o = ctx.r5.u32;
        g_w32(o, s.dwPacketNumber);
        g_w16(o + 4, s.Gamepad.wButtons);
        g_base[o + 6] = s.Gamepad.bLeftTrigger;
        g_base[o + 7] = s.Gamepad.bRightTrigger;
        g_w16(o + 8, (uint16_t)s.Gamepad.sThumbLX);
        g_w16(o + 10, (uint16_t)s.Gamepad.sThumbLY);
        g_w16(o + 12, (uint16_t)s.Gamepad.sThumbRX);
        g_w16(o + 14, (uint16_t)s.Gamepad.sThumbRY);
        ctx.r3.u64 = X_ERROR_SUCCESS;
        return;
    }
#endif
    ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
}
// XamInputSetState(UserIndex, Flags, *XINPUT_VIBRATION (two 16-bit speeds), ...)
KERNEL_FUNC(XamInputSetState) {
#ifdef _WIN32
    XINPUT_VIBRATION v{g_r16(ctx.r5.u32), g_r16(ctx.r5.u32 + 2)};
    if (ctx.r3.u32 < 4 && XInputSetState(ctx.r3.u32, &v) == X_ERROR_SUCCESS) { ctx.r3.u64 = X_ERROR_SUCCESS; return; }
#endif
    ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED;
}

// ------------------------------------------------------ voice and the camera --
KERNEL_FUNC(XamVoiceHeadsetPresent) { ctx.r3.u64 = 0; }
KERNEL_FUNC(XamVoiceCreate) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XamVoiceClose) { ctx.r3.u64 = X_ERROR_SUCCESS; }
KERNEL_FUNC(XamVoiceSubmitPacket) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamCreate) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamDestroy) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamGetConfig) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamGetState) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamGetView) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamReadFrame) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamSetCaptureMode) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamSetConfig) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }
KERNEL_FUNC(XUsbcamSetView) { ctx.r3.u64 = X_ERROR_DEVICE_NOT_CONNECTED; }

// ------------------------------------------------------------- XAM's messages --
// The game's XMP*/XUser*/XSession* wrappers send numbered messages to XAM's
// services. The music player (app 0xFA) answers as an idle player the game
// controls: stopped, full volume, no playlists of the player's own; the
// others fail, as offline.
namespace {
std::mutex g_xmp_lock;
uint32_t g_xmp_state = 0;                       // 0 idle, 1 playing, 2 paused
uint32_t g_xmp_volume = 0x3F800000;             // 1.0f
uint32_t g_xmp_mode = 0, g_xmp_repeat = 0, g_xmp_flags = 0, g_xmp_controller = 0;
uint32_t g_xmp_next = 1;

constexpr uint32_t X_E_SUCCESS = 0, X_E_FAIL = 0x80004005;

uint32_t xmp(uint32_t message, uint32_t buf) {
    std::lock_guard<std::mutex> lk(g_xmp_lock);
    auto arg = [&](int i) { return g_r32(buf + i * 4); };
    switch (message) {
        case 0x00070002: g_xmp_state = 1; return X_E_SUCCESS;          // play a title playlist
        case 0x00070003: g_xmp_state = 1; return X_E_SUCCESS;          // continue
        case 0x00070004: g_xmp_state = 0; return X_E_SUCCESS;          // stop
        case 0x00070005: g_xmp_state = 2; return X_E_SUCCESS;          // pause
        case 0x00070006: case 0x00070007: return X_E_SUCCESS;          // next, previous
        case 0x00070008:                                               // playback behavior
            g_xmp_mode = arg(1); g_xmp_repeat = arg(2); g_xmp_flags = arg(3);
            return X_E_SUCCESS;
        case 0x00070009: g_w32(arg(1), g_xmp_state); return X_E_SUCCESS;   // status
        case 0x0007000B: g_w32(arg(1), g_xmp_volume); return X_E_SUCCESS;  // volume
        case 0x0007000C: g_xmp_volume = arg(1); return X_E_SUCCESS;        // set volume (a float's bits)
        case 0x0007000D:                                               // create a title playlist
            if (arg(7) && arg(4))
                for (uint32_t i = 0; i < arg(4); i++) g_w32(arg(7) + i * 4, g_xmp_next++);
            if (arg(8)) g_w32(arg(8), g_xmp_next++);
            return X_E_SUCCESS;
        case 0x0007000E: return X_E_SUCCESS;                           // delete a title playlist
        case 0x00070013: return X_E_SUCCESS;                           // (song information: none)
        case 0x0007001A: g_xmp_controller = arg(2); return X_E_SUCCESS;     // set playback controller
        case 0x0007001B:                                               // playback controller: the game's, not locked
            if (arg(1)) g_w32(arg(1), 0);
            if (arg(2)) g_w32(arg(2), 0);
            return X_E_SUCCESS;
        case 0x00070029:                                               // playback behavior
            if (arg(1)) g_w32(arg(1), g_xmp_mode);
            if (arg(2)) g_w32(arg(2), g_xmp_repeat);
            if (arg(3)) g_w32(arg(3), g_xmp_flags);
            return X_E_SUCCESS;
        case 0x0007002E: g_w32(arg(2), 4 + arg(1) * 128); return X_E_SUCCESS;  // playlist storage size
        default: break;
    }
    log_info("XMP message %08x: not handled", message);
    return X_E_FAIL;
}

// ------------------------------------------------------------ sessions --
// XSession* (XGI, app 0xFB) for System Link: the host makes the session's
// key ID and exchange key and puts its own XNADDR in the session's
// information; a joining machine takes the host's from what the game found
// (its discovery reply). Everything else - join, leave, start, end, stats -
// is bookkeeping a LAN session doesn't need: success. A Live session
// (presence, stats, matchmaking or arbitration flags) fails: offline.
struct Session {
    uint32_t flags = 0, user = 0, public_slots = 0, private_slots = 0, state = 0;   // (state: XSESSION_STATE - 0 lobby, 2 in game, 3 reporting)
    uint64_t nonce = 0;
    uint8_t info[60] = {};             // XSESSION_INFO: XNKID @0, host XNADDR @8, XNKEY @44
    bool host = false;
};
std::mutex g_sessions_lock;
std::map<uint32_t, Session> g_sessions;          // (by the guest object's address)
std::map<uint32_t, uint32_t> g_session_objects;  // (handle -> guest object)
uint32_t g_next_session = 0xFE000010;

constexpr uint32_t SF_HOST = 0x01, SF_LIVE = 0x02 | 0x04 | 0x08 | 0x10, SF_PEER = 0x20;

uint32_t xgi(uint32_t message, uint32_t buf) {
    auto arg = [&](int i) { return g_r32(buf + i * 4); };
    static std::mt19937_64 rng{std::random_device{}()};
    std::lock_guard<std::mutex> lk(g_sessions_lock);
    switch (message) {
        case 0x000B0010: {                                             // XSessionCreate
            const uint32_t obj = arg(0), flags = arg(1), info = arg(5), nonce = arg(6);
            Session& se = g_sessions[obj];
            se = Session{};
            se.flags = flags;
            se.public_slots = arg(2);
            se.private_slots = arg(3);
            se.user = arg(4);
            const bool live = (flags & SF_LIVE) != 0;
            log_info("XSessionCreate(flags %08x, %u+%u slots)%s", flags, se.public_slots, se.private_slots,
                     live ? ": a Live session - offline" : (flags & SF_HOST) ? ": hosting" : ": joining");
            // (VEGAS_FAKE_LIVE: joining a Live session - the console host's, found by the search below - goes ahead
            // as a System Link join does, through the relay; hosting one doesn't: no PC host for Live)
            static const bool fake_live = getenv("VEGAS_FAKE_LIVE") && getenv("VEGAS_FAKE_LIVE")[0] == '1';
            if (!net_enabled() || (live && (!fake_live || (flags & SF_HOST)))) return X_E_FAIL;
            if ((flags & SF_HOST) || !flags) {
                se.host = true;
                se.nonce = rng();
                if (nonce) g_w64(nonce, se.nonce);
                if (info) {
                    g_w64(info, rng() & 0x0FFFFFFFFFFFFFFFull);         // (a System Link key ID)
                    net_own_xnaddr(info + 8);
                    g_w64(info + 44, rng());
                    g_w64(info + 52, rng());
                }
            } else if (nonce) {
                se.nonce = g_r64(nonce);
            }
            if (info) memcpy(se.info, g_base + info, 60);
            return X_E_SUCCESS;
        }
        case 0x000B0011: g_sessions.erase(arg(0)); return X_E_SUCCESS;  // XSessionDelete
        case 0x000B0014: g_sessions[arg(0)].state = 2; return X_E_SUCCESS;   // XSessionStart (in game)
        case 0x000B0015: g_sessions[arg(0)].state = 3; return X_E_SUCCESS;   // XSessionEnd (reporting)
        case 0x000B0018: {                                             // XSessionModify
            Session& se = g_sessions[arg(0)];
            se.flags = (se.flags & ~0xF80u) | (arg(1) & 0xF80u);
            se.public_slots = arg(2);
            se.private_slots = arg(3);
            return X_E_SUCCESS;
        }
        case 0x000B001D: {                                             // XSessionGetDetails
            auto it = g_sessions.find(arg(0));
            const uint32_t size = arg(1), d = arg(2);
            if (it == g_sessions.end() || !d || size < 0x80) return X_E_FAIL;
            const Session& se = it->second;
            memset(g_base + d, 0, std::min<uint32_t>(size, 0x80));
            g_w32(d + 0x00, se.host ? se.user : 0xFE);                   // dwUserIndexHost
            g_w32(d + 0x0C, se.flags);
            g_w32(d + 0x10, se.public_slots);
            g_w32(d + 0x14, se.private_slots);
            g_w32(d + 0x18, se.public_slots);
            g_w32(d + 0x1C, se.private_slots);
            g_w32(d + 0x28, se.state);
            g_w64(d + 0x30, se.nonce);
            memcpy(g_base + d + 0x38, se.info, 60);
            return X_E_SUCCESS;
        }
        case 0x000B001C: case 0x000B0016: {                            // XSessionSearchEx / XSessionSearch
            // {proc, user, num_results, num_props(16) num_ctx(16), props, ctx, results_size, results}: the console
            // host's Live session (bridge::host_party) with its slots, contexts and properties as its plugin
            // reported them (bridge::host_party_attr) - what Live's own result would carry
            uint8_t info[60];
            const uint32_t want = arg(2), nctx = g_r16(buf + 14), ctx = arg(5), size = arg(6), out = arg(7);
            bridge::PartyAttr at;
            const bool party = bridge::host_party(info) && want > 0, known = party && bridge::host_party_attr(at);
            // a search names contexts (game type...) it wants: the session answers it if its own agree
            bool match = true;
            std::string wanted;
            for (uint32_t i = 0; ctx && i < nctx && i < 16; i++) {
                const uint32_t id = g_r32(ctx + 8 * i), v = g_r32(ctx + 8 * i + 4);
                char t[24];
                snprintf(t, sizeof t, "%s%x=%u", i ? " " : "", id, v);
                wanted += t;
                if (known)
                    for (const auto& c : at.contexts)
                        if (c.first == id && c.second != v) match = false;
            }
            // (the game runs a burst of searches, one a game type, and lists every result: the session
            // goes in the first of a burst it matches only, or it would show once a search)
            static std::chrono::steady_clock::time_point last_given;
            const auto now = std::chrono::steady_clock::now();
            const bool repeat = last_given.time_since_epoch().count() && now - last_given < std::chrono::seconds(3);
            const bool have = party && match && !repeat;
            if (have) last_given = now;
            log_info("XSessionSearch (%u results wanted, contexts %s): %s", want, wanted.c_str(),
                     have ? "the console host's session" : !party ? "none" : !match ? "none (another game type)"
                                                                     : "none (given in this burst already)");
            if (!out || size < 8) return X_E_SUCCESS;
            memset(g_base + out, 0, std::min<uint32_t>(size, 8 + 0x5C));
            if (!have || size < 8 + 0x5C) return X_E_SUCCESS;
            g_w32(out, 1);
            g_w32(out + 4, out + 8);
            const uint32_t r = out + 8;
            memcpy(g_base + r, info, 60);
            const uint32_t pub = known && at.public_slots ? at.public_slots : 16;
            g_w32(r + 0x3C, pub - 1);                                  // open public slots
            g_w32(r + 0x40, known ? at.private_slots : 0);            // open private slots
            g_w32(r + 0x44, 1);                                        // filled public slots (the host)
            if (known && !at.contexts.empty()) {                       // contexts: count @0x50, pointer @0x58
                const uint32_t n = (uint32_t)at.contexts.size(), c = guest_alloc(8 * n);
                for (uint32_t i = 0; i < n; i++) {
                    g_w32(c + 8 * i, at.contexts[i].first);
                    g_w32(c + 8 * i + 4, at.contexts[i].second);
                }
                g_w32(r + 0x50, n);
                g_w32(r + 0x58, c);
            } else if (nctx && ctx) {                                  // (none reported: the search's own)
                const uint32_t copy = guest_alloc(8 * nctx);
                memcpy(g_base + copy, g_base + ctx, 8 * nctx);
                g_w32(r + 0x50, nctx);
                g_w32(r + 0x58, copy);
            }
            if (known && !at.properties.empty()) {                     // properties: count @0x4C, pointer @0x54
                // XUSER_PROPERTY (0x18): id, XUSER_DATA {type @8, value @16: a number, or {size, pointer}}
                const uint32_t n = (uint32_t)at.properties.size(), pr = guest_alloc(0x18 * n);
                memset(g_base + pr, 0, 0x18 * n);
                for (uint32_t i = 0; i < n; i++) {
                    const uint32_t id = at.properties[i].first, e = pr + 0x18 * i, type = id >> 28;
                    std::vector<uint8_t> v = at.properties[i].second;
                    g_w32(e, id);
                    g_base[e + 8] = (uint8_t)type;
                    if (type == 4 || type == 6) {                      // a string (UTF-16, ends in 0) or binary
                        if (type == 4 && (v.size() < 2 || v[v.size() - 1] || v[v.size() - 2])) {
                            if (v.size() & 1) v.pop_back();
                            v.push_back(0), v.push_back(0);
                        }
                        const uint32_t d = guest_alloc((uint32_t)std::max<size_t>(v.size(), 1));
                        memcpy(g_base + d, v.data(), v.size());
                        g_w32(e + 16, (uint32_t)v.size());
                        g_w32(e + 20, d);
                    } else {
                        memcpy(g_base + e + 16, v.data(), std::min<size_t>(v.size(), 8));
                    }
                }
                g_w32(r + 0x4C, n);
                g_w32(r + 0x54, pr);
            }
            static int described = 0;
            if (known && described++ < 2) {
                std::string d;
                for (const auto& c : at.contexts) {
                    char t[32];
                    snprintf(t, sizeof t, " ctx %x=%u", c.first, c.second);
                    d += t;
                }
                for (const auto& pp : at.properties) {
                    char t[48];
                    uint32_t v = 0;
                    for (size_t k = 0; k < pp.second.size() && k < 4; k++) v = v << 8 | pp.second[k];
                    snprintf(t, sizeof t, " prop %x(%zu)=%x", pp.first, pp.second.size(), v);
                    d += t;
                }
                log_info("XSessionSearch: the host's session has %u public, %u private slots;%s", at.public_slots,
                         at.private_slots, d.c_str());
            }
            return X_E_SUCCESS;
        }
        case 0x000B0012: case 0x000B0013:                              // XSessionJoin / Leave (local or remote)
        case 0x000B001E:                                               // XSessionMigrateHost
        case 0x000B0006: case 0x000B0007:                              // XUserSetContext / SetPropertyEx
        case 0x000B0025: {                                             // XSessionWriteStats
            // {session, xuid (+8), view count (+0x10), views (+0x14)}: view {id, count, properties}, property
            // {id, XUSER_DATA}. Logged (what a match reports), to keep them once their use is known
            const uint32_t n = g_r32(buf + 0x10), views = g_r32(buf + 0x14);
            std::string d;
            for (uint32_t v = 0; v < n && v < 16 && views; v++) {
                const uint32_t vw = views + v * 12, np = g_r32(vw + 4), props = g_r32(vw + 8);
                char t[48];
                snprintf(t, sizeof t, " | view %u:", g_r32(vw));
                d += t;
                for (uint32_t k = 0; k < np && k < 32 && props; k++) {
                    const uint32_t pr = props + k * 0x18;
                    snprintf(t, sizeof t, " %08X=%llx", g_r32(pr), (unsigned long long)g_r64(pr + 0x10));
                    d += t;
                }
            }
            log_info("XSessionWriteStats for %016llx:%s", (unsigned long long)g_r64(buf + 8), d.c_str());
            return X_E_SUCCESS;
        }
        case 0x000B0026: return X_E_SUCCESS;                           // XSessionFlushStats
        case 0x000B0021: {                                             // XUserReadStats
            // {title, xuid count, xuids, spec count, specs, *size, *results}: logged; none kept yet
            log_info("XUserReadStats: %u player(s), %u view(s), first view %u", arg(1), arg(3),
                     arg(4) ? g_r32(arg(4)) : 0);
            return X_E_FAIL;
        }
        default: break;
    }
    log_info("XGI message %08x: not handled", message);
    return X_E_FAIL;
}

uint32_t dispatch(uint32_t app, uint32_t message, uint32_t buf, const char* how) {
    if (app == 0xFA) return xmp(message, buf);
    if (app == 0xFB) return xgi(message, buf);
    // a failure HRESULT, as XAM's apps give for a message they don't offer: the Live
    // library (app FC) tests the result with FAILED(), and a positive Win32 code would
    // pass as success and send it on to read an output buffer nobody wrote
    log_info("%s(%08x, %08x): not offered", how, app, message);
    return 0x80004005u;
}
}  // namespace

// XMsgStartIORequest(App, Message, *Overlapped, *Buffer, BufferSize)
KERNEL_FUNC(XMsgStartIORequest) {
    const uint32_t r = dispatch(ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, "XMsgStartIORequest");
    ctx.r3.u64 = complete(ctx, ctx.r5.u32, r);
}
// XMsgStartIORequestEx(App, Message, *Overlapped, *Buffer, BufferSize, *Unknown)
KERNEL_FUNC(XMsgStartIORequestEx) {
    const uint32_t r = dispatch(ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, "XMsgStartIORequestEx");
    ctx.r3.u64 = complete(ctx, ctx.r5.u32, r);
}
// XMsgInProcessCall(App, Message, *Buffer, BufferSize)
KERNEL_FUNC(XMsgInProcessCall) {
    // XUserMuteListQuery (app FC 0x5800E): {user, xuid, ...} in, *muted out (its second parameter) - asked
    // of each player the game meets in a Live session; nobody is muted
    if (ctx.r3.u32 == 0xFC && ctx.r4.u32 == 0x0005800E) {
        if (ctx.r6.u32) g_w32(ctx.r6.u32, 0);
        ctx.r3.u64 = X_E_SUCCESS;
        return;
    }
    ctx.r3.u64 = dispatch(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, "XMsgInProcessCall");
}
KERNEL_FUNC(XMsgCancelIORequest) { ctx.r3.u64 = X_ERROR_SUCCESS; }
// XamSessionCreateHandle(*Handle): a session object - a guest block holding
// its handle, as XAM's; the XSession* messages name it by the block
KERNEL_FUNC(XamSessionCreateHandle) {
    std::lock_guard<std::mutex> lk(g_sessions_lock);
    const uint32_t obj = guest_alloc(16), h = g_next_session;
    g_next_session += 4;
    g_w32(obj, h);
    g_session_objects[h] = obj;
    g_w32(ctx.r3.u32, h);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}
// XamSessionRefObjByHandle(Handle, *Object)
KERNEL_FUNC(XamSessionRefObjByHandle) {
    std::lock_guard<std::mutex> lk(g_sessions_lock);
    auto it = g_session_objects.find(ctx.r3.u32);
    if (it == g_session_objects.end()) { ctx.r3.u64 = 0xC0000008; return; }   // STATUS_INVALID_HANDLE
    g_w32(ctx.r4.u32, it->second);
    ctx.r3.u64 = X_ERROR_SUCCESS;
}

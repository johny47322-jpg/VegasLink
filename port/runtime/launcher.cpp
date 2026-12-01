// launcher.cpp - VegasLink.exe's own setup and updater, before the game starts (Windows).
//
// A player's folder holds VegasLink.exe, its FFmpeg DLLs and game\ - nothing else. The first time, a
// window walks them through installing the game files from their own copy: their Xbox 360 disc image (or
// a folder of its files) and the game's title update (setup_core.h checks both and copies what the game
// needs). After that it opens on a Play screen, and each start asks the releases repository on GitHub
// for a newer VegasLink: if there is one, its package is downloaded, checked against the release's
// manifest (SHA-256), and swapped in for the running exe, which starts again. Crossplay's settings (the
// relay, the player's key) are kept in the data folder (host_data_dir) and handed to the game as the
// VEGAS_ switches the .bat files used to set. VegasLink downloads none of the game's files: only itself.
//
// Skipped (straight to the game) when the game folder is given on the command line, when default.xex is
// beside the exe (a developer's folder), or with VEGAS_NO_LAUNCHER=1.
#include "runtime.h"

#ifndef _WIN32
bool launcher_run(int, char**) { return true; }
#else
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winhttp.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "setup_core.h"
#include "player.h"
#include "vegaslink_version.h"     // (written by port/build.sh: VEGAS_VERSION, VEGAS_FLAVOR)

#undef printf
#include "setup_support.h"
#undef printf

namespace {
namespace fs = std::filesystem;

constexpr const char* DEFAULT_RELEASES = "johny47322-jpg/VegasLink";
constexpr const char* DEFAULT_RELAY = "relay.rsvegas.link:31000";
const char* const GUIDE_URL = "https://github.com/johny47322-jpg/VegasLink/blob/main/docs/GAME-FILES.md";

std::wstring W(const std::string& s) { return widen(s); }

// ---------------------------------------------------------------- settings --
struct Settings {
    bool crossplay = true;
    std::string relay = DEFAULT_RELAY, key;
    std::string releases = DEFAULT_RELEASES;
};
fs::path settings_path() { return host_data_dir() / "settings.txt"; }
Settings load_settings() {
    Settings s;
    const std::string t = read_text(settings_path());
    if (t.empty()) return s;
    s.crossplay = kv_get(t, "crossplay") != "0";
    if (auto v = kv_get(t, "relay"); !v.empty()) s.relay = v;
    s.key = kv_get(t, "key");
    if (auto v = kv_get(t, "releases"); !v.empty()) s.releases = v;
    return s;
}
void save_settings(const Settings& s) {
    write_text(settings_path(), "# VegasLink's settings (the setup window writes them)\ncrossplay " + std::string(s.crossplay ? "1" : "0") +
                                    "\nrelay " + s.relay + "\nkey " + s.key + "\n" +
                                    (s.releases != DEFAULT_RELEASES ? "releases " + s.releases + "\n" : ""));
}
// (what the .bat files set, now from the settings)
void apply_settings(const Settings& s) {
    if (!s.crossplay) return;
    set_env("VEGAS_FAKE_LIVE", "1");          // (the game's Xbox Live menu: where crossplay games are; without it the
                                              // game says it needs Xbox Live and multiplayer privileges)
    if (s.key.empty()) return;                // (the menu without the relay: no console hosts to join yet)
    set_env("VEGAS_BRIDGE", "1");
    set_env("VEGAS_BRIDGE_ADDRESS", s.relay);
    set_env("VEGAS_BRIDGE_KEY", s.key);
}

// ----------------------------------------------------------------- HTTPS --
// GET into a file or a string, following redirects, with progress
bool download(const std::string& url, std::string* body, const fs::path& to, std::function<void(uint64_t, uint64_t)> progress,
              const std::atomic<bool>* cancel, std::string& err) {
    HINTERNET ses = WinHttpOpen(L"VegasLink", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) ses = WinHttpOpen(L"VegasLink", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { err = "no internet access (WinHTTP)"; return false; }
    std::wstring cur = W(url);
    bool ok = false;
    for (int hop = 0; hop < 8 && err.empty(); hop++) {
        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof uc;
        wchar_t host[256] = L"", path[4096] = L"", extra[4096] = L"";
        uc.lpszHostName = host; uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 4096;
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4096;
        if (!WinHttpCrackUrl(cur.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { err = "bad address"; break; }
        HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
        HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", (std::wstring(path) + extra).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
        if (!req) { err = "can't connect to " + narrow(host); if (con) WinHttpCloseHandle(con); break; }
        DWORD opt = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &opt, sizeof opt);
        WinHttpAddRequestHeaders(req, L"User-Agent: VegasLink\r\nAccept: application/vnd.github+json, */*\r\n", (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD);
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(req, nullptr)) {
            err = "no answer from " + narrow(host);
            WinHttpCloseHandle(req); WinHttpCloseHandle(con);
            break;
        }
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        if (status >= 300 && status < 400) {
            wchar_t loc[8192]; DWORD ls = sizeof loc;
            const bool moved = WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, nullptr, loc, &ls, nullptr);
            WinHttpCloseHandle(req); WinHttpCloseHandle(con);
            if (moved) { cur = loc; continue; }
            err = "a redirect without a destination";
            break;
        }
        if (status != 200) { err = "HTTP " + std::to_string(status); WinHttpCloseHandle(req); WinHttpCloseHandle(con); break; }
        uint64_t total = 0, got = 0;
        wchar_t cl[64]; DWORD cs = sizeof cl;
        if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, cl, &cs, nullptr)) total = _wcstoui64(cl, nullptr, 10);
        std::ofstream f;
        if (!body) { f.open(to, std::ios::binary | std::ios::trunc); if (!f) err = "can't write " + path_u8(to); }
        std::vector<char> b(1 << 16);
        while (err.empty()) {
            if (cancel && *cancel) { err = "cancelled"; break; }
            DWORD n = 0;
            if (!WinHttpReadData(req, b.data(), (DWORD)b.size(), &n)) { err = "the download broke off"; break; }
            if (!n) break;
            got += n;
            if (body) body->append(b.data(), n); else f.write(b.data(), n);
            if (progress) progress(got, total);
        }
        if (err.empty() && total && got != total) err = "the download broke off";
        if (err.empty() && f.is_open() && !f) err = "can't write " + path_u8(to) + " (is the drive full?)";
        ok = err.empty();
        WinHttpCloseHandle(req); WinHttpCloseHandle(con);
        break;
    }
    WinHttpCloseHandle(ses);
    return ok;
}

// ----------------------------------------------------------------- updates --
// The releases repository's latest release: a manifest.json, and per build ("v3": AVX2 CPUs, "compat":
// older ones) a zip of VegasLink.exe and its DLLs:
//   {"version": "v1.2", "builds": {"v3": {"asset": "VegasLink.zip", "sha256": "...",
//     "files": {"VegasLink.exe": "sha256...", "avcodec-61.dll": "...", "avutil-59.dll": "..."}}, ...}}
struct Update {
    std::string version, asset_url, asset_sha256;
    std::vector<std::pair<std::string, std::string>> files;     // name, SHA-256
};
// The newest published release with a manifest - pre-releases too (GitHub's "latest release" leaves them out).
bool latest_release(const std::string& repo, Update& u, std::string& err) {
    std::string body;
    if (!download("https://api.github.com/repos/" + repo + "/releases?per_page=20", &body, {}, nullptr, nullptr, err)) return false;
    Json list;
    if (!parse_json(body, list) || list.type != Json::Arr) { err = "GitHub's answer didn't read"; return false; }
    std::string manifest_url;
    std::vector<std::pair<std::string, std::string>> assets;
    for (const Json& rel : list.arr) {                 // (newest first)
        if (rel["draft"].b) continue;
        assets.clear();
        for (const Json& a : rel["assets"].arr) assets.emplace_back(a["name"].str, a["browser_download_url"].str);
        for (auto& [n, url] : assets) if (n == "manifest.json") manifest_url = url;
        if (!manifest_url.empty()) break;
    }
    if (manifest_url.empty()) { err = "no release has a manifest yet"; return false; }
    body.clear();
    if (!download(manifest_url, &body, {}, nullptr, nullptr, err)) return false;
    Json m;
    if (!parse_json(body, m)) { err = "the release's manifest didn't read"; return false; }
    const Json& b = m["builds"][VEGAS_FLAVOR];
    u.version = m["version"].str;
    u.asset_sha256 = b["sha256"].str;
    for (auto& [n, url] : assets) if (n == b["asset"].str) u.asset_url = url;
    for (auto& [n, v] : b["files"].obj) u.files.emplace_back(n, v.str);
    if (u.version.empty() || u.asset_url.empty() || u.asset_sha256.size() != 64 || u.files.empty()) { err = "the release's manifest is incomplete"; return false; }
    for (auto& [n, h] : u.files)
        if (!setup::safe_name(n) || h.size() != 64) { err = "the release's manifest is malformed"; return false; }
    return true;
}

bool dlls_present() {
    const fs::path d = host_exe_dir();
    std::error_code ec;
    return fs::exists(d / "avcodec-61.dll", ec) && fs::exists(d / "avutil-59.dll", ec) && fs::exists(d / "mspack-lzx.dll", ec);
}

// Downloads the release's package, checks it, and puts its files beside the exe. The exe itself only when
// Replace_exe (a release build behind the latest): the running one is moved aside (VegasLink.exe.old, removed
// at the next start) and the new one takes its name. Returns whether the exe was replaced.
bool apply_update(const Update& u, bool replace_exe, std::function<void(int)> pct, const std::atomic<bool>* cancel, std::string& err) {
    const fs::path work = host_data_dir() / "update", zip = work / "package.zip", x = work / "files";
    std::error_code ec;
    fs::remove_all(work, ec);
    fs::create_directories(x, ec);
    if (!download(u.asset_url, nullptr, zip, [&](uint64_t g, uint64_t t) { if (t) pct((int)(g * 90 / t)); }, cancel, err)) return false;
    if (sha256_file(zip) != u.asset_sha256) { err = "the download doesn't match the release (damaged?): nothing changed"; return false; }
    if (!extract_archive(zip, x, work / "extract.log")) { err = "couldn't unpack the download"; return false; }
    for (auto& [n, h] : u.files)
        if (sha256_file(x / n) != h) { err = "a downloaded file doesn't match the release: nothing changed"; return false; }
    pct(95);
    const fs::path dir = host_exe_dir();
    bool exe = false;
    for (auto& [n, h] : u.files) {
        const bool is_exe = setup::lower(n) == "vegaslink.exe";
        if (is_exe && !replace_exe) continue;
        if (!is_exe && sha256_file(dir / n) == h) continue;       // (already that one)
        if (is_exe) {
            wchar_t self[MAX_PATH];
            GetModuleFileNameW(nullptr, self, MAX_PATH);
            const fs::path old = fs::path(self).wstring() + L".old";
            fs::remove(old, ec);
            if (!MoveFileExW(self, old.c_str(), MOVEFILE_REPLACE_EXISTING)) { err = "couldn't move the running VegasLink.exe aside"; return false; }
            if (!CopyFileW((x / n).c_str(), self, FALSE)) {
                MoveFileExW(old.c_str(), self, MOVEFILE_REPLACE_EXISTING);
                err = "couldn't put the new VegasLink.exe in place";
                return false;
            }
            exe = true;
        } else if (!CopyFileW((x / n).c_str(), (dir / n).c_str(), FALSE)) {
            err = "couldn't replace " + n + " (is VegasLink running?)";
            return false;
        }
    }
    fs::remove_all(work, ec);
    pct(100);
    return exe;
}

// ------------------------------------------------------------------ window --
enum Page { WELCOME, FILES, WORKING, HOME, SETTINGS, NAME };
enum : UINT { MSG_STATUS = WM_APP + 1, MSG_PROGRESS, MSG_INSTALLED, MSG_UPDATED, MSG_UPDATE_FAILED, MSG_UP_TO_DATE };
enum : int {
    ID_NEXT = 100, ID_BACK, ID_OWN, ID_DISC, ID_FOLDER, ID_TU, ID_GUIDE, ID_INSTALL, ID_CANCEL, ID_PLAY, ID_SETTINGS,
    ID_REINSTALL, ID_DATA, ID_SAVE, ID_CROSSPLAY, ID_KEY, ID_RELAY, ID_NAME, ID_NAME_SAVE, ID_NAME_EDIT
};

struct Ui {
    HWND wnd = nullptr;
    HFONT font = nullptr, big = nullptr;
    int dpi = 96;
    Page page = WELCOME;
    std::vector<std::pair<Page, HWND>> controls;
    HWND title = nullptr, text = nullptr, own = nullptr, disc_edit = nullptr, disc_status = nullptr, tu_edit = nullptr, tu_status = nullptr,
         space = nullptr, install = nullptr, progress = nullptr, work_text = nullptr, status = nullptr, play = nullptr,
         crossplay = nullptr, key = nullptr, relay = nullptr, cancel = nullptr, note = nullptr, playing_as = nullptr,
         name_text = nullptr, name_edit = nullptr, name_status = nullptr, name_save = nullptr;
    player::File me;                   // (the player: name and pinned XUID, player.txt)
    setup::Game game;
    std::vector<uint8_t> xexp;
    bool game_ok = false, tu_ok = false, busy = false, play_now = false, restart = false;
    std::atomic<bool> cancel_flag{false};
    Settings settings;
    std::thread worker;
};
Ui* g;

int S(int v) { return MulDiv(v, g->dpi, 96); }

HWND add(Page p, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0, HFONT f = nullptr) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style, S(x), S(y), S(w), S(h), g->wnd, (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)(f ? f : g->font), TRUE);
    g->controls.emplace_back(p, c);
    return c;
}
void set_text(HWND c, const std::string& s) { SetWindowTextW(c, W(s).c_str()); }
std::string get_text(HWND c) {
    wchar_t b[1024];
    GetWindowTextW(c, b, 1024);
    return narrow(b);
}

void show(Page p) {
    g->page = p;
    for (auto& [cp, c] : g->controls) ShowWindow(c, cp == p ? SW_SHOW : SW_HIDE);
    static const char* titles[] = {"Welcome to VegasLink", "Your game files", "Installing", "VegasLink", "Settings", "Your name"};
    set_text(g->title, titles[p]);
    ShowWindow(g->title, SW_SHOW);
    if (p == HOME) SetFocus(g->play);
}

std::string gb(uint64_t b) {
    char s[32];
    snprintf(s, sizeof s, "%.1f GB", b / 1073741824.0);
    return s;
}
fs::path game_dir() { return host_exe_dir() / "game"; }

void update_space() {
    std::string s;
    if (g->game_ok) {
        ULARGE_INTEGER free{};
        GetDiskFreeSpaceExW(host_exe_dir().c_str(), &free, nullptr, nullptr);
        s = "Needs " + gb(g->game.bytes) + " in " + path_u8(host_exe_dir()) + "\\game (" + gb(free.QuadPart) + " free).";
        if (free.QuadPart && free.QuadPart < g->game.bytes) s += "  Not enough space on this drive.";
    }
    set_text(g->space, s);
    EnableWindow(g->install, g->game_ok && g->tu_ok);
}

void pick_game(const fs::path& p) {
    if (p.empty()) return;
    set_text(g->disc_edit, path_u8(p));
    set_text(g->disc_status, "Checking...");
    UpdateWindow(g->wnd);
    HCURSOR old = SetCursor(LoadCursor(nullptr, IDC_WAIT));
    const setup::Found f = setup::check_game(p, g->game);
    SetCursor(old);
    g->game_ok = f.ok;
    set_text(g->disc_status, (f.ok ? "✔ " : "✖ ") + f.message);
    update_space();
}
void pick_tu(const fs::path& p) {
    if (p.empty()) return;
    set_text(g->tu_edit, path_u8(p));
    const setup::Found f = setup::check_title_update(p, g->xexp);
    g->tu_ok = f.ok;
    set_text(g->tu_status, (f.ok ? "✔ " : "✖ ") + f.message);
    update_space();
}

fs::path open_file(const wchar_t* title, const wchar_t* filter) {
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.hwndOwner = g->wnd;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? fs::path(file) : fs::path();
}
fs::path open_folder() {
    fs::path r;
    IFileOpenDialog* d = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog, (void**)&d))) {
        DWORD o = 0;
        d->GetOptions(&o);
        d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        d->SetTitle(L"Choose the folder with your game's files (the one with default.xex)");
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->Show(g->wnd)) && SUCCEEDED(d->GetResult(&it))) {
            PWSTR s = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &s))) { r = s; CoTaskMemFree(s); }
            it->Release();
        }
        d->Release();
    }
    return r;
}

void post_status(UINT msg, const std::string& s) { PostMessageW(g->wnd, msg, 0, (LPARAM) new std::string(s)); }

// the background check for a newer VegasLink (and, if the DLLs are missing, getting them)
void start_update_check(bool user_asked) {
    if (g->busy) return;
    if (g->worker.joinable()) g->worker.join();
    const bool dev = std::string(VEGAS_VERSION) == "dev";
    if (dev && dlls_present() && !user_asked) {
        set_text(g->status, "Developer build " + std::string(VEGAS_FLAVOR) + ": automatic updates are off.");
        return;
    }
    g->busy = true;
    set_text(g->status, "Checking for updates...");
    g->worker = std::thread([dev = dev, repo = g->settings.releases] {
        Update u;
        std::string err;
        if (!latest_release(repo, u, err)) { post_status(MSG_UPDATE_FAILED, "Couldn't check for updates (" + err + ")."); return; }
        const bool newer = !dev && u.version != VEGAS_VERSION;
        if (!newer && dlls_present()) { post_status(MSG_UP_TO_DATE, dev ? "Developer build; the latest release is " + u.version + "." : "Up to date (" + u.version + ")."); return; }
        post_status(MSG_STATUS, newer ? "Updating to " + u.version + "..." : "Getting VegasLink's sound libraries...");
        const bool exe = apply_update(u, newer, [](int p) { PostMessageW(g->wnd, MSG_PROGRESS, p, 0); }, &g->cancel_flag, err);
        if (!err.empty()) { post_status(MSG_UPDATE_FAILED, "Update failed: " + err); return; }
        post_status(MSG_UPDATED, exe ? "Updated to " + u.version + ": restarting." : "Ready.");
    });
}

void start_install() {
    if (g->busy || !g->game_ok || !g->tu_ok) return;
    if (g->worker.joinable()) g->worker.join();
    g->busy = true;
    g->cancel_flag = false;
    show(WORKING);
    set_text(g->work_text, "Copying your game files...");
    SendMessageW(g->progress, PBM_SETPOS, 0, 0);
    g->worker = std::thread([] {
        setup::Progress pr;
        pr.cancel = &g->cancel_flag;
        int last = -1;
        pr.report = [&](uint64_t done, uint64_t total, const std::string&) {
            const int p = total ? (int)(done * 100 / total) : 100;
            if (p != last) { last = p; PostMessageW(g->wnd, MSG_PROGRESS, p, 0); }
        };
        std::string err;
        const bool ok = setup::install(g->game, g->xexp, game_dir(), pr, err);
        post_status(MSG_INSTALLED, ok ? "" : err);
    });
}

void build_ui() {
    const int W0 = 600;
    g->title = add(WELCOME, L"STATIC", L"", 0, 24, 18, W0 - 48, 34, 0, g->big);
    g->controls.pop_back();   // (shown on every page)

    // welcome
    add(WELCOME, L"STATIC",
        L"VegasLink runs Tom Clancy's Rainbow Six Vegas (Xbox 360) on your PC, and lets you play online with Xbox 360 hosts.\r\n\r\n"
        L"VegasLink comes with no game files. To play, you need your own copy of the game: your disc image (or the files from "
        L"your disc) and the game's title update from your Xbox 360. Setup checks they are the versions VegasLink is built from "
        L"and copies what the game needs into the game folder beside VegasLink.exe. None of the game's files are downloaded.\r\n\r\n"
        L"VegasLink is a fan project, not affiliated with or endorsed by Ubisoft or Microsoft. Rainbow Six and Xbox are "
        L"trademarks of their owners.",
        0, 24, 64, W0 - 48, 200);
    g->own = add(WELCOME, L"BUTTON", L"I own this game, and the files I'll use are from my own copy.", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 276, W0 - 48, 24, ID_OWN);
    HWND next = add(WELCOME, L"BUTTON", L"Next", BS_DEFPUSHBUTTON | WS_TABSTOP, W0 - 24 - 110, 330, 110, 32, ID_NEXT);
    EnableWindow(next, FALSE);

    // files
    add(FILES, L"STATIC", L"1.  Your game: a disc image (.iso), or the folder with its files", 0, 24, 62, W0 - 48, 20);
    g->disc_edit = add(FILES, L"EDIT", L"", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL, 24, 86, W0 - 48 - 230, 26);
    add(FILES, L"BUTTON", L"Disc image...", WS_TABSTOP, W0 - 24 - 222, 85, 110, 28, ID_DISC);
    add(FILES, L"BUTTON", L"Folder...", WS_TABSTOP, W0 - 24 - 106, 85, 106, 28, ID_FOLDER);
    g->disc_status = add(FILES, L"STATIC", L"", 0, 24, 116, W0 - 48, 36);
    add(FILES, L"STATIC", L"2.  Its title update: default.xexp, or the update package from your console", 0, 24, 162, W0 - 48, 20);
    g->tu_edit = add(FILES, L"EDIT", L"", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL, 24, 186, W0 - 48 - 118, 26);
    add(FILES, L"BUTTON", L"Choose...", WS_TABSTOP, W0 - 24 - 106, 185, 106, 28, ID_TU);
    g->tu_status = add(FILES, L"STATIC", L"", 0, 24, 216, W0 - 48, 36);
    add(FILES, L"BUTTON", L"How do I get these from my Xbox 360?", BS_FLAT | WS_TABSTOP, 24, 258, 290, 26, ID_GUIDE);
    g->space = add(FILES, L"STATIC", L"", 0, 24, 292, W0 - 48, 34);
    add(FILES, L"BUTTON", L"Back", WS_TABSTOP, 24, 330, 110, 32, ID_BACK);
    g->install = add(FILES, L"BUTTON", L"Install", BS_DEFPUSHBUTTON | WS_TABSTOP, W0 - 24 - 110, 330, 110, 32, ID_INSTALL);
    EnableWindow(g->install, FALSE);

    // working
    g->work_text = add(WORKING, L"STATIC", L"", 0, 24, 110, W0 - 48, 24);
    g->progress = add(WORKING, PROGRESS_CLASSW, L"", 0, 24, 140, W0 - 48, 24);
    SendMessageW(g->progress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    // (on the other side from Install: a double-click on Install mustn't land on Cancel)
    g->cancel = add(WORKING, L"BUTTON", L"Cancel", WS_TABSTOP, 24, 330, 110, 32, ID_CANCEL);

    // home
    add(HOME, L"STATIC", W(std::string("Version ") + VEGAS_VERSION + " (" + VEGAS_FLAVOR + ")").c_str(), 0, 24, 58, W0 - 48, 20);
    g->status = add(HOME, L"STATIC", L"", 0, 24, 90, W0 - 48, 40);
    g->play = add(HOME, L"BUTTON", L"Play", BS_DEFPUSHBUTTON | WS_TABSTOP, 24, 150, W0 - 48, 64, ID_PLAY, g->big);
    g->note = add(HOME, L"STATIC", L"", 0, 24, 232, W0 - 48, 40);
    g->playing_as = add(HOME, L"STATIC", L"", 0, 24, 286, W0 - 48 - 160, 24);
    add(HOME, L"BUTTON", L"Change name...", WS_TABSTOP, W0 - 24 - 150, 280, 150, 30, ID_NAME);
    add(HOME, L"BUTTON", L"Settings...", WS_TABSTOP, 24, 330, 130, 32, ID_SETTINGS);
    add(HOME, L"BUTTON", L"Reinstall game files...", WS_TABSTOP, 164, 330, 190, 32, ID_REINSTALL);
    add(HOME, L"BUTTON", L"Saves && logs", WS_TABSTOP, W0 - 24 - 130, 330, 130, 32, ID_DATA);

    // name
    g->name_text = add(NAME, L"STATIC", L"", 0, 24, 62, W0 - 48, 60);
    g->name_edit = add(NAME, L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 24, 130, 300, 28, ID_NAME_EDIT);
    SendMessageW(g->name_edit, EM_LIMITTEXT, 15, 0);
    g->name_status = add(NAME, L"STATIC", L"", 0, 24, 168, W0 - 48, 44);
    add(NAME, L"BUTTON", L"Back", WS_TABSTOP, 24, 330, 110, 32, ID_BACK);
    g->name_save = add(NAME, L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, W0 - 24 - 110, 330, 110, 32, ID_NAME_SAVE);

    // settings
    g->crossplay = add(SETTINGS, L"BUTTON", L"Crossplay: join games hosted on Xbox 360 consoles (through the VegasLink relay)", BS_AUTOCHECKBOX | WS_TABSTOP, 24, 66, W0 - 48, 24, ID_CROSSPLAY);
    add(SETTINGS, L"STATIC", L"Your crossplay key (from whoever runs the relay):", 0, 24, 104, W0 - 48, 20);
    g->key = add(SETTINGS, L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL | ES_PASSWORD, 24, 126, W0 - 48, 26, ID_KEY);
    add(SETTINGS, L"STATIC", L"Relay:", 0, 24, 166, W0 - 48, 20);
    g->relay = add(SETTINGS, L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 24, 188, W0 - 48, 26, ID_RELAY);
    add(SETTINGS, L"STATIC", L"Your key is kept on this PC only, and sent only to the relay.", 0, 24, 222, W0 - 48, 20);
    add(SETTINGS, L"BUTTON", L"Back", WS_TABSTOP, 24, 330, 110, 32, ID_BACK);
    add(SETTINGS, L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, W0 - 24 - 110, 330, 110, 32, ID_SAVE);
}

std::string date_of(int64_t t) {
    const time_t tt = (time_t)t;
    char b[64] = "";
    if (const tm* lt = localtime(&tt)) strftime(b, sizeof b, "%A, %B %d at %I:%M %p", lt);
    return b;
}

// The name page. First: the player hasn't chosen a name yet (Play brought them here).
void show_name(bool first) {
    show(NAME);
    set_text(g->name_edit, g->me.name);
    const int64_t wait = player::next_change(g->me, (int64_t)time(nullptr));
    set_text(g->name_text, first ? "Choose the name other players see. You can change it once a week, so choose carefully."
                                 : "The name other players see. You can change it once a week.");
    SendMessageW(g->name_edit, EM_SETREADONLY, wait != 0, 0);
    EnableWindow(g->name_save, wait == 0);
    set_text(g->name_status, wait ? "You can change your name again on " + date_of(wait) + "."
                                  : "Up to 15 letters, numbers and spaces, starting with a letter.");
    if (!wait) { SetFocus(g->name_edit); SendMessageW(g->name_edit, EM_SETSEL, 0, -1); }
}

void go_home() {
    show(HOME);
    set_text(g->playing_as, "Playing as " + g->me.name);
    set_text(g->note, !g->settings.crossplay ? "Crossplay is off (Settings)."
                      : g->settings.key.empty() ? "To join Xbox 360 hosts, enter your crossplay key under Settings."
                                                : "Crossplay is on: Xbox 360 hosts are in the game's Xbox Live menu.");
    start_update_check(false);
}

LRESULT CALLBACK proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_COMMAND:
        if (HIWORD(wp) != BN_CLICKED) return 0;     // (buttons' clicks only: not the edit boxes' notices)
        if (LOWORD(wp) == IDOK) {           // (Enter: the page's main button)
            static const int main_button[] = {ID_NEXT, ID_INSTALL, 0, ID_PLAY, ID_SAVE, ID_NAME_SAVE};
            const int id = main_button[g->page];
            if (id && IsWindowEnabled(GetDlgItem(w, id))) SendMessageW(w, WM_COMMAND, id, 0);
            return 0;
        }
        switch (LOWORD(wp)) {
        case ID_OWN: EnableWindow(GetDlgItem(w, ID_NEXT), SendMessageW(g->own, BM_GETCHECK, 0, 0) == BST_CHECKED); break;
        case ID_NEXT: show(FILES); break;
        case ID_BACK:
            if (g->page == SETTINGS || g->page == NAME || setup::installed(game_dir())) go_home();
            else show(WELCOME);
            break;
        case ID_DISC:
            pick_game(open_file(L"Choose your Rainbow Six Vegas (Xbox 360) disc image",
                                L"Disc images (*.iso, *.xiso)\0*.iso;*.xiso\0All files\0*.*\0"));
            break;
        case ID_FOLDER: pick_game(open_folder()); break;
        case ID_TU: pick_tu(open_file(L"Choose the title update: default.xexp, or the update package from your console", L"All files\0*.*\0")); break;
        case ID_GUIDE: ShellExecuteW(w, L"open", W(GUIDE_URL).c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case ID_INSTALL: start_install(); break;
        case ID_CANCEL:
            if (g->busy && MessageBoxW(w, L"Stop installing? You can install again any time.", L"VegasLink",
                                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES)
                g->cancel_flag = true;
            break;
        case ID_PLAY:
            if (g->busy) break;
            if (!g->me.changed) { show_name(true); break; }      // (a name first)
            g->play_now = true;
            DestroyWindow(w);
            break;
        case ID_NAME: if (!g->busy) show_name(false); break;
        case ID_NAME_SAVE: {
            std::string n = trim(get_text(g->name_edit)), why;
            const int64_t now = (int64_t)time(nullptr);
            if (player::next_change(g->me, now)) break;
            if (!player::valid_name(n, why)) { set_text(g->name_status, why); break; }
            if (n == g->me.name && g->me.changed) { go_home(); break; }   // (unchanged: no new week)
            player::File f = g->me;
            f.name = n;
            f.changed = now;                                            // (the XUID stays: the saves stay)
            if (!player::save(f)) { set_text(g->name_status, "Couldn't save the name (" + path_u8(player::path()) + ")."); break; }
            g->me = f;
            go_home();
            break;
        }
        case ID_SETTINGS:
            SendMessageW(g->crossplay, BM_SETCHECK, g->settings.crossplay ? BST_CHECKED : BST_UNCHECKED, 0);
            set_text(g->key, g->settings.key);
            set_text(g->relay, g->settings.relay);
            show(SETTINGS);
            break;
        case ID_SAVE:
            g->settings.crossplay = SendMessageW(g->crossplay, BM_GETCHECK, 0, 0) == BST_CHECKED;
            g->settings.key = get_text(g->key);
            g->settings.key.erase(std::remove_if(g->settings.key.begin(), g->settings.key.end(), [](char c) { return c == ' ' || c == '\t'; }), g->settings.key.end());
            g->settings.relay = trim(get_text(g->relay));
            if (g->settings.relay.empty()) g->settings.relay = DEFAULT_RELAY;
            save_settings(g->settings);
            go_home();
            break;
        case ID_REINSTALL: if (!g->busy) show(FILES); break;
        case ID_DATA: ShellExecuteW(w, L"open", host_data_dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        }
        return 0;
    case MSG_PROGRESS:
        SendMessageW(g->progress, PBM_SETPOS, wp, 0);
        if (g->page == HOME) {
            std::string s = get_text(g->status);
            const size_t k = s.find(" (");
            set_text(g->status, s.substr(0, k) + " (" + std::to_string((int)wp) + "%)");
        }
        return 0;
    case MSG_STATUS: case MSG_UPDATED: case MSG_UPDATE_FAILED: case MSG_UP_TO_DATE: case MSG_INSTALLED: {
        std::unique_ptr<std::string> s((std::string*)lp);
        if (m != MSG_STATUS) g->busy = false;
        if (m == MSG_INSTALLED) {
            if (s->empty()) { go_home(); set_text(g->status, "Installed. Checking for updates..."); }
            else { show(FILES); set_text(g->space, "Not installed: " + *s); }
            return 0;
        }
        set_text(g->status, *s);
        if (m == MSG_UPDATED && s->find("restarting") != std::string::npos) { g->restart = true; DestroyWindow(w); }
        return 0;
    }
    case WM_CLOSE:
        if (g->busy) {
            if (g->page == WORKING && MessageBoxW(w, L"Stop installing and close VegasLink?", L"VegasLink",
                                                  MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
                return 0;
            g->cancel_flag = true;
        }
        DestroyWindow(w);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

// (the setup window alone is drawn at the display's scale: the game's own window keeps its usual awareness)
void dpi_aware_thread() {
    using Fn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (auto f = (Fn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext"))
        f(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
}
int system_dpi() {
    using Fn = UINT(WINAPI*)();
    if (auto f = (Fn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem")) return (int)f();
    return 96;
}

}  // namespace

// Returns true to start the game (settings applied), false to quit.
bool launcher_run(int argc, char** argv) {
    // (an update's leftover: the exe it replaced)
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::error_code ec;
        for (int i = 0; i < 20 && fs::exists(std::wstring(self) + L".old", ec); i++) {
            fs::remove(std::wstring(self) + L".old", ec);
            if (ec) Sleep(250);
        }
    }
    const char* skip = getenv("VEGAS_NO_LAUNCHER");
    std::error_code ec;
    if (argc > 1 || (skip && *skip && *skip != '0') || fs::exists(host_exe_dir() / "default.xex", ec)) return true;

    Ui ui;
    g = &ui;
    ui.settings = load_settings();
    ui.me = player::load_pinned();     // (the XUID pinned before any rename: the player's saves stay theirs)
    dpi_aware_thread();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    ui.dpi = system_dpi();
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof ncm;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    ui.font = CreateFontW(-S(15), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    ui.big = CreateFontW(-S(24), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIconW(wc.hInstance, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"VegasLinkSetup";
    RegisterClassW(&wc);
    RECT r{0, 0, S(600), S(380)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    ui.wnd = CreateWindowExW(0, wc.lpszClassName, L"VegasLink", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                             nullptr, nullptr, wc.hInstance, nullptr);
    if (!ui.wnd) return true;
    build_ui();
    if (setup::installed(game_dir())) go_home();
    else show(WELCOME);
    ShowWindow(ui.wnd, SW_SHOW);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(ui.wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ui.cancel_flag = true;
    if (ui.worker.joinable()) ui.worker.join();
    DeleteObject(ui.font);
    DeleteObject(ui.big);
    g = nullptr;
    if (ui.restart) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        start_process(self, {}, host_exe_dir());
        return false;
    }
    if (!ui.play_now) return false;
    apply_settings(ui.settings);
    return true;
}
#endif

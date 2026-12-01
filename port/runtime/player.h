// player.h - the player's identity: a gamertag and an offline XUID, kept in the data folder's player.txt.
//
// The XUID is made once and never changes (the game stamps it into what it saves; a different one would be a
// different player): renaming changes only the name. For a player from before the file existed, the XUID is
// the one their name and computer made then (legacy_xuid), so their saves stay theirs. The name follows the
// Xbox gamertag rules, and can change once a week (NAME_COOLDOWN). vegaslink.env's VEGAS_GAMERTAG and
// VEGAS_XUID still override both, for testing.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

std::filesystem::path host_data_dir();

namespace player {

constexpr int64_t NAME_COOLDOWN = 7 * 24 * 3600;      // seconds between name changes

struct File {
    uint64_t xuid = 0;
    std::string name;
    int64_t changed = 0;       // unix time of the last name change (0: never chosen)
};

inline std::filesystem::path path() { return host_data_dir() / "player.txt"; }

inline File load() {
    File f;
    std::ifstream in(path());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t sp = line.find(' ');
        if (sp == std::string::npos || line[0] == '#') continue;
        const std::string k = line.substr(0, sp), v = line.substr(sp + 1);
        if (k == "xuid") f.xuid = strtoull(v.c_str(), nullptr, 16);
        else if (k == "name") f.name = v;
        else if (k == "changed") f.changed = strtoll(v.c_str(), nullptr, 10);
    }
    return f;
}

inline bool save(const File& f) {
    std::error_code ec;
    std::filesystem::create_directories(path().parent_path(), ec);
    const std::filesystem::path tmp = path().string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        char x[32];
        snprintf(x, sizeof x, "%016llx", (unsigned long long)f.xuid);
        out << "# VegasLink's player: the XUID never changes (your saves are tied to it)\n"
            << "xuid " << x << "\nname " << f.name << "\nchanged " << f.changed << "\n";
        if (!out) return false;
    }
    std::filesystem::rename(tmp, path(), ec);
    return !ec;
}

inline std::string computer_name() {
#ifdef _WIN32
    const char* c = getenv("COMPUTERNAME");
#else
    const char* c = getenv("HOSTNAME");
#endif
    return c ? c : "";
}

// What a player's name was before player.txt: VEGAS_GAMERTAG, else the computer's name, else "Player".
inline std::string legacy_name() {
    std::string n;
    if (const char* g = getenv("VEGAS_GAMERTAG"); g && *g) n = g;
    else n = computer_name();
    if (n.empty()) n = "Player";
    if (n.size() > 15) n.resize(15);
    return n;
}

// The XUID that name and this computer made before player.txt (a hash of both).
inline uint64_t legacy_xuid(const std::string& name) {
    const std::string host = computer_name();
    uint64_t h = 1469598103934665603ull;
    for (char c : host) h = (h ^ (uint8_t)c) * 1099511628211ull;
    for (char c : name) h = (h ^ (uint8_t)c) * 1099511628211ull;
    return 0xE000000000000000ull | (h & 0x0000FFFFFFFFFFFFull);
}

// player.txt, with the XUID pinned if it wasn't yet (the legacy one: the player keeps their saves).
inline File load_pinned() {
    File f = load();
    if (!f.xuid) {
        if (f.name.empty()) f.name = legacy_name();
        f.xuid = legacy_xuid(legacy_name());
        save(f);
    }
    return f;
}

// The Xbox gamertag rules: 1-15 characters, letters, digits and single spaces, starting with a letter.
inline bool valid_name(const std::string& n, std::string& why) {
    if (n.empty() || n.size() > 15) { why = "A name is 1 to 15 characters."; return false; }
    if (!isalpha((unsigned char)n[0])) { why = "A name starts with a letter."; return false; }
    if (n.back() == ' ') { why = "A name can't end with a space."; return false; }
    for (size_t i = 0; i < n.size(); i++) {
        const unsigned char c = (unsigned char)n[i];
        if (c >= 0x80 || !(isalnum(c) || c == ' ')) { why = "Only letters, numbers and spaces."; return false; }
        if (c == ' ' && n[i + 1] == ' ') { why = "Only one space at a time."; return false; }
    }
    return true;
}

// When the name may next change (0: now). A clock turned back doesn't shorten the wait.
inline int64_t next_change(const File& f, int64_t now) {
    if (!f.changed) return 0;
    const int64_t at = f.changed + NAME_COOLDOWN;
    return now >= at ? 0 : at;
}

}  // namespace player

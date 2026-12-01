// setup_core.h - what VegasLink's setup does with the player's own game files: reads their Xbox 360 disc
// image (or a folder of its files) and their title update (default.xexp, or the update package as their
// console keeps it), checks both are the versions VegasLink is built from, and copies the files the game
// needs - nothing from the game is part of VegasLink. Portable (the setup window is launcher.cpp; the
// tests, port/tools/setup_test.cpp, run it on Linux).
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "sha1.h"

#ifndef VEGAS_PATH_U8
#define VEGAS_PATH_U8
// a path as UTF-8 in a std::string (C++17 and C++20 alike: C++20's u8string() is std::u8string)
inline std::string path_u8(const std::filesystem::path& p) {
    const auto u = p.u8string();
    return std::string(u.begin(), u.end());
}
inline std::string path_u8_generic(const std::filesystem::path& p) {
    const auto u = p.generic_u8string();
    return std::string(u.begin(), u.end());
}
#endif

namespace setup {
namespace fs = std::filesystem;

// the versions VegasLink is built from (docs/XEX-NOTES.md): Rainbow Six Vegas, title 555307D6, and its
// title update
constexpr uint32_t TITLE_ID = 0x555307D6;
constexpr const char* XEX_SHA1 = "35bb3760010d087bc238082023e86374b1d673ed";
constexpr const char* XEXP_SHA1 = "31ce118cdd3535a322ed21eb625780be91c361d6";

inline uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
inline uint32_t le24(const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16; }
inline uint32_t le32(const uint8_t* p) { return le24(p) | (uint32_t)p[3] << 24; }
inline uint32_t be24(const uint8_t* p) { return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2]; }
inline uint32_t be32(const uint8_t* p) { return be24(p) << 8 | p[3]; }
inline std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// a file read at 64-bit offsets (disc images are 7-8 GB). On Windows through the C runtime's 64-bit calls:
// C++ streams there seek with a 32-bit offset, and nothing past 2 GB of an image would read.
class File {
public:
    explicit File(const fs::path& p) {
#ifdef _WIN32
        f_ = _wfopen(p.c_str(), L"rb");
        if (f_ && _fseeki64(f_, 0, SEEK_END) == 0) size_ = (uint64_t)_ftelli64(f_);
#else
        f_ = fopen(p.c_str(), "rb");
        if (f_ && fseeko(f_, 0, SEEK_END) == 0) size_ = (uint64_t)ftello(f_);
#endif
    }
    ~File() { if (f_) fclose(f_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool ok() const { return f_ != nullptr; }
    uint64_t size() const { return size_; }
    bool read(uint64_t off, void* dst, size_t n) {
        if (!f_ || off + n > size_) return false;
#ifdef _WIN32
        if (_fseeki64(f_, (int64_t)off, SEEK_SET) != 0) return false;
#else
        if (fseeko(f_, (off_t)off, SEEK_SET) != 0) return false;
#endif
        return fread(dst, 1, n, f_) == n;
    }
private:
    FILE* f_ = nullptr;
    uint64_t size_ = 0;
};

// ------------------------------------------------------------------ the disc --
// An Xbox 360 disc image's file system (XDVDFS): full XGD2/XGD3 dumps and images of the game partition only.
struct Entry {
    std::string path;          // '/' separators
    uint64_t offset = 0;       // in the image
    uint64_t size = 0;
    bool dir = false;
};

inline bool safe_name(const std::string& n) {
    if (n.empty() || n == "." || n == ".." || n.size() > 255) return false;
    for (unsigned char c : n)
        if (c < 0x20 || strchr("/\\:*?\"<>|", c)) return false;
    return true;
}

struct Disc {
    uint64_t base = 0;
    std::vector<Entry> entries;

    bool open(File& img) {
        static const uint64_t layouts[] = {0x00000000, 0x02080000, 0x0FD90000, 0x18300000};
        for (uint64_t l : layouts) {
            uint8_t vd[2048];
            if (!img.read(l + 32 * 2048, vd, sizeof vd) || memcmp(vd, "MICROSOFT*XBOX*MEDIA", 20) != 0) continue;
            base = l;
            std::set<uint32_t> seen;
            read_dir(img, "", le32(vd + 20), le32(vd + 24), seen, 0);
            std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
            return true;
        }
        return false;
    }

private:
    void read_dir(File& img, const std::string& prefix, uint32_t sector, uint32_t size, std::set<uint32_t>& seen, int depth) {
        if (!size || size > 64u * 1024 * 1024 || depth > 32 || !seen.insert(sector).second) return;
        std::vector<uint8_t> buf(size);
        if (!img.read(base + (uint64_t)sector * 2048, buf.data(), size)) return;
        std::vector<size_t> stack{0};
        std::set<size_t> visited;
        while (!stack.empty()) {
            const size_t o = stack.back();
            stack.pop_back();
            if (o + 14 > buf.size() || !visited.insert(o).second) continue;
            const uint16_t left = le16(&buf[o]), right = le16(&buf[o + 2]);
            if (left == 0xFFFF && right == 0xFFFF) continue;
            const uint8_t nl = buf[o + 13];
            if (!nl || o + 14 + nl > buf.size()) continue;
            const std::string name((const char*)&buf[o + 14], nl);
            Entry e;
            const uint32_t s = le32(&buf[o + 4]);
            e.offset = base + (uint64_t)s * 2048;
            e.size = le32(&buf[o + 8]);
            e.dir = (buf[o + 12] & 0x10) != 0;
            if (safe_name(name)) {
                e.path = prefix + name;
                entries.push_back(e);
                if (e.dir) read_dir(img, e.path + "/", s, (uint32_t)e.size, seen, depth + 1);
            }
            if (left && left != 0xFFFF) stack.push_back((size_t)left * 4);
            if (right && right != 0xFFFF) stack.push_back((size_t)right * 4);
        }
    }
};

// What the game needs of a disc: everything but the console's system update ($SystemUpdate, for the 360's
// dashboard). From a folder - which may also hold other things - the game's own: its executable, the files
// beside it and its folders, without the system update, a title update, or VegasLink's own files.
inline bool needed(const std::string& path, bool from_folder) {
    const std::string p = lower(path);
    const std::string top = p.substr(0, p.find('/'));
    if (top == "$systemupdate") return false;
    if (!from_folder) return true;
    if (top == "default.xexp" || top.rfind("vegaslink", 0) == 0 || top == "userdata" || top == "console-files" ||
        top == "game" || top.rfind("$", 0) == 0)
        return false;
    if (p.find('/') == std::string::npos) {                // (a file beside default.xex: the game's are .xex/.dll)
        const std::string ext = p.size() > 4 ? p.substr(p.size() - 4) : "";
        return (ext == ".xex" || ext == ".dll") && p.rfind("avcodec", 0) && p.rfind("avutil", 0);   // (not VegasLink's FFmpeg)
    }
    return true;
}

// ------------------------------------------------- the title update package --
inline void sha1_raw(const uint8_t* p, size_t n, uint8_t out[20]) {
    const std::string hx = sha1_hex(p, n);
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)strtoul(hx.substr(i * 2, 2).c_str(), nullptr, 16);
}

// A console content package (STFS: "LIVE", "PIRS" or "CON "): its file named Name, from the root, read with
// Shift: hash tables one per group of blocks (0: read-only packages, as title updates are) or in pairs (1).
inline bool stfs_extract_as(const std::vector<uint8_t>& d, const std::string& name, std::vector<uint8_t>& out, int shift,
                            uint32_t* title_id, uint32_t* content_type) {
    if (d.size() < 0x1000 || (memcmp(d.data(), "LIVE", 4) && memcmp(d.data(), "PIRS", 4) && memcmp(d.data(), "CON ", 4)))
        return false;
    const uint32_t header = be32(&d[0x340]);
    if (title_id) *title_id = be32(&d[0x360]);
    if (content_type) *content_type = be32(&d[0x344]);
    if (d[0x379] != 0x24 || header > 0x100000) return false;
    const uint64_t first = ((uint64_t)header + 0xFFF) & ~0xFFFull;
    auto backing = [&](uint64_t b) {            // a data block's place among the blocks, hash tables included
        uint64_t r = b + (((b + 0xAA) / 0xAA) << shift);
        if (b >= 0xAA) r += ((b + 0x70E4) / 0x70E4) << shift;
        if (b >= 0x70E4) r += ((b + 0x4AF768) / 0x4AF768) << shift;
        return r;
    };
    auto block = [&](uint64_t b) -> const uint8_t* {
        const uint64_t o = first + (backing(b) << 12);
        return o + 0x1000 <= d.size() ? &d[o] : nullptr;
    };
    // a data block's level-0 hash entry: its table just before its group of 170; of a pair, the copy whose
    // hash matches the block
    auto hash_entry = [&](uint64_t b) -> const uint8_t* {
        const uint8_t* data = block(b);
        if (!data) return nullptr;
        const uint64_t t = backing(b - b % 0xAA) - (1ull << shift);
        const uint8_t* best = nullptr;
        for (int copy = 0; copy < (1 << shift); copy++) {
            const uint64_t o = first + ((t + copy) << 12) + (b % 0xAA) * 0x18;
            if (o + 0x18 > d.size()) continue;
            if (!best) best = &d[o];
            uint8_t h[20];
            sha1_raw(data, 0x1000, h);
            if (!memcmp(&d[o], h, 20)) return &d[o];
        }
        return best;
    };
    auto read_chain = [&](uint32_t start, uint32_t count, bool consecutive, std::vector<uint8_t>& to) {
        uint32_t b = start;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* p = block(b);
            if (!p) return false;
            to.insert(to.end(), p, p + 0x1000);
            if (i + 1 == count) break;
            if (consecutive) b++;
            else {
                const uint8_t* h = hash_entry(b);
                if (!h) return false;
                b = be24(h + 0x15);
            }
        }
        return true;
    };
    uint32_t ft_count = le16(&d[0x37C]);
    if (!ft_count || ft_count > 0x1000) ft_count = (uint32_t)d[0x37C] << 8 | d[0x37D];
    std::vector<uint8_t> table;
    if (!ft_count || ft_count > 0x1000 || !read_chain(le24(&d[0x37E]), ft_count, false, table)) return false;
    {   // (the layout is right only if the file table's block matches its hash)
        const uint8_t* h = hash_entry(le24(&d[0x37E]));
        uint8_t got[20];
        sha1_raw(table.data(), 0x1000, got);
        if (!h || memcmp(h, got, 20) != 0) return false;
    }
    for (size_t o = 0; o + 0x40 <= table.size(); o += 0x40) {
        const uint8_t* e = &table[o];
        const uint8_t flags = e[0x28], nl = flags & 0x3F;
        if (!nl) break;
        if (flags & 0x80 || (e[0x32] != 0xFF || e[0x33] != 0xFF)) continue;     // (a folder, or not at the root)
        if (lower(std::string((const char*)e, std::min<size_t>(nl, 0x28))) != lower(name)) continue;
        const uint32_t size = be32(e + 0x34), blocks = le24(e + 0x29), start = le24(e + 0x2F);
        if ((uint64_t)blocks * 0x1000 < size) return false;
        out.clear();
        if (!read_chain(start, blocks, (flags & 0x40) != 0, out)) return false;
        out.resize(size);
        return true;
    }
    return false;
}

// Its file named Name: the layout the package says it has (its read-only flag), else the other - whichever
// its own block hashes confirm.
inline bool stfs_extract(const std::vector<uint8_t>& d, const std::string& name, std::vector<uint8_t>& out,
                         uint32_t* title_id = nullptr, uint32_t* content_type = nullptr) {
    if (d.size() < 0x1000) return false;
    const int said = (d[0x37B] & 1) ? 0 : 1;
    return stfs_extract_as(d, name, out, said, title_id, content_type) ||
           stfs_extract_as(d, name, out, 1 - said, title_id, content_type);
}

// ------------------------------------------------------------------ checks --
struct Found {
    bool ok = false;
    std::string message;               // for the player
};

inline bool read_whole(const fs::path& p, std::vector<uint8_t>& out, uint64_t max) {
    std::error_code ec;
    const uint64_t n = fs::file_size(p, ec);
    if (ec || n > max) return false;
    std::ifstream f(p, std::ios::binary);
    out.resize((size_t)n);
    return f.read((char*)out.data(), (std::streamsize)n) || n == 0;
}

inline uint32_t xex_title(const std::vector<uint8_t>& x) {
    if (x.size() < 24 || memcmp(x.data(), "XEX2", 4) != 0) return 0;
    const uint32_t count = be32(&x[20]);
    for (uint32_t i = 0; i < count && 24 + i * 8 + 8 <= x.size(); i++)
        if (be32(&x[24 + i * 8]) == 0x00040006) {
            const uint32_t v = be32(&x[24 + i * 8 + 4]);
            if (v + 16 <= x.size()) return be32(&x[v + 12]);
        }
    return 0;
}

// The game: a disc image, a folder of its files, or the default.xex in one. Fills the source (the image or
// the folder) and its executable.
struct Game {
    fs::path source;
    bool image = false;
    std::vector<uint8_t> xex;
    uint64_t bytes = 0;                // what will be copied
    size_t files = 0;
};

inline Found check_game(fs::path p, Game& g) {
    g = Game{};
    std::error_code ec;
    if (fs::is_regular_file(p, ec) && lower(p.filename().string()) == "default.xex") p = p.parent_path();
    if (fs::is_directory(p, ec)) {
        g.source = p;
        if (!read_whole(p / "default.xex", g.xex, 64ull << 20)) return {false, "That folder has no default.xex: choose the folder with the game's files, or your disc image."};
        for (auto it = fs::recursive_directory_iterator(p, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!it->is_regular_file(ec)) continue;
            const std::string rel = path_u8_generic(fs::relative(it->path(), p, ec));
            if (needed(rel, true)) { g.bytes += it->file_size(ec); g.files++; }
        }
    } else {
        File img(p);
        if (!img.ok()) return {false, "Can't open that file."};
        Disc disc;
        if (!disc.open(img)) return {false, "That isn't an Xbox 360 disc image (no disc file system in it)."};
        g.source = p;
        g.image = true;
        for (const Entry& e : disc.entries) {
            if (e.dir) continue;
            if (lower(e.path) == "default.xex" && e.size < (64u << 20)) {
                g.xex.resize((size_t)e.size);
                if (!img.read(e.offset, g.xex.data(), g.xex.size())) return {false, "Can't read the disc's default.xex: is the image complete?"};
            }
            if (needed(e.path, false)) { g.bytes += e.size; g.files++; }
        }
        if (g.xex.empty()) return {false, "That disc image has no default.xex: not an Xbox 360 game disc."};
    }
    if (xex_title(g.xex) != TITLE_ID) return {false, "That isn't Tom Clancy's Rainbow Six Vegas for the Xbox 360."};
    if (sha1_hex(g.xex.data(), g.xex.size()) != XEX_SHA1)
        return {false, "That's Rainbow Six Vegas, but not the disc version VegasLink is built from (a different region or release)."};
    return {true, "Rainbow Six Vegas (Xbox 360): the right version."};
}

// The title update: default.xexp, or the update package from the console. Fills xexp.
inline Found check_title_update(const fs::path& p, std::vector<uint8_t>& xexp) {
    std::vector<uint8_t> d;
    if (!read_whole(p, d, 512ull << 20)) return {false, "Can't read that file."};
    uint32_t title = 0, type = 0;
    if (stfs_extract(d, "default.xexp", xexp, &title, &type)) {
        if (title != TITLE_ID) return {false, "That update package is for another game."};
    } else if (!memcmp(d.data(), "LIVE", 4) || !memcmp(d.data(), "PIRS", 4) || !memcmp(d.data(), "CON ", 4)) {
        return {false, "That package has no default.xexp in it: is it Rainbow Six Vegas's title update?"};
    } else {
        xexp.swap(d);
    }
    if (sha1_hex(xexp.data(), xexp.size()) != XEXP_SHA1)
        return {false, "That isn't the title update VegasLink is built from (title update #3 for Rainbow Six Vegas)."};
    return {true, "The title update: the right version."};
}

// --------------------------------------------------------------- copying --
struct Progress {
    std::function<void(uint64_t done, uint64_t total, const std::string& file)> report;
    const std::atomic<bool>* cancel = nullptr;
    bool cancelled() const { return cancel && cancel->load(); }
};

// The game's files to To (game\), then the title update; vegaslink-install.txt last, so a folder without it
// is an install that didn't finish.
inline bool install(const Game& g, const std::vector<uint8_t>& xexp, const fs::path& to, Progress& pr, std::string& err) {
    std::error_code ec;
    fs::remove(to / "vegaslink-install.txt", ec);
    fs::create_directories(to, ec);
    if (ec) { err = "Can't create " + path_u8(to) + ": " + ec.message(); return false; }
    std::vector<char> buf(4 << 20);
    uint64_t done = 0;
    size_t copied = 0;
    auto copy_stream = [&](auto&& read, uint64_t size, const std::string& rel) {
        const fs::path dst = to / fs::u8path(rel);
        fs::create_directories(dst.parent_path(), ec);
        std::ofstream o(dst, std::ios::binary | std::ios::trunc);
        if (!o) { err = "Can't write " + path_u8(dst); return false; }
        for (uint64_t off = 0; off < size;) {
            if (pr.cancelled()) { err = "Cancelled."; return false; }
            const size_t n = (size_t)std::min<uint64_t>(size - off, buf.size());
            if (!read(off, buf.data(), n)) { err = "Can't read " + rel + " (is the source complete?)"; return false; }
            o.write(buf.data(), (std::streamsize)n);
            if (!o) { err = "Can't write " + path_u8(dst) + " (is the drive full?)"; return false; }
            off += n;
            done += n;
            if (pr.report) pr.report(done, g.bytes, rel);
        }
        copied++;
        return true;
    };
    if (g.image) {
        File img(g.source);
        Disc disc;
        if (!img.ok() || !disc.open(img)) { err = "Can't read the disc image."; return false; }
        for (const Entry& e : disc.entries) {
            if (e.dir || !needed(e.path, false)) continue;
            if (!copy_stream([&](uint64_t off, char* b, size_t n) { return img.read(e.offset + off, b, n); }, e.size, e.path)) return false;
        }
    } else {
        std::vector<fs::path> files;
        for (auto it = fs::recursive_directory_iterator(g.source, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file(ec) && needed(path_u8_generic(fs::relative(it->path(), g.source, ec)), true)) files.push_back(it->path());
        if (fs::weakly_canonical(g.source, ec) == fs::weakly_canonical(to, ec)) files.clear();   // (installed already)
        for (const fs::path& f : files) {
            File in(f);
            if (!copy_stream([&](uint64_t off, char* b, size_t n) { return in.read(off, b, n); }, in.size(),
                             path_u8_generic(fs::relative(f, g.source, ec))))
                return false;
        }
    }
    {
        std::ofstream o(to / "default.xexp", std::ios::binary | std::ios::trunc);
        o.write((const char*)xexp.data(), (std::streamsize)xexp.size());
        if (!o) { err = "Can't write the title update to " + path_u8(to); return false; }
    }
    std::ofstream m(to / "vegaslink-install.txt", std::ios::trunc);
    m << "title 555307D6\nxex_sha1 " << XEX_SHA1 << "\nxexp_sha1 " << XEXP_SHA1 << "\nfiles " << copied << "\n";
    return (bool)m;
}

// An install that finished, of the right versions.
inline bool installed(const fs::path& game) {
    std::ifstream m(game / "vegaslink-install.txt");
    const std::string t((std::istreambuf_iterator<char>(m)), std::istreambuf_iterator<char>());
    std::error_code ec;
    return t.find(XEXP_SHA1) != std::string::npos && fs::exists(game / "default.xex", ec) && fs::exists(game / "default.xexp", ec);
}

}  // namespace setup

// files.cpp - the kernel's file calls on the host's files.
//
// The game names files by 360 device: "game:\..." and "d:\..." (the disc, or
// \Device\Cdrom0), "cache:\..." and the content devices it mounts for saves.
// The disc's are the player's installed game folder (g_game_dir); everything
// the game writes goes under "userdata" next to the executable, one folder
// per device, so the game folder is never written to. Names are matched
// without regard to case, as on the 360.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "ppc_recomp_shared.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

PPC_EXTERN_FUNC(__imp__NtSetEvent);     // (objects.cpp: a read or write's completion event)

namespace fs = std::filesystem;

namespace {
constexpr uint32_t STATUS_PENDING = 0x103;
constexpr uint32_t STATUS_FILE_IS_A_DIRECTORY = 0xC00000BA, STATUS_NOT_A_DIRECTORY = 0xC0000103;
constexpr uint32_t FILE_NON_DIRECTORY_FILE = 0x40;
constexpr uint32_t STATUS_SUCCESS = 0, STATUS_NO_MORE_FILES = 0x80000006, STATUS_INVALID_HANDLE = 0xC0000008,
                   STATUS_INVALID_PARAMETER = 0xC000000D, STATUS_NO_SUCH_FILE = 0xC000000F,
                   STATUS_END_OF_FILE = 0xC0000011, STATUS_ACCESS_DENIED = 0xC0000022,
                   STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034, STATUS_OBJECT_NAME_COLLISION = 0xC0000035,
                   STATUS_OBJECT_PATH_NOT_FOUND = 0xC000003A, STATUS_NOT_IMPLEMENTED = 0xC0000002;
// creation dispositions, and what IO_STATUS_BLOCK.Information says happened
enum { FILE_SUPERSEDE, FILE_OPEN, FILE_CREATE, FILE_OPEN_IF, FILE_OVERWRITE, FILE_OVERWRITE_IF };
enum { FILE_SUPERSEDED, FILE_OPENED, FILE_CREATED, FILE_OVERWRITTEN, FILE_EXISTS, FILE_DOES_NOT_EXIST };
constexpr uint32_t FILE_DIRECTORY_FILE = 1;
constexpr uint32_t ATTR_READONLY = 0x01, ATTR_DIRECTORY = 0x10, ATTR_NORMAL = 0x80;

struct File {
    fs::path path;
    bool dir = false, writable = false;
    bool async = false;              // opened without FILE_SYNCHRONOUS_IO_*: reads and writes report pending
    std::fstream io;
    uint64_t pos = 0;
    std::vector<fs::path> listing;   // NtQueryDirectoryFile: the matches, and how far it got
    size_t next = 0;
    bool listed = false;
};
std::mutex g_files_lock;
std::map<uint32_t, File*> g_files;
uint32_t g_next = 0xF0000004;

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// a path under Root, each component matched without case (a component
// that doesn't exist is kept as written: a file about to be created)
fs::path resolve_under(const fs::path& root, const std::string& rest) {
    fs::path p = root;
    size_t i = 0;
    while (i < rest.size()) {
        size_t j = rest.find_first_of("\\/", i);
        if (j == std::string::npos) j = rest.size();
        std::string part = rest.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") { p = p.parent_path(); continue; }
        fs::path exact = p / part;
        std::error_code ec;
        if (!fs::exists(exact, ec) && fs::is_directory(p, ec)) {
            const std::string want = lower(part);
            for (const auto& e : fs::directory_iterator(p, ec))
                if (lower(e.path().filename().string()) == want) { exact = e.path(); break; }
        }
        p = exact;
    }
    return p;
}

std::map<std::string, fs::path> g_mounts;   // devices the game mounts (its saves: xam_content.cpp)

fs::path user_dir(const std::string& device) {
    fs::path d = host_data_dir() / "userdata" / device;
    std::error_code ec;
    fs::create_directories(d, ec);
    return d;
}

// a 360 path to the host's; Writable: whether the game may write there
fs::path resolve(std::string name, bool& writable) {
    writable = false;
    for (const char* dev : {"\\Device\\Cdrom0\\", "\\Device\\Harddisk0\\Partition1\\", "\\??\\"}) {
        if (lower(name).rfind(lower(dev), 0) == 0) {
            name = (std::string(dev) == "\\Device\\Cdrom0\\" ? "game:\\" : "") + name.substr(strlen(dev));
            break;
        }
    }
    const size_t colon = name.find(':');
    std::string device = colon == std::string::npos ? "game" : lower(name.substr(0, colon));
    std::string rest = colon == std::string::npos ? name : name.substr(colon + 1);
    if (device == "game" || device == "d" || device == "dvd" || device == "cdrom0")
        return resolve_under(g_game_dir, rest);
    writable = true;
    {
        std::lock_guard<std::mutex> lk(g_files_lock);
        auto m = g_mounts.find(device);
        if (m != g_mounts.end()) return resolve_under(m->second, rest);
    }
    if (device == "update" || device == "media") {          // (the title update's files: in the game folder)
        writable = false;
        return resolve_under(g_game_dir, rest);
    }
    return resolve_under(user_dir(device), rest);
}

// OBJECT_ATTRIBUTES (RootDirectory, *ObjectName as an ANSI_STRING, Attributes)
std::string object_name(uint32_t attrs) {
    const uint32_t s = g_r32(attrs + 4);
    if (!s) return "";
    const uint16_t len = g_r16(s);
    const uint32_t buf = g_r32(s + 4);
    std::string name((const char*)g_base + buf, len);
    const uint32_t root = g_r32(attrs);
    if (root) {
        std::lock_guard<std::mutex> lk(g_files_lock);
        auto it = g_files.find(root);
        if (it != g_files.end()) return it->second->path.string() + "\\" + name;   // (relative to an open directory)
    }
    return name;
}

void io_status(uint32_t iosb, uint32_t status, uint32_t info) {
    if (!iosb) return;
    g_w32(iosb, status);
    g_w32(iosb + 4, info);
}

uint64_t filetime(const fs::path& p) {
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    using namespace std::chrono;
    const auto sys = system_clock::now() + duration_cast<system_clock::duration>(t - fs::file_time_type::clock::now());
    return (uint64_t)duration_cast<nanoseconds>(sys.time_since_epoch()).count() / 100 + 116444736000000000ull;
}

uint64_t host_file_size(const fs::path& p) {
    std::error_code ec;
    if (fs::is_directory(p, ec)) return 0;
    const uint64_t n = fs::file_size(p, ec);
    return ec ? 0 : n;
}

// FILE_NETWORK_OPEN_INFORMATION: four times, allocation size, end of file, attributes (56 bytes)
void network_open_info(uint32_t out, const fs::path& p, bool readonly) {
    const uint64_t t = filetime(p), n = host_file_size(p);
    std::error_code ec;
    for (int i = 0; i < 4; i++) g_w64(out + i * 8, t);
    g_w64(out + 32, (n + 0xFFF) & ~0xFFFull);
    g_w64(out + 40, n);
    g_w32(out + 48, fs::is_directory(p, ec) ? ATTR_DIRECTORY : (readonly ? ATTR_READONLY : ATTR_NORMAL));
    g_w32(out + 52, 0);
}

File* get(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_files_lock);
    auto it = g_files.find(h);
    return it == g_files.end() ? nullptr : it->second;
}

// NtCreateFile / NtOpenFile
uint32_t open_file(uint32_t phandle, uint32_t access, uint32_t attrs, uint32_t iosb, uint32_t disposition,
                   uint32_t options) {
    const std::string name = object_name(attrs);
    bool writable;
    const fs::path p = resolve(name, writable);
    std::error_code ec;
    const bool exists = fs::exists(p, ec);
    const bool want_dir = (options & FILE_DIRECTORY_FILE) != 0;
    static const bool trace = getenv("VEGAS_TRACE_FILES") != nullptr;
    if (trace || (!exists && (disposition == FILE_OPEN || disposition == FILE_OVERWRITE)))
        log_info("open \"%s\"%s (options %x, disposition %u)", name.c_str(), exists ? "" : ": not found", options, disposition);
    const bool wants_write = (access & 0x40000000u) || (access & 0x10000000u) || (access & 0x2u) ||
                             disposition == FILE_CREATE || disposition == FILE_OVERWRITE ||
                             disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE;
    uint32_t info = FILE_OPENED;
    if (!exists) {
        if (disposition == FILE_OPEN || disposition == FILE_OVERWRITE) {
            const bool parent = fs::is_directory(p.parent_path(), ec);
            io_status(iosb, parent ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND, FILE_DOES_NOT_EXIST);
            return parent ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (!writable) {
            log_info("open \"%s\": can't create it there - that device is read-only (the disc)", name.c_str());
            io_status(iosb, STATUS_ACCESS_DENIED, 0);
            return STATUS_ACCESS_DENIED;
        }
        if (want_dir) fs::create_directories(p, ec);
        else { fs::create_directories(p.parent_path(), ec); std::ofstream(p, std::ios::binary); }
        static std::atomic<int> told{0};         // (what the game saves, and where: the first few hundred)
        if (told++ < 300) log_info("created \"%s\"%s (%s)", name.c_str(), want_dir ? " (a folder)" : "", p.string().c_str());
        info = FILE_CREATED;
    } else if (disposition == FILE_CREATE) {
        io_status(iosb, STATUS_OBJECT_NAME_COLLISION, FILE_EXISTS);
        return STATUS_OBJECT_NAME_COLLISION;
    } else if (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE) {
        if (!writable) { io_status(iosb, STATUS_ACCESS_DENIED, 0); return STATUS_ACCESS_DENIED; }
        std::ofstream(p, std::ios::binary | std::ios::trunc);
        info = disposition == FILE_SUPERSEDE ? FILE_SUPERSEDED : FILE_OVERWRITTEN;
    }
    if (wants_write && !writable) { io_status(iosb, STATUS_ACCESS_DENIED, 0); return STATUS_ACCESS_DENIED; }
    // A file asked for that is a directory, or the other way round, isn't opened: the game
    // looks for a package in the title update's device ("UPDATE:\Engine", which is the game
    // folder here, where Engine is a directory) and goes on to its own copy when it isn't there.
    {
        const bool is_dir = fs::is_directory(p, ec);
        if (is_dir && (options & FILE_NON_DIRECTORY_FILE)) {
            io_status(iosb, STATUS_FILE_IS_A_DIRECTORY, 0);
            return STATUS_FILE_IS_A_DIRECTORY;
        }
        if (!is_dir && want_dir) {
            io_status(iosb, STATUS_NOT_A_DIRECTORY, 0);
            return STATUS_NOT_A_DIRECTORY;
        }
    }
    auto* f = new File;
    f->path = p;
    f->dir = fs::is_directory(p, ec);
    f->writable = writable && wants_write;
    f->async = !(options & 0x30);                     // (FILE_SYNCHRONOUS_IO_ALERT, _NONALERT)
    if (!f->dir) {
        f->io.open(p, std::ios::binary | std::ios::in | (f->writable ? std::ios::out : std::ios::openmode{}));
        if (!f->io) {
            delete f;
            io_status(iosb, STATUS_ACCESS_DENIED, 0);
            return STATUS_ACCESS_DENIED;
        }
    }
    uint32_t h;
    {
        std::lock_guard<std::mutex> lk(g_files_lock);
        h = g_next;
        g_next += 4;
        g_files[h] = f;
    }
    g_w32(phandle, h);
    io_status(iosb, STATUS_SUCCESS, info);
    return STATUS_SUCCESS;
}

// a 360 wildcard ("*", "?", "*.*") against a name
bool matches(const std::string& pat, const std::string& name) {
    if (pat.empty() || pat == "*" || pat == "*.*") return true;
    size_t p = 0, n = 0, star = std::string::npos, mark = 0;
    while (n < name.size()) {
        if (p < pat.size() && (pat[p] == '?' || tolower((unsigned char)pat[p]) == tolower((unsigned char)name[n]))) { p++; n++; }
        else if (p < pat.size() && pat[p] == '*') { star = p++; mark = n; }
        else if (star != std::string::npos) { p = star + 1; n = ++mark; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') p++;
    return p == pat.size();
}
}  // namespace

void files_mount(const std::string& device, const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::lock_guard<std::mutex> lk(g_files_lock);
    g_mounts[lower(device)] = dir;
}
void files_unmount(const std::string& device) {
    std::lock_guard<std::mutex> lk(g_files_lock);
    g_mounts.erase(lower(device));
}
fs::path files_user_root() { return host_data_dir() / "userdata"; }

bool file_close(uint32_t h) {
    std::lock_guard<std::mutex> lk(g_files_lock);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    delete it->second;
    g_files.erase(it);
    return true;
}

// NtCreateFile(*Handle, DesiredAccess, ObjectAttributes, *IoStatus, *AllocationSize, FileAttributes,
//              ShareAccess, CreateDisposition, CreateOptions (on the stack))
KERNEL_FUNC(NtCreateFile) {
    const uint32_t options = g_r32(ctx.r1.u32 + 0x54);
    ctx.r3.u64 = open_file(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r10.u32, options);
}
// NtOpenFile(*Handle, DesiredAccess, ObjectAttributes, *IoStatus, ShareAccess, OpenOptions)
KERNEL_FUNC(NtOpenFile) {
    ctx.r3.u64 = open_file(ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, FILE_OPEN, ctx.r8.u32);
}

// NtReadFile(Handle, Event, ApcRoutine, ApcContext, *IoStatus, Buffer, Length, *ByteOffset)
KERNEL_FUNC(NtReadFile) {
    File* f = get(ctx.r3.u32);
    if (!f || f->dir) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    const uint32_t iosb = ctx.r7.u32, buf = ctx.r8.u32, len = ctx.r9.u32, poff = ctx.r10.u32;
    if (poff) {
        const int64_t off = (int64_t)g_r64(poff);
        if (off >= 0) f->pos = (uint64_t)off;              // (-2: the current position)
    }
    static const bool trace = getenv("VEGAS_TRACE_FILES") != nullptr;
    if (trace) log_info("read %s: %u bytes at %llu (event %08x, apc %08x)", f->path.filename().string().c_str(), len,
                        (unsigned long long)f->pos, ctx.r4.u32, ctx.r5.u32);
    f->io.clear();
    f->io.seekg((std::streamoff)f->pos);
    f->io.read((char*)g_base + buf, len);
    const uint32_t got = (uint32_t)f->io.gcount();
    f->pos += got;
    const uint32_t st = got == 0 && len > 0 ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    io_status(iosb, st, got);
    if (ctx.r4.u32) {                                      // (the completion event)
        PPCContext e = ctx;
        e.r3.u64 = ctx.r4.u32;
        e.r4.u64 = 0;
        __imp__NtSetEvent(e, base);
    }
    // An asynchronous file's read reports itself pending (done already: the I/O status and the
    // event say how it went), as the 360's does: XAPI's ReadFile then returns FALSE with
    // ERROR_IO_PENDING, which the game's streaming code waits for (anything else is a disc error).
    ctx.r3.u64 = f->async ? STATUS_PENDING : st;
}
// NtWriteFile(Handle, Event, ApcRoutine, ApcContext, *IoStatus, Buffer, Length, *ByteOffset)
KERNEL_FUNC(NtWriteFile) {
    File* f = get(ctx.r3.u32);
    if (!f || f->dir || !f->writable) { ctx.r3.u64 = f ? STATUS_ACCESS_DENIED : STATUS_INVALID_HANDLE; return; }
    const uint32_t iosb = ctx.r7.u32, buf = ctx.r8.u32, len = ctx.r9.u32, poff = ctx.r10.u32;
    if (poff) {
        const int64_t off = (int64_t)g_r64(poff);
        if (off >= 0) f->pos = (uint64_t)off;
    }
    f->io.clear();
    f->io.seekp((std::streamoff)f->pos);
    f->io.write((const char*)g_base + buf, len);
    f->io.flush();
    f->pos += len;
    io_status(iosb, STATUS_SUCCESS, len);
    if (ctx.r4.u32) {
        PPCContext e = ctx;
        e.r3.u64 = ctx.r4.u32;
        e.r4.u64 = 0;
        __imp__NtSetEvent(e, base);
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}
KERNEL_FUNC(NtFlushBuffersFile) {
    if (File* f = get(ctx.r3.u32)) f->io.flush();
    io_status(ctx.r4.u32, STATUS_SUCCESS, 0);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NtQueryInformationFile(Handle, *IoStatus, *Information, Length, Class)
KERNEL_FUNC(NtQueryInformationFile) {
    File* f = get(ctx.r3.u32);
    if (!f) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    const uint32_t out = ctx.r5.u32, cls = ctx.r7.u32;
    const uint64_t n = host_file_size(f->path);
    uint32_t size = 0;
    switch (cls) {
        case 4:                                            // FileBasicInformation
            for (int i = 0; i < 4; i++) g_w64(out + i * 8, filetime(f->path));
            g_w32(out + 32, f->dir ? ATTR_DIRECTORY : ATTR_NORMAL);
            size = 40;
            break;
        case 5:                                            // FileStandardInformation
            g_w64(out, (n + 0xFFF) & ~0xFFFull);
            g_w64(out + 8, n);
            g_w32(out + 16, 1);
            g_base[out + 20] = 0;
            g_base[out + 21] = f->dir;
            size = 24;
            break;
        case 14:                                           // FilePositionInformation
            g_w64(out, f->pos);
            size = 8;
            break;
        case 20:                                           // FileEndOfFileInformation
            g_w64(out, n);
            size = 8;
            break;
        case 34:                                           // FileNetworkOpenInformation
            network_open_info(out, f->path, !f->writable);
            size = 56;
            break;
        default:
            log_info("NtQueryInformationFile: class %u isn't implemented", cls);
            io_status(ctx.r4.u32, STATUS_NOT_IMPLEMENTED, 0);
            ctx.r3.u64 = STATUS_NOT_IMPLEMENTED;
            return;
    }
    io_status(ctx.r4.u32, STATUS_SUCCESS, size);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtSetInformationFile(Handle, *IoStatus, *Information, Length, Class)
KERNEL_FUNC(NtSetInformationFile) {
    File* f = get(ctx.r3.u32);
    if (!f) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    const uint32_t in = ctx.r5.u32, cls = ctx.r7.u32;
    std::error_code ec;
    switch (cls) {
        case 14: f->pos = g_r64(in); break;                // FilePositionInformation
        case 13:                                           // FileDispositionInformation (delete)
            if (g_base[in] && f->writable) { f->io.close(); fs::remove(f->path, ec); }
            break;
        case 19:                                           // FileAllocationInformation
        case 20:                                           // FileEndOfFileInformation
            if (f->writable) { f->io.flush(); fs::resize_file(f->path, g_r64(in), ec); }
            break;
        default:
            log_info("NtSetInformationFile: class %u isn't implemented", cls);
            break;
    }
    io_status(ctx.r4.u32, STATUS_SUCCESS, 0);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtQueryFullAttributesFile(ObjectAttributes, *FILE_NETWORK_OPEN_INFORMATION)
KERNEL_FUNC(NtQueryFullAttributesFile) {
    bool writable;
    const fs::path p = resolve(object_name(ctx.r3.u32), writable);
    std::error_code ec;
    if (!fs::exists(p, ec)) { ctx.r3.u64 = STATUS_OBJECT_NAME_NOT_FOUND; return; }
    network_open_info(ctx.r4.u32, p, !writable);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtQueryVolumeInformationFile(Handle, *IoStatus, *Information, Length, Class)
KERNEL_FUNC(NtQueryVolumeInformationFile) {
    const uint32_t out = ctx.r5.u32, cls = ctx.r7.u32;
    uint32_t size = 0;
    switch (cls) {
        case 1:                                            // FileFsVolumeInformation
            memset(g_base + out, 0, 24);
            size = 24;
            break;
        case 3:                                            // FileFsSizeInformation: 4 GB, 2 GB free, 16 KB clusters
            g_w64(out, 0x40000);
            g_w64(out + 8, 0x20000);
            g_w32(out + 16, 32);
            g_w32(out + 20, 512);
            size = 24;
            break;
        case 5:                                            // FileFsAttributeInformation: "FATX"
            g_w32(out, 0);
            g_w32(out + 4, 255);
            g_w32(out + 8, 4);
            memcpy(g_base + out + 12, "FATX", 4);
            size = 16;
            break;
        default:
            log_info("NtQueryVolumeInformationFile: class %u isn't implemented", cls);
            ctx.r3.u64 = STATUS_NOT_IMPLEMENTED;
            return;
    }
    io_status(ctx.r4.u32, STATUS_SUCCESS, size);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtQueryDirectoryFile(Handle, Event, ApcRoutine, ApcContext, *IoStatus, *Information, Length,
//                      *FileName (ANSI_STRING, on the stack), RestartScan (on the stack)):
// one entry a call, FILE_DIRECTORY_INFORMATION
KERNEL_FUNC(NtQueryDirectoryFile) {
    File* f = get(ctx.r3.u32);
    if (!f || !f->dir) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    const uint32_t iosb = ctx.r7.u32, out = ctx.r8.u32, len = ctx.r9.u32;
    const uint32_t pname = ctx.r10.u32, restart = g_r32(ctx.r1.u32 + 0x54) & 0xFF;
    if (!f->listed || restart) {
        std::string pat = "*";
        if (pname && g_r16(pname)) pat.assign((const char*)g_base + g_r32(pname + 4), g_r16(pname));
        f->listing.clear();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(f->path, ec))
            if (matches(pat, e.path().filename().string())) f->listing.push_back(e.path());
        f->next = 0;
        f->listed = true;
        if (f->listing.empty()) { io_status(iosb, STATUS_NO_SUCH_FILE, 0); ctx.r3.u64 = STATUS_NO_SUCH_FILE; return; }
    }
    if (f->next >= f->listing.size()) { io_status(iosb, STATUS_NO_MORE_FILES, 0); ctx.r3.u64 = STATUS_NO_MORE_FILES; return; }
    const fs::path& p = f->listing[f->next];
    const std::string name = p.filename().string();
    const uint32_t need = 0x40 + (uint32_t)name.size();
    if (len < need) { ctx.r3.u64 = STATUS_INVALID_PARAMETER; return; }
    f->next++;
    memset(g_base + out, 0, 0x40);
    const uint64_t t = filetime(p), n = host_file_size(p);
    std::error_code ec;
    for (int i = 0; i < 4; i++) g_w64(out + 8 + i * 8, t);
    g_w64(out + 40, n);
    g_w64(out + 48, (n + 0xFFF) & ~0xFFFull);
    g_w32(out + 56, fs::is_directory(p, ec) ? ATTR_DIRECTORY : ATTR_NORMAL);
    g_w32(out + 60, (uint32_t)name.size());
    memcpy(g_base + out + 0x40, name.data(), name.size());
    io_status(iosb, STATUS_SUCCESS, need);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// symbolic links between devices: the device names above are fixed
KERNEL_FUNC(ObCreateSymbolicLink) { ctx.r3.u64 = STATUS_SUCCESS; }
KERNEL_FUNC(ObDeleteSymbolicLink) { ctx.r3.u64 = STATUS_SUCCESS; }

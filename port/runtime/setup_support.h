// setup_support.h - plumbing for VegasLink's setup and updater (launcher.cpp): SHA-256, a small JSON
// reader, running programs, HTTPS downloads (WinHTTP on Windows, curl elsewhere) and archive extraction
// (the system's tar: Windows 10 and later ship one that also reads .zip). Included once, by launcher.cpp.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winhttp.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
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

// Everything the setup prints also goes to a log file when one is set
// (g_launcher_log), so a failure can be sent along as a file.
static FILE* g_launcher_log;
static int vl_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int n = vprintf(fmt, ap);
    va_end(ap);
    if (g_launcher_log) {
        va_start(ap, fmt);
        vfprintf(g_launcher_log, fmt, ap);
        va_end(ap);
        fflush(g_launcher_log);
    }
    return n;
}
#define printf vl_printf

// ------------------------------------------------------------------ SHA-256 --
struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buf[64];
    uint64_t len = 0;
    size_t n = 0;
    static uint32_t ror(uint32_t x, int r) { return x >> r | x << (32 - r); }
    void block(const uint8_t* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
            0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
            0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
            0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
            0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
            0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
            0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
            0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const void* data, size_t size) {
        const uint8_t* p = (const uint8_t*)data;
        len += size;
        while (size) {
            const size_t k = std::min(size, 64 - n);
            memcpy(buf + n, p, k);
            n += k; p += k; size -= k;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    std::string hex() {
        const uint64_t bits = len * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (n != 56) update(&zero, 1);
        uint8_t l[8];
        for (int i = 0; i < 8; i++) l[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(l, 8);
        char out[65];
        for (int i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", h[i]);
        return out;
    }
};

static std::string sha256_file(const fs::path& p) {
    // (a file just downloaded can be held for a moment by an antivirus scan: wait for it)
    std::ifstream f;
    for (int i = 0; i < 20; i++) {
        f.open(p, std::ios::binary);
        if (f) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    if (!f) return "";
    Sha256 s;
    std::vector<char> b(1 << 20);
    while (f) {
        f.read(b.data(), (std::streamsize)b.size());
        s.update(b.data(), (size_t)f.gcount());
    }
    return s.hex();
}

static std::string read_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static bool write_text(const fs::path& p, const std::string& s) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
    return (bool)f;
}

static std::string trim(std::string s) {
    while (!s.empty() && strchr(" \t\r\n", s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && strchr(" \t\r\n", s[i])) i++;
    return s.substr(i);
}

// "key value" lines (kit.txt, installed.txt)
static std::string kv_get(const std::string& text, const std::string& key) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        const std::string line = trim(text.substr(pos, e - pos));
        if (line.compare(0, key.size() + 1, key + " ") == 0) return trim(line.substr(key.size() + 1));
        pos = e + 1;
    }
    return "";
}

// ---------------------------------------------------------------------- JSON --
struct Json {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    double num = 0;
    bool b = false;
    std::string str;
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;
    const Json& operator[](const std::string& k) const {
        static const Json none;
        for (auto& kv : obj)
            if (kv.first == k) return kv.second;
        return none;
    }
};

struct JsonParser {
    const std::string& s;
    size_t i = 0;
    bool ok = true;
    explicit JsonParser(const std::string& t) : s(t) {}
    void ws() { while (i < s.size() && strchr(" \t\r\n", s[i])) i++; }
    static void utf8(std::string& o, uint32_t c) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | c >> 6); o += (char)(0x80 | (c & 63)); }
        else if (c < 0x10000) { o += (char)(0xE0 | c >> 12); o += (char)(0x80 | (c >> 6 & 63)); o += (char)(0x80 | (c & 63)); }
        else { o += (char)(0xF0 | c >> 18); o += (char)(0x80 | (c >> 12 & 63)); o += (char)(0x80 | (c >> 6 & 63)); o += (char)(0x80 | (c & 63)); }
    }
    std::string string() {
        std::string o;
        i++;   // "
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c != '\\') { o += c; continue; }
            if (i >= s.size()) break;
            c = s[i++];
            switch (c) {
                case 'n': o += '\n'; break;
                case 't': o += '\t'; break;
                case 'r': o += '\r'; break;
                case 'b': o += '\b'; break;
                case 'f': o += '\f'; break;
                case 'u': {
                    uint32_t cp = (uint32_t)strtoul(s.substr(i, 4).c_str(), nullptr, 16);
                    i += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
                        const uint32_t lo = (uint32_t)strtoul(s.substr(i + 2, 4).c_str(), nullptr, 16);
                        i += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    utf8(o, cp);
                    break;
                }
                default: o += c;
            }
        }
        i++;   // "
        return o;
    }
    Json value(int depth = 0) {
        Json v;
        ws();
        if (i >= s.size() || depth > 64) { ok = false; return v; }
        const char c = s[i];
        if (c == '{') {
            v.type = Json::Obj;
            i++;
            ws();
            if (i < s.size() && s[i] == '}') { i++; return v; }
            while (ok && i < s.size()) {
                ws();
                if (s[i] != '"') { ok = false; break; }
                std::string k = string();
                ws();
                if (i >= s.size() || s[i] != ':') { ok = false; break; }
                i++;
                v.obj.emplace_back(std::move(k), value(depth + 1));
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == '}') { i++; break; }
                ok = false;
            }
        } else if (c == '[') {
            v.type = Json::Arr;
            i++;
            ws();
            if (i < s.size() && s[i] == ']') { i++; return v; }
            while (ok && i < s.size()) {
                v.arr.push_back(value(depth + 1));
                ws();
                if (i < s.size() && s[i] == ',') { i++; continue; }
                if (i < s.size() && s[i] == ']') { i++; break; }
                ok = false;
            }
        } else if (c == '"') {
            v.type = Json::Str;
            v.str = string();
        } else if (s.compare(i, 4, "true") == 0) { v.type = Json::Bool; v.b = true; i += 4; }
        else if (s.compare(i, 5, "false") == 0) { v.type = Json::Bool; i += 5; }
        else if (s.compare(i, 4, "null") == 0) { i += 4; }
        else {
            v.type = Json::Num;
            char* e = nullptr;
            v.num = strtod(s.c_str() + i, &e);
            if (e == s.c_str() + i) ok = false;
            i = (size_t)(e - s.c_str());
        }
        return v;
    }
};

static bool parse_json(const std::string& text, Json& out) {
    JsonParser p(text);
    out = p.value();
    return p.ok;
}

// ----------------------------------------------------------- running programs --
#ifdef _WIN32
static std::wstring widen(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}
static std::string narrow(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
// one argument as the C runtime parses it back (CommandLineToArgvW rules)
static std::wstring quote_arg(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring o = L"\"";
    size_t bs = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { bs++; continue; }
        if (c == L'"') { o.append(bs * 2 + 1, L'\\'); o += c; bs = 0; continue; }
        o.append(bs, L'\\'); bs = 0; o += c;
    }
    o.append(bs * 2, L'\\');
    return o + L"\"";
}
#endif

static void set_env(const char* name, const std::string& value) {
#ifdef _WIN32
    // (both copies of the environment: Windows' for programs started from here, and the C runtime's, which
    // getenv reads - SetEnvironmentVariable alone never reaches getenv in this process)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableW(widen(name).c_str(), widen(value).c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// Runs argv[0] (a path, or a name looked up on PATH) in cwd, its output
// (stdout and stderr) going to log. Returns the exit code, -1 if it couldn't
// start.
static int run_process(const std::vector<std::string>& argv, const fs::path& cwd, const fs::path& log) {
#ifdef _WIN32
    std::wstring cmd;
    for (auto& a : argv) { if (!cmd.empty()) cmd += L' '; cmd += quote_arg(widen(a)); }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.wstring().c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in;
    si.hStdOutput = si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    const BOOL started = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        cwd.empty() ? nullptr : cwd.wstring().c_str(), &si, &pi);
    CloseHandle(out);
    CloseHandle(in);
    if (!started) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
#else
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        const int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
        const int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) { dup2(nul, 0); close(nul); }
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<char*> av;
        for (auto& a : argv) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    if (WIFEXITED(st)) return WEXITSTATUS(st) == 127 ? -1 : WEXITSTATUS(st);
    return 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
#endif
}

// Starts a program without waiting (VegasLink again, after an update).
static bool start_process(const fs::path& exe, const std::vector<std::string>& args, const fs::path& cwd) {
#ifdef _WIN32
    std::wstring cmd = quote_arg(exe.wstring());
    for (auto& a : args) cmd += L" " + quote_arg(widen(a));
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.wstring().c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.wstring().c_str(), &si, &pi))
        return false;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return true;
#else
    const pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        if (chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<char*> av{const_cast<char*>(exe.c_str())};
        for (auto& a : args) av.push_back(const_cast<char*>(a.c_str()));
        av.push_back(nullptr);
        execv(exe.c_str(), av.data());
        _exit(127);
    }
    return true;
#endif
}

static std::string log_tail(const fs::path& log, size_t max = 3000) {
    std::string t = read_text(log);
    return t.size() > max ? "..." + t.substr(t.size() - max) : t;
}

// -------------------------------------------------------------------- HTTPS --
struct Http {
    int status = 0;
    std::string body;    // when not saved to a file
    std::string error;
};

// GET url (following redirects; headers such as "Authorization: ..." are
// sent to the first host only, as browsers do), into `to` if given (with a
// progress line), else into the result's body.
static Http http_get_once(const std::string& url, const std::vector<std::string>& headers, const fs::path& to,
                          const char* label) {
    Http r;
#ifdef _WIN32
    HINTERNET ses = WinHttpOpen(L"VegasLinkLauncher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) ses = WinHttpOpen(L"VegasLinkLauncher", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) { r.error = "WinHttpOpen failed"; return r; }
    std::wstring cur = widen(url), first_host;
    for (int hop = 0; hop < 8; hop++) {
        URL_COMPONENTSW uc{};
        uc.dwStructSize = sizeof uc;
        wchar_t host[256] = L"", path[4096] = L"";
        uc.lpszHostName = host; uc.dwHostNameLength = 256;
        uc.lpszUrlPath = path; uc.dwUrlPathLength = 4096;
        wchar_t extra[4096] = L"";
        uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 4096;
        if (!WinHttpCrackUrl(cur.c_str(), 0, 0, &uc)) { r.error = "bad URL"; break; }
        if (hop == 0) first_host = host;
        HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
        HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", (std::wstring(path) + extra).c_str(), nullptr, WINHTTP_NO_REFERER,
                                                 WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                 uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                            : nullptr;
        if (!req) { r.error = "can't connect to " + narrow(host); if (con) WinHttpCloseHandle(con); break; }
        DWORD opt = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE, &opt, sizeof opt);
        std::wstring hs = L"User-Agent: VegasLinkLauncher\r\n";
        for (auto& h : headers)
            if (first_host == host || h.compare(0, 14, "Authorization:") != 0) hs += widen(h) + L"\r\n";
        WinHttpAddRequestHeaders(req, hs.c_str(), (DWORD)-1, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(req, nullptr)) {
            r.error = "no response from " + narrow(host) + " (error " + std::to_string(GetLastError()) + ")";
            WinHttpCloseHandle(req); WinHttpCloseHandle(con);
            break;
        }
        DWORD status = 0, sz = sizeof status;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        r.status = (int)status;
        if (status >= 300 && status < 400 && status != 304) {
            wchar_t loc[8192]; DWORD ls = sizeof loc;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_LOCATION, nullptr, loc, &ls, nullptr)) {
                cur = loc;
                WinHttpCloseHandle(req); WinHttpCloseHandle(con);
                continue;
            }
        }
        uint64_t total = 0, got = 0;
        {
            wchar_t cl[64]; DWORD cs = sizeof cl;
            if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, cl, &cs, nullptr)) total = _wcstoui64(cl, nullptr, 10);
        }
        std::ofstream f;
        const bool to_file = !to.empty() && status == 200;
        if (to_file) {
            f.open(to, std::ios::binary | std::ios::trunc);
            if (!f) { r.error = "can't write " + path_u8(to); WinHttpCloseHandle(req); WinHttpCloseHandle(con); break; }
        }
        std::vector<char> b(1 << 16);
        int last = -1;
        for (;;) {
            DWORD n = 0;
            if (!WinHttpReadData(req, b.data(), (DWORD)b.size(), &n)) { r.error = "download interrupted"; break; }
            if (!n) break;
            got += n;
            if (to_file) f.write(b.data(), n); else r.body.append(b.data(), n);
            if (to_file && label && total) {
                const int pct = (int)(got * 100 / total);
                if (pct != last) { printf("\r  %s: %3d%% of %.1f MB", label, pct, total / 1048576.0); fflush(stdout); last = pct; }
            }
        }
        if (to_file && label) printf("\n");
        if (r.error.empty() && total && got != total)   // (the connection ended early)
            r.error = "download incomplete (" + std::to_string(got) + " of " + std::to_string(total) + " bytes)";
        WinHttpCloseHandle(req); WinHttpCloseHandle(con);
        break;
    }
    WinHttpCloseHandle(ses);
#else
    // curl: drops Authorization on a redirect to another host by itself
    static std::atomic<int> seq{0};
    const fs::path tmp = fs::temp_directory_path() / ("vegaslink-http-" + std::to_string(getpid()) + "-" + std::to_string(seq++));
    const fs::path body = to.empty() ? fs::path(tmp.string() + ".body") : to;
    std::vector<std::string> argv{"curl", "-sSL", "-o", body.string(), "-w", "%{http_code}"};
    for (auto& h : headers) { argv.push_back("-H"); argv.push_back(h); }
    argv.push_back("-H"); argv.push_back("User-Agent: VegasLinkLauncher");
    if (to.empty() || !label) argv.push_back("--no-progress-meter");
    argv.push_back(url);
    if (label) printf("  %s...\n", label);
    const int rc = run_process(argv, {}, tmp);
    const std::string out = read_text(tmp);
    fs::remove(tmp);
    r.status = atoi(out.substr(out.size() >= 3 ? out.size() - 3 : 0).c_str());
    if (rc != 0) r.error = rc < 0 ? "curl isn't installed" : "curl: " + trim(out);
    if (to.empty()) { r.body = read_text(body); fs::remove(body); }
    else if (r.status != 200) fs::remove(to);
#endif
    if (r.error.empty() && r.status != 200) r.error = "HTTP " + std::to_string(r.status);
    return r;
}

// http_get_once, tried again (up to three times in all) when the connection
// fails or ends early; a definite answer from the server (404, 401...) isn't
// retried.
static Http http_get(const std::string& url, const std::vector<std::string>& headers, const fs::path& to = {},
                     const char* label = nullptr) {
    Http r;
    for (int attempt = 1; attempt <= 3; attempt++) {
        r = http_get_once(url, headers, to, label);
        if (r.error.empty() || (r.status >= 400 && r.status < 500)) break;
        if (attempt < 3) {
            printf("  (%s; trying again)\n", r.error.c_str());
            std::this_thread::sleep_for(std::chrono::seconds(2 * attempt));
        }
    }
    return r;
}

// --------------------------------------------------------------- archives --
static bool extract_archive(const fs::path& archive, const fs::path& dir, const fs::path& log) {
    std::error_code ec;
    fs::create_directories(dir, ec);
#ifdef _WIN32
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    const std::string tar = path_u8(fs::path(sys) / L"tar.exe");
#else
    const std::string tar = "tar";
#endif
    return run_process({tar, "-xf", path_u8(archive), "-C", path_u8(dir)}, {}, log) == 0;
}

static unsigned cpu_count() {
    const unsigned n = std::thread::hardware_concurrency();
    return n ? n : 2;
}

static uint64_t ram_bytes() {
#ifdef _WIN32
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
    return pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size : 0;
#endif
}

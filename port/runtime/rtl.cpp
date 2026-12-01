// rtl.cpp - the kernel's runtime library and the small calls around it:
// strings, time fields, memory fills, spin locks and IRQLs, singly linked
// lists, the C library's formatting (the game imports sprintf and friends
// from the kernel), configuration settings, debugging.
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <algorithm>
#include <thread>

#include "ppc_recomp_shared.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace {
constexpr uint32_t STATUS_SUCCESS = 0, STATUS_BUFFER_TOO_SMALL = 0xC0000023, STATUS_INVALID_PARAMETER = 0xC000000D,
                   STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034, STATUS_NOT_FOUND = 0xC0000225;

// ------------------------------------------------------------ formatting --
// The arguments of a guest printf: each in an 8-byte slot (the 360's va_list
// points at the parameter save area), the first ones in registers for the
// variadic calls themselves.
struct Args {
    PPCContext* ctx = nullptr;     // registers first (sprintf), from register Next on
    int next = 0;
    uint32_t list = 0;             // then (or only: a va_list) memory slots
    uint64_t word() {
        if (ctx && next < 8) {
            PPCRegister* r[8] = {&ctx->r3, &ctx->r4, &ctx->r5, &ctx->r6, &ctx->r7, &ctx->r8, &ctx->r9, &ctx->r10};
            return r[next++]->u64;
        }
        const uint64_t v = g_r64(list);
        list += 8;
        return v;
    }
    double real() {
        // (a double in a variadic call travels in the integer registers or slots)
        const uint64_t v = word();
        double d;
        memcpy(&d, &v, 8);
        return d;
    }
};

std::string guest_str(uint32_t p) { return p ? std::string((const char*)g_base + p) : "(null)"; }
std::u16string guest_wstr(uint32_t p) {
    std::u16string s;
    if (!p) return u"(null)";
    for (uint16_t c; (c = g_r16(p)); p += 2) s.push_back((char16_t)c);
    return s;
}
std::string narrow(const std::u16string& w) {
    std::string s;
    for (char16_t c : w) s.push_back(c < 0x80 ? (char)c : '?');
    return s;
}

// one printf conversion at a time through the host's snprintf, the argument
// read from the guest by its type. Wide: the format and %s are UTF-16 (vswprintf).
std::string format(const std::string& fmt, Args& args, bool wide) {
    std::string out;
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%') { out.push_back(fmt[i]); continue; }
        size_t j = i + 1;
        std::string spec = "%";
        while (j < fmt.size() && strchr("-+ #0", fmt[j])) spec.push_back(fmt[j++]);
        auto number = [&] {
            if (j < fmt.size() && fmt[j] == '*') { spec += std::to_string((int32_t)args.word()); j++; return; }
            while (j < fmt.size() && isdigit((unsigned char)fmt[j])) spec.push_back(fmt[j++]);
        };
        number();
        if (j < fmt.size() && fmt[j] == '.') { spec.push_back(fmt[j++]); number(); }
        int size = 0;                                           // 0 int, 1 long, 2 long long / I64, -1 short
        bool wide_arg = wide;
        while (j < fmt.size()) {
            if (fmt[j] == 'l') { size = size == 1 ? 2 : 1; wide_arg = true; j++; }
            else if (fmt[j] == 'h') { size = -1; wide_arg = false; j++; }
            else if (fmt.compare(j, 3, "I64") == 0) { size = 2; j += 3; }
            else if (fmt[j] == 'I' || fmt[j] == 'z' || fmt[j] == 't' || fmt[j] == 'j') { j++; }
            else if (fmt[j] == 'L' || fmt[j] == 'q') { size = 2; j++; }
            else break;
        }
        if (j >= fmt.size()) break;
        const char conv = fmt[j];
        char buf[512];
        switch (conv) {
            case '%': out.push_back('%'); break;
            case 'd': case 'i': {
                const uint64_t v = args.word();
                if (size == 2) snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)v);
                else snprintf(buf, sizeof buf, (spec + "d").c_str(), size < 0 ? (int)(int16_t)v : (int)(int32_t)v);
                out += buf;
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                const uint64_t v = args.word();
                if (size == 2) snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (unsigned long long)v);
                else snprintf(buf, sizeof buf, (spec + conv).c_str(), size < 0 ? (unsigned)(uint16_t)v : (unsigned)(uint32_t)v);
                out += buf;
                break;
            }
            case 'p':
                snprintf(buf, sizeof buf, "%08X", (uint32_t)args.word());
                out += buf;
                break;
            case 'c': case 'C': {
                const uint32_t v = (uint32_t)args.word();
                out.push_back((char)((conv == 'C' ? !wide : wide_arg) ? (v < 0x80 ? v : '?') : v));
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
                snprintf(buf, sizeof buf, (spec + conv).c_str(), args.real());
                out += buf;
                break;
            case 's': case 'S': {
                const uint32_t p = (uint32_t)args.word();
                const bool w = conv == 'S' ? !wide : wide_arg;
                const std::string s = w ? narrow(guest_wstr(p)) : guest_str(p);
                std::string sp = spec + "s";
                std::string tmp(s.size() + 512, '\0');
                const int n = snprintf(tmp.data(), tmp.size(), sp.c_str(), s.c_str());
                out.append(tmp.data(), n > 0 ? std::min<size_t>((size_t)n, tmp.size() - 1) : 0);
                break;
            }
            case 'n': args.word(); break;
            default: out += spec; out.push_back(conv); break;
        }
        i = j;
    }
    return out;
}

// the result into a guest buffer: Count limits it (as _vsnprintf: no
// terminator when it fills the buffer, -1); none for sprintf
int32_t put(uint32_t dest, const std::string& s, int64_t count) {
    if (count < 0) {
        memcpy(g_base + dest, s.data(), s.size());
        g_base[dest + s.size()] = 0;
        return (int32_t)s.size();
    }
    const size_t n = std::min<size_t>(s.size(), (size_t)count);
    memcpy(g_base + dest, s.data(), n);
    if (s.size() < (size_t)count) { g_base[dest + n] = 0; return (int32_t)n; }
    return -1;
}
int32_t put_wide(uint32_t dest, const std::string& s, int64_t count) {
    const size_t n = count < 0 ? s.size() : std::min<size_t>(s.size(), (size_t)count);
    for (size_t i = 0; i < n; i++) g_w16(dest + i * 2, (uint8_t)s[i]);
    if (count < 0 || s.size() < (size_t)count) { g_w16(dest + n * 2, 0); return (int32_t)n; }
    return -1;
}

// ------------------------------------------------------------ time fields --
// TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (16 bits each)
constexpr int64_t TICKS_PER_DAY = 864000000000ll;
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {     // (days since 1970-01-01)
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
void civil_from_days(int64_t z, int64_t& y, unsigned& m, unsigned& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
}
constexpr int64_t EPOCH_1601_DAYS = -134774;   // 1601-01-01, in days since 1970
}  // namespace

// ----------------------------------------------------------- formatting --
KERNEL_FUNC(sprintf) {                           // sprintf(Buffer, Format, ...)
    Args a{&ctx, 2, ctx.r1.u32 + 0x50};          // (past r10: the caller's parameter area, 8 bytes a slot)
    ctx.r3.u64 = (uint32_t)put(ctx.r3.u32, format(guest_str(ctx.r4.u32), a, false), -1);
}
KERNEL_FUNC(_vsnprintf) {                        // _vsnprintf(Buffer, Count, Format, va_list)
    Args a{nullptr, 8, ctx.r6.u32};
    ctx.r3.u64 = (uint32_t)put(ctx.r3.u32, format(guest_str(ctx.r5.u32), a, false), (int64_t)ctx.r4.u32);
}
KERNEL_FUNC(vswprintf) {                         // vswprintf(Buffer, Format, va_list) (no count, as MSVC's old one)
    Args a{nullptr, 8, ctx.r5.u32};
    ctx.r3.u64 = (uint32_t)put_wide(ctx.r3.u32, format(narrow(guest_wstr(ctx.r4.u32)), a, true), -1);
}

// -------------------------------------------------------------- strings --
// ANSI_STRING / UNICODE_STRING: Length, MaximumLength (16 bits, bytes), Buffer
KERNEL_FUNC(RtlInitAnsiString) {
    const uint32_t s = ctx.r3.u32, src = ctx.r4.u32;
    const uint16_t n = src ? (uint16_t)strlen((const char*)g_base + src) : 0;
    g_w16(s, n);
    g_w16(s + 2, src ? n + 1 : 0);
    g_w32(s + 4, src);
}
KERNEL_FUNC(RtlInitUnicodeString) {
    const uint32_t s = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t n = 0;
    if (src) while (g_r16(src + n)) n += 2;
    g_w16(s, n);
    g_w16(s + 2, src ? n + 2 : 0);
    g_w32(s + 4, src);
}
KERNEL_FUNC(RtlFreeAnsiString) {
    const uint32_t s = ctx.r3.u32;
    if (g_r32(s + 4)) guest_free(g_r32(s + 4));
    g_w16(s, 0);
    g_w16(s + 2, 0);
    g_w32(s + 4, 0);
}
// RtlUnicodeStringToAnsiString(*Dest, *Source, AllocateDest)
KERNEL_FUNC(RtlUnicodeStringToAnsiString) {
    const uint32_t d = ctx.r3.u32, s = ctx.r4.u32;
    const uint16_t n = g_r16(s) / 2;
    const uint32_t src = g_r32(s + 4);
    uint32_t buf = g_r32(d + 4);
    if (ctx.r5.u8) {
        buf = guest_alloc(n + 1);
        g_w32(d + 4, buf);
        g_w16(d + 2, n + 1);
    } else if (g_r16(d + 2) < n + 1) {
        ctx.r3.u64 = STATUS_BUFFER_TOO_SMALL;
        return;
    }
    for (uint16_t i = 0; i < n; i++) {
        const uint16_t c = g_r16(src + i * 2);
        g_base[buf + i] = c < 0x100 ? (uint8_t)c : '?';
    }
    g_base[buf + n] = 0;
    g_w16(d, n);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// RtlMultiByteToUnicodeN(Dest, DestBytes, *ResultBytes, Source, SourceBytes)
KERNEL_FUNC(RtlMultiByteToUnicodeN) {
    const uint32_t n = std::min(ctx.r4.u32 / 2, ctx.r7.u32);
    for (uint32_t i = 0; i < n; i++) g_w16(ctx.r3.u32 + i * 2, g_base[ctx.r6.u32 + i]);
    if (ctx.r5.u32) g_w32(ctx.r5.u32, n * 2);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// RtlUnicodeToMultiByteN(Dest, DestBytes, *ResultBytes, Source, SourceBytes)
KERNEL_FUNC(RtlUnicodeToMultiByteN) {
    const uint32_t n = std::min(ctx.r4.u32, ctx.r7.u32 / 2);
    for (uint32_t i = 0; i < n; i++) {
        const uint16_t c = g_r16(ctx.r6.u32 + i * 2);
        g_base[ctx.r3.u32 + i] = c < 0x100 ? (uint8_t)c : '?';
    }
    if (ctx.r5.u32) g_w32(ctx.r5.u32, n);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// --------------------------------------------------------------- memory --
// RtlCompareMemoryUlong(Source, Length, Pattern): how many bytes match
KERNEL_FUNC(RtlCompareMemoryUlong) {
    uint32_t n = 0;
    for (; n + 4 <= ctx.r4.u32 && g_r32(ctx.r3.u32 + n) == ctx.r5.u32; n += 4) {}
    ctx.r3.u64 = n;
}
KERNEL_FUNC(RtlFillMemoryUlong) {                // RtlFillMemoryUlong(Dest, Length, Pattern)
    for (uint32_t n = 0; n + 4 <= ctx.r4.u32; n += 4) g_w32(ctx.r3.u32 + n, ctx.r5.u32);
}

// ----------------------------------------------------------------- time --
// RtlTimeToTimeFields(*Time, *TimeFields)
KERNEL_FUNC(RtlTimeToTimeFields) {
    const int64_t t = (int64_t)g_r64(ctx.r3.u32);
    const uint32_t f = ctx.r4.u32;
    const int64_t days = t / TICKS_PER_DAY, rem = t % TICKS_PER_DAY;
    int64_t y;
    unsigned m, d;
    civil_from_days(days + EPOCH_1601_DAYS, y, m, d);
    g_w16(f + 0, (uint16_t)y);
    g_w16(f + 2, (uint16_t)m);
    g_w16(f + 4, (uint16_t)d);
    g_w16(f + 6, (uint16_t)(rem / 36000000000ll));
    g_w16(f + 8, (uint16_t)(rem / 600000000ll % 60));
    g_w16(f + 10, (uint16_t)(rem / 10000000ll % 60));
    g_w16(f + 12, (uint16_t)(rem / 10000ll % 1000));
    g_w16(f + 14, (uint16_t)((days + 1) % 7));         // (1601-01-01 was a Monday)
}
// RtlTimeFieldsToTime(*TimeFields, *Time): FALSE for an invalid date
KERNEL_FUNC(RtlTimeFieldsToTime) {
    const uint32_t f = ctx.r3.u32;
    const int y = (int16_t)g_r16(f), mo = g_r16(f + 2), d = g_r16(f + 4);
    const int h = g_r16(f + 6), mi = g_r16(f + 8), s = g_r16(f + 10), ms = g_r16(f + 12);
    if (y < 1601 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 59 || ms > 999) {
        ctx.r3.u64 = 0;
        return;
    }
    const int64_t days = days_from_civil(y, (unsigned)mo, (unsigned)d) - EPOCH_1601_DAYS;
    g_w64(ctx.r4.u32, (uint64_t)(days * TICKS_PER_DAY + h * 36000000000ll + mi * 600000000ll + s * 10000000ll +
                                 ms * 10000ll));
    ctx.r3.u64 = 1;
}

// ------------------------------------------------- spin locks, IRQL, lists --
// A spin lock is a guest word: the owner's thread object while held. The
// game also takes them in code the recompiler turned into plain loads and
// stores, so the word itself is the lock, taken atomically.
static void spin_acquire(uint32_t lock, uint32_t pcr) {
    auto* w = (std::atomic<uint32_t>*)(g_base + lock);
    const uint32_t me = __builtin_bswap32(g_r32(pcr + 0x100) | 1);   // (the thread object; never 0)
    uint32_t expected = 0;
    while (!w->compare_exchange_weak(expected, me, std::memory_order_acquire)) {
        expected = 0;
        std::this_thread::yield();
    }
}
static void spin_release(uint32_t lock) {
    ((std::atomic<uint32_t>*)(g_base + lock))->store(0, std::memory_order_release);
}
KERNEL_FUNC(KfAcquireSpinLock) { spin_acquire(ctx.r3.u32, ctx.r13.u32); ctx.r3.u64 = 0; }   // (the old IRQL)
KERNEL_FUNC(KfReleaseSpinLock) { spin_release(ctx.r3.u32); }
KERNEL_FUNC(KeAcquireSpinLockAtRaisedIrql) { spin_acquire(ctx.r3.u32, ctx.r13.u32); }
KERNEL_FUNC(KeReleaseSpinLockFromRaisedIrql) { spin_release(ctx.r3.u32); }
KERNEL_FUNC(KeRaiseIrqlToDpcLevel) { ctx.r3.u64 = 0; }
KERNEL_FUNC(KfLowerIrql) {}
KERNEL_FUNC(KeEnterCriticalRegion) {}
KERNEL_FUNC(KeLeaveCriticalRegion) {}
KERNEL_FUNC(KeLockL2) {}
KERNEL_FUNC(KeUnlockL2) {}
KERNEL_FUNC(KeEnableFpuExceptions) {}

// SLIST_HEADER: Next (the first entry), Depth (16 bits), Sequence (16 bits).
// The game pushes with its own atomic 8-byte compare-and-swap (ldarx/stdcx.),
// so popping and flushing swap the whole header atomically too.
static uint64_t slist_make(uint32_t next, uint16_t depth, uint16_t seq) {
    const uint64_t v = (uint64_t)next << 32 | (uint64_t)depth << 16 | seq;
    return __builtin_bswap64(v);                              // (as the guest's memory holds it)
}
KERNEL_FUNC(InterlockedPopEntrySList) {
    auto* h = (uint64_t*)(g_base + ctx.r3.u32);
    uint64_t old = __atomic_load_n(h, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint64_t v = __builtin_bswap64(old);
        const uint32_t first = (uint32_t)(v >> 32);
        if (!first) { ctx.r3.u64 = 0; return; }
        const uint64_t nv = slist_make(g_r32(first), (uint16_t)((v >> 16) - 1), (uint16_t)(v + 1));
        if (__atomic_compare_exchange_n(h, &old, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            ctx.r3.u64 = first;
            return;
        }
    }
}
KERNEL_FUNC(InterlockedFlushSList) {
    auto* h = (uint64_t*)(g_base + ctx.r3.u32);
    uint64_t old = __atomic_load_n(h, __ATOMIC_ACQUIRE);
    for (;;) {
        const uint64_t v = __builtin_bswap64(old);
        const uint64_t nv = slist_make(0, 0, (uint16_t)v);
        if (__atomic_compare_exchange_n(h, &old, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            ctx.r3.u64 = (uint32_t)(v >> 32);
            return;
        }
    }
}

// -------------------------------------------------------------- settings --
// ExGetXConfigSetting(Category, Setting, *Buffer, BufferSize, *RequiredSize)
KERNEL_FUNC(ExGetXConfigSetting) {
    const uint16_t cat = ctx.r3.u16, set = ctx.r4.u16;
    uint32_t value = 0, size = 4;
    bool known = true;
    if (cat == 2 && set == 2) value = 0x00001000;          // secured: AV region (NTSC-M)
    else if (cat == 3) {                                  // user
        switch (set) {
            case 0x1: case 0x2: case 0x3: case 0x4:      // time zone: bias, names, dates, biases (UTC)
            case 0x5: case 0x6: case 0x7: value = 0; break;
            case 0x9: value = 1; break;                   // language: English
            case 0xA: value = 0x00040000 | 0x7; break;    // video flags: widescreen, 720p
            case 0xC: value = 0x40; break;                // retail flags
            case 0xE: value = 0x67; size = 1; break;      // country: United States
            default: known = false;
        }
    } else known = false;
    if (!known) {
        log_info("ExGetXConfigSetting(%u, %u): not known", cat, set);
        ctx.r3.u64 = STATUS_OBJECT_NAME_NOT_FOUND;
        return;
    }
    if (ctx.r5.u32) {
        if (ctx.r6.u16 < size) { ctx.r3.u64 = STATUS_BUFFER_TOO_SMALL; return; }
        if (size == 4) g_w32(ctx.r5.u32, value);
        else g_base[ctx.r5.u32] = (uint8_t)value;
    }
    if (ctx.r7.u32) g_w16(ctx.r7.u32, (uint16_t)size);
    ctx.r3.u64 = STATUS_SUCCESS;
}
KERNEL_FUNC(ExRegisterTitleTerminateNotification) {}

// -------------------------------------------------------------- modules --
// XexGetModuleHandle(Name, *Handle): the system's modules are part of VegasLink;
// their exports by ordinal (XexGetProcedureAddress) aren't offered
KERNEL_FUNC(XexGetModuleHandle) {
    const std::string name = ctx.r3.u32 ? guest_str(ctx.r3.u32) : "";
    log_info("XexGetModuleHandle(\"%s\")", name.c_str());
    if (ctx.r4.u32) g_w32(ctx.r4.u32, 0);
    ctx.r3.u64 = STATUS_NOT_FOUND;
}
KERNEL_FUNC(XexGetProcedureAddress) {
    log_info("XexGetProcedureAddress(%08x, %u)", ctx.r3.u32, ctx.r4.u32);
    if (ctx.r5.u32) g_w32(ctx.r5.u32, 0);
    ctx.r3.u64 = STATUS_NOT_FOUND;
}

// ------------------------------------------------------------ debugging --
KERNEL_FUNC(DbgPrint) {                          // DbgPrint(Format, ...)
    Args a{&ctx, 1, ctx.r1.u32 + 0x50};
    std::string s = format(guest_str(ctx.r3.u32), a, false);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    log_info("DbgPrint: %s", s.c_str());
    ctx.r3.u64 = 0;
}
KERNEL_FUNC(DbgBreakPoint) { log_info("DbgBreakPoint"); }
KERNEL_FUNC(KeBugCheck) {
    log_info("KeBugCheck(%08x): the game stopped the system", ctx.r3.u32);
    abort();
}
KERNEL_FUNC(KeBugCheckEx) {
    log_info("KeBugCheckEx(%08x, %08x, %08x, %08x, %08x): the game stopped the system", ctx.r3.u32, ctx.r4.u32,
             ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
    abort();
}
KERNEL_FUNC(HalReturnToFirmware) {
    log_info("HalReturnToFirmware(%u): the game asked to leave", ctx.r3.u32);
    fflush(stderr);
    std::_Exit(0);                  // (no destructors: other threads still run)
}

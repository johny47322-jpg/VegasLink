// runtime_test.cpp - checks the runtime's threads, synchronization and files
// on the host, without the game: "guest functions" here are host functions
// put in the function table at made-up code addresses.
//
//   port/runtime/tests/run.sh PPC_DIR SIMDE_DIR
//
// PPC_DIR: any XenonRecomp output directory (its headers only).
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "ppc_recomp_shared.h"
#include "../runtime.h"

uint8_t* g_base;
std::filesystem::path g_game_dir;
uint8_t* GuestBase;
thread_local PPCContext* CurrentGuestContext;
TlsInfo executable_tls() { return {}; }      // (no executable: no TLS template)
uint32_t executable_stack_size() { return 0; }

#define CALL(name, ...) call(__imp__##name, {__VA_ARGS__})
static uint32_t call(void (*f)(PPCContext&, uint8_t*), std::initializer_list<uint64_t> args) {
    PPCContext c = *CurrentGuestContext;
    PPCRegister* regs[8] = {&c.r3, &c.r4, &c.r5, &c.r6, &c.r7, &c.r8, &c.r9, &c.r10};   // (not in order in PPCContext)
    int i = 0;
    for (uint64_t a : args) {
        if (i < 8) regs[i]->u64 = a;
        else g_w32(c.r1.u32 + 0x54 + (i - 8) * 8, (uint32_t)a);     // (past the eighth: the stack)
        i++;
    }
    f(c, g_base);
    return c.r3.u32;
}

static int failures;
#define CHECK(x)                                                              \
    do {                                                                      \
        if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failures++; } \
    } while (0)

static uint32_t scratch(uint32_t size) { return guest_alloc(size); }

// guest "functions"
constexpr uint32_t F_WAITER = 0x82000100, F_COUNTER = 0x82000200, F_ALERTABLE = 0x82000300, F_APC = 0x82000400;
static uint32_t g_event_handle, g_cs, g_counter_addr;
static std::atomic<int> g_waiter_done{0};

static void waiter(PPCContext& ctx, uint8_t*) {          // waits on the event, returns 7
    CurrentGuestContext = &ctx;
    const uint32_t r = CALL(NtWaitForSingleObjectEx, g_event_handle, 1, 0, 0);
    g_waiter_done = r == 0 ? 1 : -1;
    ctx.r3.u64 = 7;
}
static void counter(PPCContext& ctx, uint8_t*) {         // 20000 increments under the critical section
    CurrentGuestContext = &ctx;
    for (int i = 0; i < 20000; i++) {
        CALL(RtlEnterCriticalSection, g_cs);
        const uint32_t v = g_r32(g_counter_addr);
        if ((i & 255) == 0) std::this_thread::yield();
        g_w32(g_counter_addr, v + 1);
        CALL(RtlLeaveCriticalSection, g_cs);
    }
    ctx.r3.u64 = 0;
}

static std::atomic<int> g_apc_ran{0}, g_alert_result{-1};
static uint32_t g_alert_event;
static void alertable(PPCContext& ctx, uint8_t*) {       // waits alertably: the APC ends the wait
    CurrentGuestContext = &ctx;
    g_alert_result = (int)CALL(NtWaitForSingleObjectEx, g_alert_event, 1, 1, 0);
    ctx.r3.u64 = 0;
}
static void apc_routine(PPCContext& ctx, uint8_t*) {     // NormalRoutine(Context, Arg1, Arg2)
    g_apc_ran = (int)(ctx.r3.u32 + ctx.r4.u32 + ctx.r5.u32);
}

static void install(uint32_t addr, PPCFunc* f) { PPC_LOOKUP_FUNC(g_base, addr) = f; }

int main() {
    g_base = (uint8_t*)host_reserve(0x100000000ull + PPC_IMAGE_SIZE * 2 + 0x10000000);
    GuestBase = g_base;
    g_game_dir = std::filesystem::temp_directory_path() / "vegaslink_rt_game";
    std::filesystem::create_directories(g_game_dir / "Content" / "Maps");
    std::ofstream(g_game_dir / "Content" / "Maps" / "Test.TXT") << "hello";
    kernel_init();
    CurrentGuestContext = thread_create_main_context();
    install(F_WAITER, waiter);
    install(F_COUNTER, counter);
    install(F_ALERTABLE, alertable);
    install(F_APC, apc_routine);

    // events: a thread waits on one, the main thread sets it
    const uint32_t ph = scratch(16), tid = scratch(4), prev = scratch(4), timeout = scratch(8);
    CHECK(CALL(NtCreateEvent, ph, 0, 1, 0) == 0);
    g_event_handle = g_r32(ph);
    g_w64(timeout, (uint64_t)-200000);                           // 20 ms, relative
    CHECK(CALL(NtWaitForSingleObjectEx, g_event_handle, 1, 0, timeout) == 0x102);
    CHECK(CALL(ExCreateThread, ph + 4, 0x10000, tid, 0, F_WAITER, 0, 0) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK(g_waiter_done == 0);
    CHECK(CALL(NtSetEvent, g_event_handle, prev) == 0);
    CHECK(CALL(NtWaitForSingleObjectEx, g_r32(ph + 4), 1, 0, 0) == 0);    // (the thread ending)
    CHECK(g_waiter_done == 1);
    // the synchronization event was taken by the waiter
    CHECK(CALL(NtWaitForSingleObjectEx, g_event_handle, 1, 0, timeout) == 0x102);

    // semaphores
    CHECK(CALL(NtCreateSemaphore, ph, 0, 2, 3) == 0);
    const uint32_t sem = g_r32(ph);
    CHECK(CALL(NtWaitForSingleObjectEx, sem, 1, 0, timeout) == 0);
    CHECK(CALL(NtWaitForSingleObjectEx, sem, 1, 0, timeout) == 0);
    CHECK(CALL(NtWaitForSingleObjectEx, sem, 1, 0, timeout) == 0x102);
    CHECK(CALL(NtReleaseSemaphore, sem, 3, prev) == 0);
    CHECK(g_r32(prev) == 0);
    CHECK(CALL(NtReleaseSemaphore, sem, 1, prev) == 0xC0000047);     // (over the limit)

    // wait for any / all
    CHECK(CALL(NtCreateEvent, ph, 0, 0, 0) == 0);                    // a notification event, unset
    const uint32_t ev2 = g_r32(ph), list = scratch(8);
    g_w32(list, ev2);
    g_w32(list + 4, sem);
    CHECK(CALL(NtWaitForMultipleObjectsEx, 2, list, 1, 1, 0, timeout) == 1);   // any: the semaphore
    CHECK(CALL(NtWaitForMultipleObjectsEx, 2, list, 0, 1, 0, timeout) == 0x102);   // all: the event isn't set
    CHECK(CALL(NtSetEvent, ev2, 0) == 0);
    CHECK(CALL(NtWaitForMultipleObjectsEx, 2, list, 0, 1, 0, timeout) == 0);
    CHECK(CALL(NtWaitForSingleObjectEx, ev2, 1, 0, timeout) == 0);   // (a notification event stays set)

    // mutants: recursive for the owner
    CHECK(CALL(NtCreateMutant, ph, 0, 1) == 0);
    const uint32_t mut = g_r32(ph);
    CHECK(CALL(NtWaitForSingleObjectEx, mut, 1, 0, timeout) == 0);
    CHECK(CALL(NtReleaseMutant, mut, prev) == 0);
    CHECK(CALL(NtReleaseMutant, mut, prev) == 0);
    CHECK(CALL(NtReleaseMutant, mut, prev) == 0xC0000046);

    // a semaphore the game sets up itself
    const uint32_t ks = scratch(20);
    CALL(KeInitializeSemaphore, ks, 1, 4);
    CHECK(CALL(KeWaitForSingleObject, ks, 0, 1, 0, timeout) == 0);
    CHECK(CALL(KeWaitForSingleObject, ks, 0, 1, 0, timeout) == 0x102);
    CHECK(CALL(KeReleaseSemaphore, ks, 1, 2, 0) == 0);
    CHECK(g_r32(ks + 4) == 2);                                     // (the header's count, for code reading it)

    // critical sections: two threads counting
    g_cs = scratch(28);
    g_counter_addr = scratch(4);
    CALL(RtlInitializeCriticalSection, g_cs);
    CHECK(g_r32(g_cs + 16) == 0xFFFFFFFF);
    CHECK(CALL(ExCreateThread, ph, 0, 0, 0, F_COUNTER, 0, 0) == 0);
    CHECK(CALL(ExCreateThread, ph + 4, 0, 0, 0, F_COUNTER, 0, 0) == 0);
    g_w32(list, g_r32(ph));
    g_w32(list + 4, g_r32(ph + 4));
    CHECK(CALL(NtWaitForMultipleObjectsEx, 2, list, 0, 1, 0, 0) == 0);
    CHECK(g_r32(g_counter_addr) == 40000);

    // TLS: per thread
    const uint32_t slot = CALL(KeTlsAlloc);
    CHECK(CALL(KeTlsSetValue, slot, 0x1234) == 1);
    CHECK(CALL(KeTlsGetValue, slot) == 0x1234);

    // timers
    CHECK(CALL(NtCreateTimer, ph, 0, 1) == 0);
    const uint32_t tim = g_r32(ph);
    g_w64(timeout + 0, (uint64_t)-100000);                       // due in 10 ms
    CHECK(CALL(NtSetTimerEx, tim, timeout, 0, 0, 0, 0, 0, 0) == 0);
    const uint32_t forever = 0;
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(CALL(NtWaitForSingleObjectEx, tim, 1, 0, forever) == 0);
    CHECK(std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(9));

    // files: the game folder (any case), and writing under userdata
    auto ansi = [](const char* s) {
        const uint32_t str = scratch(8), buf = scratch((uint32_t)strlen(s) + 1), oa = scratch(12);
        memcpy(g_base + buf, s, strlen(s));
        g_w16(str, (uint16_t)strlen(s));
        g_w16(str + 2, (uint16_t)strlen(s) + 1);
        g_w32(str + 4, buf);
        g_w32(oa, 0);
        g_w32(oa + 4, str);
        g_w32(oa + 8, 0);
        return oa;
    };
    const uint32_t iosb = scratch(8), buf = scratch(64), info = scratch(64);
    CHECK(CALL(NtOpenFile, ph, 0x80000000u, ansi("game:\\content\\maps\\test.txt"), iosb, 1, 0) == 0);
    const uint32_t fh = g_r32(ph);
    CHECK(CALL(NtReadFile, fh, 0, 0, 0, iosb, buf, 64, 0) == 0);
    CHECK(g_r32(iosb + 4) == 5 && memcmp(g_base + buf, "hello", 5) == 0);
    CHECK(CALL(NtReadFile, fh, 0, 0, 0, iosb, buf, 64, 0) == 0xC0000011);   // (the end)
    CHECK(CALL(NtQueryInformationFile, fh, iosb, info, 64, 34) == 0);
    CHECK(g_r64(info + 40) == 5);
    CHECK(CALL(NtClose, fh) == 0);
    CHECK(CALL(NtOpenFile, ph, 0x40000000u, ansi("game:\\content\\maps\\test.txt"), iosb, 1, 0) != 0);  // (read-only)
    CHECK(CALL(NtCreateFile, ph, 0xC0000000u, ansi("cache:\\sub\\save.bin"), iosb, 0, 0x80, 0, 5, 0) == 0);
    const uint32_t wh = g_r32(ph);
    memcpy(g_base + buf, "written", 7);
    CHECK(CALL(NtWriteFile, wh, 0, 0, 0, iosb, buf, 7, 0) == 0);
    CHECK(CALL(NtClose, wh) == 0);
    CHECK(CALL(NtQueryFullAttributesFile, ansi("cache:\\SUB\\SAVE.BIN"), info) == 0);
    CHECK(g_r64(info + 40) == 7);
    CHECK(CALL(NtQueryFullAttributesFile, ansi("game:\\nope.txt"), info) == 0xC0000034);
    // directory listing
    CHECK(CALL(NtCreateFile, ph, 0x80000000u, ansi("game:\\Content\\Maps"), iosb, 0, 0, 0, 1, 1) == 0);
    const uint32_t dh = g_r32(ph), dir = scratch(0x200), pat = scratch(8);
    g_w16(pat, 0);
    g_w32(pat + 4, 0);
    CHECK(CALL(NtQueryDirectoryFile, dh, 0, 0, 0, iosb, dir, 0x200, 0, 0) == 0);
    CHECK(g_r32(dir + 60) == 8 && memcmp(g_base + dir + 0x40, "Test.TXT", 8) == 0);
    CHECK(CALL(NtQueryDirectoryFile, dh, 0, 0, 0, iosb, dir, 0x200, 0, 0) == 0x80000006);

    // APCs: queued to a thread in an alertable wait, run there, the wait ends
    CHECK(CALL(NtCreateEvent, ph, 0, 1, 0) == 0);
    g_alert_event = g_r32(ph);
    CHECK(CALL(ExCreateThread, ph, 0, 0, 0, F_ALERTABLE, 0, 0) == 0);
    const uint32_t th = g_r32(ph), kt = scratch(4), apc = scratch(0x28);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(CALL(ObReferenceObjectByHandle, th, 0, kt) == 0);
    CALL(KeInitializeApc, apc, g_r32(kt), 0, 0, F_APC, 1, 100);
    CHECK(CALL(KeInsertQueueApc, apc, 20, 3, 0) == 1);
    CHECK(CALL(NtWaitForSingleObjectEx, th, 1, 0, 0) == 0);
    CHECK(g_apc_ran == 123);
    CHECK(g_alert_result == 0xC0);

    // the C library's formatting: sprintf (variadic: registers, then the stack)
    const uint32_t out = scratch(256), fmt = scratch(64), str = scratch(16);
    strcpy((char*)g_base + fmt, "%s=%d %05.2f %x %lld|%-4s|%c");
    strcpy((char*)g_base + str, "hp");
    double dv = 3.14159;
    uint64_t dbits;
    memcpy(&dbits, &dv, 8);
    // r5..r10: s, d, f, x, lld, s; the stack: c
    CurrentGuestContext->r1.u64 -= 0x100;
    g_w64(CurrentGuestContext->r1.u32 + 0x50, 'Z');
    CHECK(CALL(sprintf, out, fmt, str, (uint64_t)-42, dbits, 0xBEEF, (uint64_t)-5, str) == strlen("hp=-42 03.14 beef -5|hp  |Z"));
    CurrentGuestContext->r1.u64 += 0x100;
    CHECK(strcmp((const char*)g_base + out, "hp=-42 03.14 beef -5|hp  |Z") == 0);
    // _vsnprintf: a va_list of 8-byte slots; the count cuts it short
    const uint32_t va = scratch(32);
    g_w64(va, 7);
    g_w64(va + 8, str);
    strcpy((char*)g_base + fmt, "n%u:%s");
    CHECK(CALL(_vsnprintf, out, 64, fmt, va) == 5);
    CHECK(strcmp((const char*)g_base + out, "n7:hp") == 0);
    CHECK((int32_t)CALL(_vsnprintf, out, 3, fmt, va) == -1);

    // time fields: 2026-11-24 13:45:30.250, a Tuesday
    const uint32_t tf = scratch(16), tm = scratch(8);
    const uint16_t fields[8] = {2026, 11, 24, 13, 45, 30, 250, 0};
    for (int i = 0; i < 7; i++) g_w16(tf + i * 2, fields[i]);
    CHECK(CALL(RtlTimeFieldsToTime, tf, tm) == 1);
    CHECK(g_r64(tm) == 134400015302500000ull);
    memset(g_base + tf, 0, 16);
    CALL(RtlTimeToTimeFields, tm, tf);
    for (int i = 0; i < 7; i++) CHECK(g_r16(tf + i * 2) == fields[i]);
    CHECK(g_r16(tf + 14) == 2);

    // strings
    const uint32_t as = scratch(8);
    CALL(RtlInitAnsiString, as, str);
    CHECK(g_r16(as) == 2 && g_r16(as + 2) == 3 && g_r32(as + 4) == str);
    // saves: a content package mounted as a device, written through the file calls
    {
        const uint32_t cd = scratch(0x134), root = scratch(16), disp = scratch(4);
        g_w32(cd, 1);
        g_w32(cd + 4, 1);                                        // (saved game)
        strcpy((char*)g_base + cd + 0x108, "Profile01");
        strcpy((char*)g_base + root, "save");
        CurrentGuestContext->r1.u64 -= 0x100;
        g_w32(CurrentGuestContext->r1.u32 + 0x54, 0);            // (no overlapped)
        CHECK(CALL(XamContentCreateEx, 0, root, cd, 4, disp, 0, 0, 0) == 0);
        CurrentGuestContext->r1.u64 += 0x100;
        CHECK(CALL(NtCreateFile, ph, 0xC0000000u, ansi("save:\\slot.dat"), iosb, 0, 0x80, 0, 5, 0) == 0);
        memcpy(g_base + buf, "SAVE", 4);
        CHECK(CALL(NtWriteFile, g_r32(ph), 0, 0, 0, iosb, buf, 4, 0) == 0);
        CHECK(CALL(NtClose, g_r32(ph)) == 0);
        CHECK(CALL(XamContentClose, root, 0) == 0);
        CHECK(std::filesystem::exists(files_user_root() / "content" / "0" / "1" / "Profile01" / "slot.dat"));
        const uint32_t size = scratch(4), eh = scratch(4), items = scratch(0x134 * 4), n = scratch(4);
        CHECK(CALL(XamContentCreateEnumerator, 0, 1, 1, 0, 4, size, eh) == 0);
        CHECK(CALL(XamEnumerate, g_r32(eh), 0, items, 0x134 * 4, n, 0) == 0);
        CHECK(g_r32(n) == 1 && strcmp((const char*)g_base + items + 0x108, "Profile01") == 0);
        std::filesystem::remove_all(files_user_root());
    }

    // the GPU's command processor: a fence through a scratch register and a memory write
    {
        const uint32_t rb = guest_alloc(0x1000, 0x1000, true), fence = guest_alloc(0x100, 0x100, true);
        CALL(VdInitializeRingBuffer, rb & 0x1FFFFFFF, 12);
        uint32_t w = 0;
        auto put = [&](uint32_t v) { g_w32(rb + w * 4, v); w++; };
        put(0x00000000u | (1u << 16) | 0x01DC);          // type 0: SCRATCH_UMSK, SCRATCH_ADDR
        put(0x1);
        put(fence & 0x1FFFFFFF);
        put(0x00000000u | 0x0578);                       // SCRATCH_REG0 = 0x1234 (written back)
        put(0x1234);
        put(0xC0000000u | (1u << 16) | (0x3D << 8));     // MEM_WRITE: address (8 in 32), value
        put(((fence + 0x10) & 0x1FFFFFFF) | 2);
        put(0xCAFE);
        g_w32(0x7FC80000 + 0x01C5 * 4, w);               // the write pointer
        for (int i = 0; i < 200 && g_r32(fence + 0x10) != 0xCAFE; i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(g_r32(fence) == 0x1234);
        CHECK(g_r32(fence + 0x10) == 0xCAFE);
    }

    printf("%s (%d failed)\n", failures ? "FAILED" : "all passed", failures);
    std::filesystem::remove_all(g_game_dir);
    return failures != 0;
}

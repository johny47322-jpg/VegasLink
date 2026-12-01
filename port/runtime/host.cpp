// host.cpp - the operating-system side of the VegasLink runtime: the guest
// address space, the exe's folder, logging and crash reports.
#include <atomic>
#include "fuzz.h"
#include <csignal>
#include <exception>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <chrono>
#include <mutex>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "ppc_recomp_shared.h"
#include "runtime.h"

static std::mutex log_mutex;
static FILE* log_file;

void log_info(const char* fmt, ...) {
    std::lock_guard<std::mutex> lk(log_mutex);
    va_list ap;
    char buf[1024];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[vegaslink] %s\n", buf);
    if (!log_file) {
        // (the last runs' logs kept: vegaslink.log is this run, vegaslink.1.log the one before ... .4)
        const auto dir = host_data_dir();
        std::error_code ec;
        for (int i = 4; i >= 1; i--) {
            const auto from = i == 1 ? dir / "vegaslink.log" : dir / ("vegaslink." + std::to_string(i - 1) + ".log");
            std::filesystem::rename(from, dir / ("vegaslink." + std::to_string(i) + ".log"), ec);
        }
        log_file = fopen((dir / "vegaslink.log").string().c_str(), "w");
    }
    if (log_file) { fprintf(log_file, "%s\n", buf); fflush(log_file); }
}

static thread_local const char* last_import = "";
// (where this thread keeps the name of the last system call it made: for the stall report)
const char* const* last_import_slot() { return &last_import; }

void log_import(const char* name, PPCContext& ctx) {
    static std::map<std::string, int> counts;
    last_import = name;
    int n;
    {
        std::lock_guard<std::mutex> lk(log_mutex);
        n = ++counts[name];
    }
    if (n <= 3 || (n & (n - 1)) == 0)        // the first few calls, then every power of two
        log_info("import %s(%08x, %08x, %08x, %08x) #%d -> 0 (not implemented)", name, ctx.r3.u32, ctx.r4.u32,
                 ctx.r5.u32, ctx.r6.u32, n);
}

void missing_function(PPCContext& ctx, uint8_t*) {
    log_info("call to %08x, where no recompiled function starts (lr %08llx; r3 %08x r11 %08x r30 %08x r31 %08x); "
             "stopping", ctx.ctr.u32, (unsigned long long)ctx.lr, ctx.r3.u32, ctx.r11.u32, ctx.r30.u32, ctx.r31.u32);
    fflush(stderr);
    std::_Exit(3);                  // (no destructors: other threads still run)
}

// The guest's address space. Its top half holds three views of the same
// 512 MB of physical memory, as on the 360: 0xA0000000 (64 KB pages),
// 0xC0000000 (16 MB pages) and 0xE0000000 (4 KB pages); the game and its D3D
// library turn physical addresses into any of them, so they share memory.
static constexpr uint64_t PHYS_SIZE = 0x20000000;
static constexpr uint64_t PHYS_VIEWS[] = {0xA0000000ull, 0xC0000000ull, 0xE0000000ull};

void* host_reserve(uint64_t size) {
#ifdef _WIN32
    uint8_t* p = (uint8_t*)VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return nullptr;
    VirtualFree(p, 0, MEM_RELEASE);                // (taken again in pieces, at the same place)
    HANDLE phys = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)PHYS_SIZE, nullptr);
    if (!phys) return nullptr;
    if (!VirtualAlloc(p, PHYS_VIEWS[0], MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return nullptr;
    DWORD old;
    VirtualProtect(p, 0x10000, PAGE_READONLY, &old);   // (the bottom: see below)
    for (uint64_t v : PHYS_VIEWS)
        if (!MapViewOfFileEx(phys, FILE_MAP_ALL_ACCESS, 0, 0, PHYS_SIZE, p + v)) return nullptr;
    if (size > 0x100000000ull && !VirtualAlloc(p + 0x100000000ull, size - 0x100000000ull, MEM_RESERVE | MEM_COMMIT,
                                               PAGE_READWRITE))
        return nullptr;
    return p;
#else
    uint8_t* p = (uint8_t*)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    // The bottom 64 KB reads as zeros and can't be written: the game reads near
    // null and goes on (its lookup in the linear file's table, sub_829B70C8,
    // compares a name against address 2 when the path has no backslash).
    mprotect(p, 0x10000, PROT_READ);
    const int fd = memfd_create("vegaslink-physical", 0);
    if (fd < 0 || ftruncate(fd, PHYS_SIZE) != 0) return nullptr;
    for (uint64_t v : PHYS_VIEWS)
        if (mmap(p + v, PHYS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) return nullptr;
    close(fd);
    return p;
#endif
}

// A host stack inside the guest space (for host_run_on_stack): Size bytes,
// with an inaccessible page block below it, so running out of stack stops at
// once instead of writing over the guest memory under it.
// (stacks of ended threads are kept for the next thread: a 16 MB stack per
// thread, never given back, ran the virtual heap out after a few hundred
// short-lived threads - loading Terrorist Hunt crashed)
static std::mutex g_stack_pool_mu;
static std::vector<std::pair<uint32_t, uint32_t>> g_stack_pool;   // (size, address)
void host_stack_release(uint32_t a, uint32_t size) {
    if (!a) return;
    std::lock_guard<std::mutex> lk(g_stack_pool_mu);
    g_stack_pool.emplace_back(size, a);
}
uint32_t host_stack_alloc(uint32_t size) {
    {
        std::lock_guard<std::mutex> lk(g_stack_pool_mu);
        for (size_t i = 0; i < g_stack_pool.size(); i++)
            if (g_stack_pool[i].first == size) {
                const uint32_t a = g_stack_pool[i].second;
                g_stack_pool.erase(g_stack_pool.begin() + i);
                return a;
            }
    }
    constexpr uint32_t GUARD = 0x10000;
    const uint32_t a = guest_alloc(size + GUARD, 0x10000);
    if (!a) return 0;
#ifdef _WIN32
    DWORD old;
    VirtualProtect(g_base + a, GUARD, PAGE_NOACCESS, &old);
#else
    mprotect(g_base + a, GUARD, PROT_NONE);
#endif
    return a + GUARD;
}

// Runs Fn(Arg) with the stack pointer in [Lo, Lo+Size): the decomp's C++
// passes addresses of its locals to guest code, so the thread's host stack
// must lie inside the guest address space (game/runtime/guest_runtime.cpp).
// x86-64, both calling conventions: rbx keeps the old stack pointer; 32 bytes
// of home space for Windows; on Windows the thread's stack bounds (TIB) are
// moved too, for the system's stack checks.
static thread_local void (*run_fn)(void*);
static thread_local void* run_arg;
__attribute__((noinline)) static void run_trampoline() { run_fn(run_arg); }
void host_run_on_stack(uint8_t* lo, size_t size, void (*fn)(void*), void* arg) {
    run_fn = fn;
    run_arg = arg;
    uint8_t* top = (uint8_t*)((uintptr_t)(lo + size) & ~(uintptr_t)15);
#ifdef _WIN32
    NT_TIB* tib = (NT_TIB*)NtCurrentTeb();
    void* const old_base = tib->StackBase;
    void* const old_limit = tib->StackLimit;
    tib->StackBase = top;
    tib->StackLimit = lo;
#endif
    void (*tramp)() = run_trampoline;
    asm volatile(
        "mov %%rsp, %%rbx\n\t"
        "mov %0, %%rsp\n\t"
        "sub $32, %%rsp\n\t"
        "call *%1\n\t"
        "mov %%rbx, %%rsp\n\t"
        :
        : "r"(top), "r"(tramp)
        : "rbx", "rax", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3",
          "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15",
          "memory", "cc");
#ifdef _WIN32
    tib->StackBase = old_base;
    tib->StackLimit = old_limit;
#endif
}

void host_fatal(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log_info("%s", buf);
#ifdef _WIN32
    MessageBoxA(nullptr, buf, "VegasLink", MB_OK | MB_ICONERROR);
#endif
    std::_Exit(1);
}

std::filesystem::path host_data_dir() {
    static const std::filesystem::path d = [] {
        const auto exe = host_exe_dir();
        std::error_code ec;
        if (std::filesystem::exists(exe / "default.xex", ec) || getenv("VEGAS_PORTABLE")) return exe;
        std::filesystem::path p;
#ifdef _WIN32
        if (const wchar_t* la = _wgetenv(L"LOCALAPPDATA")) p = std::filesystem::path(la) / L"VegasLink";
#else
        if (const char* x = getenv("XDG_DATA_HOME")) p = std::filesystem::path(x) / "VegasLink";
        else if (const char* h = getenv("HOME")) p = std::filesystem::path(h) / ".local" / "share" / "VegasLink";
#endif
        if (p.empty()) return exe;
        std::filesystem::create_directories(p, ec);
        return ec ? exe : p;
    }();
    return d;
}

std::filesystem::path host_exe_dir() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n && n < MAX_PATH) return std::filesystem::path(buf).parent_path();
#else
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) { buf[n] = 0; return std::filesystem::path(buf).parent_path(); }
#endif
    return std::filesystem::current_path();
}

extern thread_local PPCContext* CurrentGuestContext;

// The guest's calls that led here: the PowerPC stack's back chain (each frame's first word is the caller's
// frame; the return address is saved 8 bytes below it).
void log_guest_stack() {
    const PPCContext* c = CurrentGuestContext;
    if (!c) return;
    std::string out;
    uint32_t frame = c->r1.u32;
    for (int i = 0; i < 24; i++) {
        if (frame < 0x40000000u || frame > 0x7FFFFFF0u) break;
        const uint32_t back = g_r32(frame);
        if (back <= frame || back - frame > 0x100000u) break;
        const uint32_t ret = g_r32(back - 8);
        char t[12];
        snprintf(t, sizeof t, " %08x", ret);
        out += t;
        frame = back;
    }
    log_info("  called from (lr %08x)%s", (uint32_t)c->lr, out.c_str());
}

static void report_fuzz() {                                // (VEGAS_FUZZ: the packet that may have done it)
    if (const uint32_t n = fuzz::last_case())
        log_info("crash: the last damaged packet was #%u - see vegaslink_fuzz.log", n);
}

static void report_fault(uintptr_t addr) {
    report_fuzz();
    const uintptr_t b = (uintptr_t)g_base;
    if (addr >= b && addr < b + 0x100000000ull)
        log_info("crash: guest address %08llx (last system call: %s)", (unsigned long long)(addr - b), last_import);
    else
        log_info("crash: host address %p (last system call: %s)", (void*)addr, last_import);
    if (const PPCContext* c = CurrentGuestContext)        // (the guest thread's registers, as last saved)
        log_info("  lr %08x  r1 %08x  r3 %08x  r4 %08x  r5 %08x  r29 %08x  r30 %08x  r31 %08x  pcr %08x",
                 (uint32_t)c->lr, c->r1.u32, c->r3.u32, c->r4.u32, c->r5.u32, c->r29.u32, c->r30.u32, c->r31.u32,
                 c->r13.u32);
    log_guest_stack();
}

// (anything else that ends the program: logged before it goes, so a crash always leaves its line)
static void on_terminate() {
    const char* what = "";
    try {
        if (auto e = std::current_exception()) std::rethrow_exception(e);
    } catch (const std::exception& x) {
        what = x.what();
    } catch (...) {
        what = "(not a std::exception)";
    }
    report_fuzz();
    log_info("crash: an error the program didn't handle: %s (last system call: %s)", what, last_import);
    if (const PPCContext* c = CurrentGuestContext)
        log_info("  lr %08x  r1 %08x  r3 %08x  r4 %08x  r31 %08x", (uint32_t)c->lr, c->r1.u32, c->r3.u32, c->r4.u32,
                 c->r31.u32);
    std::_Exit(5);
}
static void on_abort(int) {
    report_fuzz();
    log_info("crash: the program aborted (last system call: %s)", last_import);
    std::_Exit(6);
}

#ifdef _WIN32
static LONG WINAPI on_exception(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        report_fault((uintptr_t)e->ExceptionRecord->ExceptionInformation[1]);
        ExitProcess(4);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
// (the last chance, for what nothing caught: a stack overflow, an illegal instruction, a division by zero...)
static LONG WINAPI on_unhandled(EXCEPTION_POINTERS* e) {
    report_fuzz();
    log_info("crash: exception %08lx at %p (last system call: %s)", (unsigned long)e->ExceptionRecord->ExceptionCode,
             e->ExceptionRecord->ExceptionAddress, last_import);
    if (const PPCContext* c = CurrentGuestContext)
        log_info("  lr %08x  r1 %08x  r3 %08x  r4 %08x  r31 %08x", (uint32_t)c->lr, c->r1.u32, c->r3.u32, c->r4.u32,
                 c->r31.u32);
    ExitProcess(7);
}
void install_crash_handler() {
    AddVectoredExceptionHandler(1, on_exception);
    SetUnhandledExceptionFilter(on_unhandled);
    std::set_terminate(on_terminate);
    signal(SIGABRT, on_abort);
}
#else
static void on_signal(int sig, siginfo_t* si, void*) {
    report_fault((uintptr_t)si->si_addr);
    signal(sig, SIG_DFL);
    _exit(4);
}
void install_crash_handler() {
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
    sigaction(SIGILL, &sa, nullptr);
}
#endif

// ------------------------------------------------------------- interrupts --
// The 360's kernel and D3D keep state they share with interrupt handlers by
// turning external interrupts off on their processor (mfmsr / mtmsrd r13,1
// ... mtmsrd rOld,1). Here interrupt handlers run on host threads of their
// own, in parallel, so "off" is a lock that the handlers take too.
namespace {
std::recursive_mutex& interrupts() {
    static std::recursive_mutex m;
    return m;
}
}  // namespace
void interrupts_lock() { interrupts().lock(); }
void interrupts_unlock() { interrupts().unlock(); }

void ppc_mtmsrd(PPCContext& ctx, uint32_t v) {
    constexpr uint32_t EE = 0x8000;
    const bool was_on = (ctx.msr & EE) != 0, on = (v & EE) != 0;
    ctx.msr = (v & 0x8020) | (ctx.msr & ~0x8020u);
    if (was_on && !on) interrupts_lock();
    else if (!was_on && on) interrupts_unlock();
}

// --------------------------------------------------------------- time base --
// mftb: the 360's 50 MHz time base (game/runtime/guest_runtime.cpp), as
// build.sh's rewrite of __rdtsc gave it before XenonRecomp patch 0009
uint64_t GuestTimeBase();
uint64_t ppc_mftb() { return GuestTimeBase(); }

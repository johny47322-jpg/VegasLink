// kernel.cpp - the 360 system calls VegasLink implements (xboxkrnl.exe and
// xam.xex exports): memory, time, the process (objects.cpp: threads and
// synchronization; files.cpp: files). Every other import the game
// uses gets a generated stub (tools/gen_imports.py) that logs the call and
// returns 0; the log says which to implement next.
//
// Calling convention: arguments in r3..r10 (pointers are guest addresses),
// result in r3. Structures are big-endian guest memory (g_r32/g_w32).
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "ppc_recomp_shared.h"
#include "runtime.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace {
constexpr uint32_t STATUS_SUCCESS = 0, STATUS_NO_MEMORY = 0xC0000017;
}  // namespace

void kernel_init() {}

// ------------------------------------------------------------- memory --
// NtAllocateVirtualMemory(*BaseAddress, *RegionSize, AllocationType, Protect, ...).
// A reservation (or a reserve-and-commit) with no address gets a new block;
// committing pages inside a block (an address given) finds them there.
KERNEL_FUNC(NtAllocateVirtualMemory) {
    const uint32_t pbase = ctx.r3.u32, psize = ctx.r4.u32;
    const uint32_t page = (ctx.r5.u32 & 0x20000000) ? 0xFFFF : 0xFFF;   // (MEM_LARGE_PAGES: 64 KB pages)
    const uint32_t want = g_r32(pbase), size = (g_r32(psize) + page) & ~page;
    if (want) {
        uint32_t start, len;
        if (!guest_block_containing(want, start, len)) {
            log_info("NtAllocateVirtualMemory: %08x (%u bytes) isn't inside a reservation", want, size);
            ctx.r3.u64 = 0xC0000018;                 // STATUS_CONFLICTING_ADDRESSES
            return;
        }
        g_w32(pbase, want & ~0xFFFu);
        g_w32(psize, size);
        ctx.r3.u64 = STATUS_SUCCESS;
        return;
    }
    const uint32_t a = guest_alloc(size, 0x10000);
    if (getenv("VEGAS_TRACE_MEMORY"))
        log_info("NtAllocateVirtualMemory(%u bytes, type %x) = %08x (lr %08x)", size, ctx.r5.u32, a, (uint32_t)ctx.lr);
    if (!a) { ctx.r3.u64 = STATUS_NO_MEMORY; return; }
    g_w32(pbase, a);
    g_w32(psize, size);
    ctx.r3.u64 = STATUS_SUCCESS;
}
// NtFreeVirtualMemory(*BaseAddress, *RegionSize, FreeType, ...): MEM_RELEASE
// (0x8000) gives the whole reservation back; MEM_DECOMMIT (0x4000) only
// gives up pages inside it, which stay the game's
KERNEL_FUNC(NtFreeVirtualMemory) {
    const uint32_t a = g_r32(ctx.r3.u32), type = ctx.r5.u32;
    if (getenv("VEGAS_TRACE_MEMORY")) log_info("NtFreeVirtualMemory(%08x, type %x) (lr %08x)", a, type, (uint32_t)ctx.lr);
    if (type & 0x8000) guest_free(a);
    else if (type & 0x4000) {                        // (decommitted pages come back zeroed when committed again)
        uint32_t start, len;
        if (guest_block_containing(a, start, len)) {
            const uint32_t from = a & ~0xFFFu;
            uint32_t size = ctx.r4.u32 ? (g_r32(ctx.r4.u32) + (a - from) + 0xFFF) & ~0xFFFu : 0;
            if (!size || from + size > start + len) size = start + len - from;
            memset(g_base + from, 0, size);
        }
    }
    ctx.r3.u64 = STATUS_SUCCESS;
}
// MmAllocatePhysicalMemoryEx(Flags, Size, Protect, MinAddress, MaxAddress, Alignment)
KERNEL_FUNC(MmAllocatePhysicalMemoryEx) {
    uint32_t align = ctx.r8.u32 ? ctx.r8.u32 : 0x1000;
    const uint32_t size = ctx.r4.u32;
    ctx.r3.u64 = guest_alloc((size + 0xFFF) & ~0xFFFu, align < 0x1000 ? 0x1000 : align, true);
    if (getenv("VEGAS_TRACE_MEMORY"))
        log_info("MmAllocatePhysicalMemoryEx(%u bytes, align %x) = %08x (lr %08x)", size, align, ctx.r3.u32, (uint32_t)ctx.lr);
}
KERNEL_FUNC(MmFreePhysicalMemory) { guest_free(ctx.r4.u32); }
KERNEL_FUNC(MmQueryAllocationSize) { ctx.r3.u64 = guest_alloc_size(ctx.r3.u32); }
KERNEL_FUNC(MmGetPhysicalAddress) { ctx.r3.u64 = ctx.r3.u32 & 0x1FFFFFFF; }
KERNEL_FUNC(ExAllocatePool) { ctx.r3.u64 = guest_alloc(ctx.r3.u32); }
KERNEL_FUNC(ExAllocatePoolWithTag) { ctx.r3.u64 = guest_alloc(ctx.r3.u32); }
KERNEL_FUNC(ExFreePool) { guest_free(ctx.r3.u32); }

// --------------------------------------------------------------- time --
KERNEL_FUNC(KeQueryPerformanceFrequency) { ctx.r3.u64 = 50000000; }
// KeQuerySystemTime(*Time): 100 ns units since 1601
KERNEL_FUNC(KeQuerySystemTime) {
    using namespace std::chrono;
    const uint64_t t = (uint64_t)duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count() / 100 +
                       116444736000000000ull;
    g_w64(ctx.r3.u32, t);
}

// ------------------------------------------------------------ process --
KERNEL_FUNC(KeGetCurrentProcessType) { ctx.r3.u64 = 1; }           // a title
KERNEL_FUNC(XexCheckExecutablePrivilege) { ctx.r3.u64 = 0; }

// ------------------------------------------------------- memory queries --
KERNEL_FUNC(MmQueryAddressProtect) { ctx.r3.u64 = 4; }          // PAGE_READWRITE
KERNEL_FUNC(MmSetAddressProtect) {}
// NtQueryVirtualMemory(BaseAddress, *MEMORY_BASIC_INFORMATION): one committed read/write page range
KERNEL_FUNC(NtQueryVirtualMemory) {
    const uint32_t a = ctx.r3.u32 & ~0xFFFu, m = ctx.r4.u32;
    g_w32(m + 0, a);                                // BaseAddress
    g_w32(m + 4, a);                                // AllocationBase
    g_w32(m + 8, 4);                                // AllocationProtect
    g_w32(m + 12, 0x1000);                          // RegionSize
    g_w32(m + 16, 0x1000);                          // State: MEM_COMMIT
    g_w32(m + 20, 4);                               // Protect
    g_w32(m + 24, 0x20000);                         // Type: MEM_PRIVATE
    ctx.r3.u64 = STATUS_SUCCESS;
}
// MmQueryStatistics(*MM_STATISTICS): a 512 MB console, about half free for the title
KERNEL_FUNC(MmQueryStatistics) {
    const uint32_t s = ctx.r3.u32;
    if (g_r32(s) != 0x68) { ctx.r3.u64 = 0xC000000D; return; }   // (Length must be set by the caller)
    memset(g_base + s + 4, 0, 0x64);
    g_w32(s + 4, 0x20000);                          // TotalPhysicalPages
    g_w32(s + 8, 0x100);                            // KernelPages
    g_w32(s + 12, 0x10000);                         // TitleAvailablePages
    g_w32(s + 16, 0x2FFF0000);                      // TitleTotalVirtualMemoryBytes
    g_w32(s + 20, 0x00160000);                      // TitleReservedVirtualMemoryBytes
    g_w32(s + 24, 0x1000);                          // TitlePhysicalPages
    g_w32(s + 0x64, 0x1FFFF);                       // HighestPhysicalPage
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ------------------------------------------------------------ exceptions --
// The game's code runs as host code: there is no 360 exception dispatch.
// RtlRaiseException's one common use, naming a thread for the debugger
// (0x406D1388), is logged; anything else is reported and ends the game.
KERNEL_FUNC(RtlRaiseException) {
    const uint32_t rec = ctx.r3.u32, code = g_r32(rec);
    if (code == 0x406D1388) {                       // (THREADNAME_INFO: Type, *Name, ThreadId, Flags)
        const uint32_t info = rec + 20;
        const uint32_t name = g_r32(info + 4);
        log_info("thread %08x is named \"%s\"", g_r32(info + 8), name ? (const char*)g_base + name : "");
        return;
    }
    log_info("RtlRaiseException(%08x) at %08x: the game raised an exception", code, g_r32(rec + 12));
    abort();
}
KERNEL_FUNC(RtlCaptureContext) { memset(g_base + ctx.r3.u32, 0, 0x200); }
KERNEL_FUNC(RtlUnwind) { log_info("RtlUnwind: not supported"); }
KERNEL_FUNC(__C_specific_handler) { ctx.r3.u64 = 1; }   // ExceptionContinueSearch

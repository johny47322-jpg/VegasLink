// gpu.cpp - the GPU's command processor, without drawing yet, and the Vd*
// calls (the kernel's video driver).
//
// The game's D3D library writes PM4 command packets into a ring buffer and
// moves the write pointer (a GPU register: memory-mapped at 0x7FC80000, so
// in the recompiled code a plain store). It then waits for the GPU: fences
// the GPU writes to memory (scratch registers, EVENT_WRITE_SHD), the read
// pointer it writes back, interrupts. This processor follows the ring
// buffer and does all of that, so the game runs; the drawing packets are
// read and skipped. The renderer (docs/NATIVE-PORT.md, phase 3) replaces the
// D3D library itself, after which this only has to keep the game's own
// waits on the GPU working.
//
// GPU addresses are physical: guest 0xA0000000 + address (memory.cpp's
// physical heap, which MmGetPhysicalAddress maps the same way).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "ppc_recomp_shared.h"
#include "runtime.h"
#include "../gpu/d3d11.h"
#include "../gpu/present.h"
#include "../gpu/soft.h"

#define KERNEL_FUNC(name) PPC_FUNC(__imp__##name)

namespace {
// (VEGAS_PROFILE: the command processor thread's time, by what it did - see cp_profile_report)
std::atomic<uint64_t> g_cp_idle_ns{0}, g_cp_wait_ns{0}, g_cp_draw_ns{0}, g_cp_swap_ns{0};
constexpr uint32_t MMIO = 0x7FC80000;           // the GPU's registers, as the CPU sees them
// registers (dword indices)
constexpr uint32_t CP_RB_WPTR = 0x01C5, SCRATCH_UMSK = 0x01DC, SCRATCH_ADDR = 0x01DD, SCRATCH_REG0 = 0x0578,
                   COHER_STATUS_HOST = 0x0A31;
// type-3 opcodes
enum : uint32_t {
    PM4_NOP = 0x10, PM4_REG_RMW = 0x21, PM4_DRAW_INDX = 0x22, PM4_WAIT_REG_MEM = 0x3C, PM4_MEM_WRITE = 0x3D,
    PM4_INDIRECT_BUFFER_PFD = 0x37, PM4_INDIRECT_BUFFER = 0x3F, PM4_COND_WRITE = 0x45, PM4_EVENT_WRITE = 0x46,
    PM4_ME_INIT = 0x48, PM4_INTERRUPT = 0x54, PM4_EVENT_WRITE_SHD = 0x58, PM4_EVENT_WRITE_CFL = 0x59,
    PM4_EVENT_WRITE_EXT = 0x5A, PM4_SET_BIN_MASK = 0x50, PM4_SET_BIN_SELECT = 0x51, PM4_SET_BIN_MASK_LO = 0x60,
    PM4_SET_BIN_MASK_HI = 0x61, PM4_SET_BIN_SELECT_LO = 0x62, PM4_SET_BIN_SELECT_HI = 0x63,
    PM4_EVENT_WRITE_ZPD = 0x5B, PM4_XE_SWAP = 0x64, PM4_IM_LOAD = 0x27, PM4_IM_LOAD_IMMEDIATE = 0x2B,
    PM4_SET_CONSTANT = 0x2D, PM4_LOAD_ALU_CONSTANT = 0x2F, PM4_DRAW_INDX_2 = 0x36,
};

// What a frame held (VEGAS_TRACE_GPU=frames logs it at each swap): the work
// the renderer will have to do, counted while there is none.
struct FrameStats { uint32_t draws, indices, constants, shaders; } g_frame;

// VEGAS_DUMP_SHADERS=DIR: each distinct shader the game loads (IM_LOAD,
// IM_LOAD_IMMEDIATE), as DIR/<vs|ps>_<hash>.bin (Xenos microcode, big-endian
// dwords), for developing the shader translator. They come from the game's
// files: they stay on the player's machine.
void dump_shader(uint32_t type, uint32_t addr, uint32_t dwords) {
    static const char* dir = getenv("VEGAS_DUMP_SHADERS");
    if (!dir || !dwords || dwords > 0x10000) return;
    uint64_t h = 1469598103934665603ull;                     // (FNV-1a of the microcode)
    for (uint32_t i = 0; i < dwords * 4; i++) h = (h ^ g_base[addr + i]) * 1099511628211ull;
    static std::mutex lk;
    static std::set<uint64_t> seen;
    std::lock_guard<std::mutex> g(lk);
    if (!seen.insert(h).second) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/%s_%016llx.bin", dir, type == 0 ? "vs" : "ps", (unsigned long long)h);
    if (FILE* f = fopen(path, "wb")) {
        fwrite(g_base + addr, 4, dwords, f);
        fclose(f);
    }
}

uint32_t g_regs[0x10000];
uint32_t g_rb_base, g_rb_size, g_rptr_writeback, g_rptr;
std::atomic<uint32_t> g_callback{0}, g_callback_data{0};
std::atomic<bool> g_started{false};
std::atomic<uint64_t> g_frames{0};
std::mutex g_irq_lock;                          // (one interrupt at a time, as on the 360)
PPCContext* g_irq_ctx;                          // the interrupt thread's guest side

bool trace_irq() {
    static const bool on = getenv("VEGAS_TRACE_IRQ") != nullptr;
    return on;
}
uint32_t g_cur_ptr;
uint64_t g_bin_mask = ~0ull, g_bin_select = ~0ull;   // predicated tiling
uint32_t gva(uint32_t phys) { return 0xA0000000u + (phys & 0x1FFFFFFFu); }

// a 32-bit value the GPU writes, in the endianness the low address bits ask for
void gpu_write(uint32_t addr, uint32_t v) {
    const uint32_t endian = addr & 3;
    uint32_t raw;
    switch (endian) {
        case 1: raw = ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF); break;   // 8 in 16
        case 2: raw = __builtin_bswap32(v); break;                                // 8 in 32
        case 3: raw = (v << 16) | (v >> 16); break;                               // 16 in 32
        default: raw = v; break;
    }
    memcpy(g_base + gva(addr & ~3u), &raw, 4);
    if (trace_irq() && (addr & 0x1FFFFFFCu) == 0x20b000) log_info("GPU fence write %08x <- %08x (packet %08x at %08x)", addr, v, g_r32(g_cur_ptr), g_cur_ptr);
}
uint32_t gpu_read(uint32_t addr) {
    uint32_t raw;
    memcpy(&raw, g_base + gva(addr & ~3u), 4);
    switch (addr & 3) {
        case 1: return ((raw & 0x00FF00FF) << 8) | ((raw >> 8) & 0x00FF00FF);
        case 2: return __builtin_bswap32(raw);
        case 3: return (raw << 16) | (raw >> 16);
        default: return raw;
    }
}

uint32_t g_hist[16][4]; uint32_t g_hist_n;
void dispatch_interrupt(uint32_t source, uint32_t cpu) {
    const uint32_t cb = g_callback;
    if (!cb || !g_irq_ctx) return;
    if (trace_irq() && source == 1) {
        const uint32_t rec = g_r32(g_callback_data + 10772);
        log_info("IRQ cpu %u: record %08x: %08x %08x %08x %08x | %08x %08x %08x %08x", cpu, rec,
                 g_r32(rec), g_r32(rec + 4), g_r32(rec + 8), g_r32(rec + 12), g_r32(rec + 16), g_r32(rec + 20),
                 g_r32(rec + 24), g_r32(rec + 28));
        for (uint32_t i = 0; i < 16; i++) {
            const uint32_t* h = g_hist[(g_hist_n + i) & 15];
            log_info("   pkt %08x at %08x: %08x %08x", h[0], h[1], h[2], h[3]);
        }
    }
    std::lock_guard<std::mutex> lk(g_irq_lock);
    interrupts_lock();
    PPCContext& ctx = *g_irq_ctx;
    g_base[ctx.r13.u32 + 0x10C] = (uint8_t)cpu;
    ctx.r3.u64 = source;
    ctx.r4.u64 = g_callback_data;
    (PPC_LOOKUP_FUNC(g_base, cb))(ctx, g_base);
    interrupts_unlock();
}

bool trace_regs();
// The display's gamma ramp (DC_LUT_*: the game sets it through the GPU's
// registers, as Xenia's register notes describe): a 256-entry table of 10-bit
// R G B for an 8-bit front buffer, or a 128-entry piecewise-linear ramp
// (base, delta) for a 10-bit one. The 360 applies it on the way to the TV;
// the picture was darker and harder without it.
uint32_t g_lut256[256];
uint32_t g_lutpwl[128][3];
uint32_t g_lut_comp = 0;
std::atomic<uint32_t> g_lut_gen{0};
void lut_init() {
    for (uint32_t i = 0; i < 256; i++) {
        const uint32_t v = i * 1023 / 255;
        g_lut256[i] = v << 20 | v << 10 | v;
    }
    for (uint32_t i = 0; i < 128; i++)
        for (int c = 0; c < 3; c++) g_lutpwl[i][c] = ((i * 0xFFFF / 0x7F) & ~0x3Fu) | (i < 0x7F ? 0x200u << 16 : 0);
}
struct LutInit { LutInit() { lut_init(); } } g_lut_init;
void lut_write(uint32_t index, uint32_t v) {
    static bool told = false;
    if (!told) { told = true; log_info("GPU: the game sets the gamma ramp (register %04x = %08x)", index, v); }
    const uint32_t mask = g_regs[0x1927] & 7;
    if (index == 0x1922) { g_lut_comp = 0; return; }
    if (index == 0x1923 || index == 0x1924) {                 // (sequential red, green, blue; blue's write steps the index)
        const bool pwl = index == 0x1924;
        const uint32_t idx = g_regs[0x1922] & (pwl ? 0x7F : 0xFF);
        if (mask & (1u << (2 - g_lut_comp))) {
            if (pwl) g_lutpwl[idx][g_lut_comp] = v & ~0x003F003Fu;
            else {
                const uint32_t c = (v >> 6) & 0x3FF, sh = 20 - 10 * g_lut_comp;
                g_lut256[idx] = (g_lut256[idx] & ~(0x3FFu << sh)) | c << sh;
            }
        }
        if (++g_lut_comp >= 3) {
            g_lut_comp = 0;
            g_regs[0x1922] = (g_regs[0x1922] & ~(pwl ? 0x7Fu : 0xFFu)) | ((idx + 1) & (pwl ? 0x7F : 0xFF));
        }
    } else if (index == 0x1925) {                             // (all three at once: 0-9 blue, 10-19 green, 20-29 red)
        const uint32_t idx = g_regs[0x1922] & 0xFF;
        uint32_t e = g_lut256[idx];
        for (int k = 0; k < 3; k++)
            if (mask & (1u << k)) e = (e & ~(0x3FFu << (10 * k))) | (v & (0x3FFu << (10 * k)));
        g_lut256[idx] = e;
        g_regs[0x1922] = (g_regs[0x1922] & ~0xFFu) | ((idx + 1) & 0xFF);
    }
    g_lut_gen++;
}

void write_reg(uint32_t index, uint32_t v) {
    index &= 0xFFFF;
    if (trace_regs()) log_info("GPU reg %04x = %08x", index, v);
    g_regs[index] = v;
    if (index >= 0x1922 && index <= 0x1925) lut_write(index, v);
    if (trace_irq() && (index == SCRATCH_ADDR || index == SCRATCH_UMSK || (index >= SCRATCH_REG0 && index < SCRATCH_REG0 + 8)))
        log_info("GPU scratch reg %04x = %08x (packet at %08x, ring %x..)", index, v, g_cur_ptr, g_rptr);
    if (index < 0x8000) g_w32(MMIO + index * 4, v);       // (the CPU reads registers there)
    if (index >= SCRATCH_REG0 && index < SCRATCH_REG0 + 8) {   // (written back to memory when unmasked)
        const uint32_t n = index - SCRATCH_REG0;
        if (g_regs[SCRATCH_UMSK] & (1u << n)) g_w32(gva(g_regs[SCRATCH_ADDR] + n * 4), v);
    }
    if (index == COHER_STATUS_HOST) g_regs[index] = v & ~0x80000000u;   // (cache flushes: done at once)
}

// waits for a CPU-side condition (WAIT_REG_MEM): polls, as the GPU would
bool compare(uint32_t func, uint32_t value, uint32_t ref) {
    switch (func & 7) {
        case 0: return false;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
    }
}

void execute(uint32_t addr, uint32_t words);

uint32_t g_frontbuffer[6];                      // VdSwap's front buffer (a texture fetch constant)
void load_soft_shader(uint32_t type, uint32_t addr, uint32_t dwords) {
    std::vector<uint32_t> w(dwords);
    for (uint32_t i = 0; i < dwords; i++) w[i] = g_r32(addr + i * 4);
    if (soft::enabled()) soft::load_shader(type, w.data(), dwords);
    if (d3d::enabled()) d3d::load_shader(type, w.data(), dwords);
}

// one packet at Ptr (a guest address); returns the words it took
bool trace_gpu() {                                  // VEGAS_TRACE_GPU=1: every packet
    static const bool on = getenv("VEGAS_TRACE_GPU") && strcmp(getenv("VEGAS_TRACE_GPU"), "frames") != 0;
    return on;
}
bool trace_frames() {                               // VEGAS_TRACE_GPU=frames (or 1): each frame's totals
    static const bool on = getenv("VEGAS_TRACE_GPU") != nullptr;
    return on;
}
bool trace_regs() {                                 // VEGAS_TRACE_GPU=regs: the register writes of the first frames
    static const bool on = getenv("VEGAS_TRACE_GPU") && strcmp(getenv("VEGAS_TRACE_GPU"), "regs") == 0;
    return on && g_frames < 3;
}

// ------------------------------------------------------------ frame rate --
// Each second: the game's frames (its swaps), its draws, and the share of
// the time the renderer took on the command processor's thread (in the
// window's title; VEGAS_FPS=1 also logs it).
struct Stats {
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    uint32_t frames = 0, draws = 0;
    uint64_t render_ns = 0;
} g_stats;
uint64_t ns_since(std::chrono::steady_clock::time_point t) {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t).count();
}
void stats_frame() {
    g_stats.frames++;
    const uint64_t ns = ns_since(g_stats.since);
    if (ns < 1000000000ull) return;
    const double sec = ns / 1e9, fps = g_stats.frames / sec;
    static uint64_t shown_before = 0;
    const bool drawn = soft::enabled() || d3d::enabled();
    const uint64_t shown = d3d::enabled() ? d3d::frames_shown() : soft::enabled() ? soft::frames_shown() : 0;
    char text[200];
    if (drawn)
        snprintf(text, sizeof text, "game %.1f fps | shown %.1f fps | %.0f draws/frame | renderer on game thread %.0f%% | frame %llu",
                 fps, (shown - shown_before) / sec, g_stats.frames ? (double)g_stats.draws / g_stats.frames : 0.0,
                 100.0 * g_stats.render_ns / ns, (unsigned long long)g_frames.load());
    else
        snprintf(text, sizeof text, "game %.1f fps | %.0f draws/frame | frame %llu", fps,
                 g_stats.frames ? (double)g_stats.draws / g_stats.frames : 0.0, (unsigned long long)g_frames.load());
    shown_before = shown;
    present::status(text);
    d3d::status(text);
    static const bool log = getenv("VEGAS_FPS") != nullptr;
    if (log) log_info("%s", text);
    g_stats = Stats{};
}

uint32_t packet(uint32_t ptr, uint32_t avail) {
    const uint32_t h = g_r32(ptr);
    g_cur_ptr = ptr;
    if (trace_gpu()) log_info("GPU packet %08x at %08x", h, ptr);
    const uint32_t type = h >> 30;
    if (h == 0 || h == 0xCDCDCDCD) return 1;
    switch (type) {
        case 0: {                                 // registers from Base on (or all into one)
            const uint32_t n = ((h >> 16) & 0x3FFF) + 1, base = h & 0x7FFF, one = (h >> 15) & 1;
            for (uint32_t i = 0; i < n && i + 1 < avail; i++) write_reg(one ? base : base + i, g_r32(ptr + 4 + i * 4));
            return 1 + n;
        }
        case 1:                                   // two registers
            write_reg(h & 0x7FF, g_r32(ptr + 4));
            write_reg((h >> 11) & 0x7FF, g_r32(ptr + 8));
            return 3;
        case 2:
            return 1;
        default: break;
    }
    const uint32_t op = (h >> 8) & 0x7F, n = ((h >> 16) & 0x3FFF) + 1;
    auto d = [&](uint32_t i) { return g_r32(ptr + 4 + i * 4); };
    // predicated packets (bit 0) run only for the bins selected (predicated
    // tiling: one recorded pass, replayed per tile)
    if ((h & 1) && !(g_bin_select & g_bin_mask)) return 1 + n;
    if (trace_irq()) { uint32_t* e = g_hist[g_hist_n++ & 15]; e[0] = h; e[1] = ptr; e[2] = d(0); e[3] = n > 1 ? d(1) : 0; }
    switch (op) {
        case PM4_INDIRECT_BUFFER:
        case PM4_INDIRECT_BUFFER_PFD:
            if (trace_irq()) log_info("GPU IB %08x +%x (from %08x)", gva(d(0)), d(1) & 0xFFFFF, ptr);
            execute(gva(d(0)), d(1) & 0xFFFFF);
            break;
        case PM4_MEM_WRITE:                       // address, then values
            for (uint32_t i = 1; i < n; i++) gpu_write(d(0) + (i - 1) * 4, d(i));
            break;
        case PM4_EVENT_WRITE_SHD: {               // initiator, address, value (or a counter)
            const uint32_t v = (d(0) & 0x80000000u) ? (uint32_t)g_frames.load() : d(2);
            if (trace_gpu()) log_info("GPU fence %08x <- %08x", d(1), v);
            gpu_write(d(1), v);
            break;
        }
        case PM4_EVENT_WRITE_EXT: {               // the screen extents of what was drawn (16-bit values):
            // the whole screen, as Xenia reports it (min x, max x, min y, max y
            // in 8-pixel units, then min z, max z). D3D's tiling picks the tiles
            // to replay from them.
            static const uint16_t extents[6] = {0, 8192 >> 3, 0, 8192 >> 3, 0, 1};
            const uint32_t a = gva(d(1) & ~3u);
            for (int i = 0; i < 6; i++) g_w16(a + i * 2, extents[i]);
            break;
        }
        case PM4_EVENT_WRITE_CFL:                 // (nothing to report)
            break;
        case PM4_EVENT_WRITE_ZPD: {
            // An occlusion query's sample counts, 32 bytes at RB_SAMPLE_COUNT_ADDR
            // (0x2325, which D3D sets per tile with SET_CONSTANT just before):
            // D3D marks a query's end by filling the first counters with
            // 0xFFFFFEED and polls until the GPU replaces them (the game hung
            // loading its first mission). As Xenia does: the counters cleared,
            // and a fixed count of samples that passed (little-endian, as the
            // GPU writes them).
            const uint32_t addr = g_regs[0x2325] & 0x1FFFFFFC;
            if (addr < 0x1000) break;
            const uint32_t at = gva(addr);
            bool end = false;
            for (uint32_t i = 0; i < 32; i += 8)
                if (g_r32(at + i) == 0xFFFFFEED && g_r32(at + i + 4) == 0xFFFFFEED) end = true;
            if (!end) break;                      // (a query's begin: nothing to write yet)
            for (uint32_t i = 0; i < 32; i += 4) g_w32(at + i, 0);
            constexpr uint32_t SAMPLES = 1000;
            g_w32(at + 0, __builtin_bswap32(SAMPLES));    // (total)
            g_w32(at + 16, __builtin_bswap32(SAMPLES));   // (passed the depth test)
            break;
        }
        case PM4_SET_BIN_MASK: g_bin_mask = (uint64_t)d(0) << 32 | d(1); break;
        case PM4_SET_BIN_SELECT: g_bin_select = (uint64_t)d(0) << 32 | d(1); break;
        case PM4_SET_BIN_MASK_LO: g_bin_mask = (g_bin_mask & ~0xFFFFFFFFull) | d(0); break;
        case PM4_SET_BIN_MASK_HI: g_bin_mask = (g_bin_mask & 0xFFFFFFFFull) | (uint64_t)d(0) << 32; break;
        case PM4_SET_BIN_SELECT_LO: g_bin_select = (g_bin_select & ~0xFFFFFFFFull) | d(0); break;
        case PM4_SET_BIN_SELECT_HI: g_bin_select = (g_bin_select & 0xFFFFFFFFull) | (uint64_t)d(0) << 32; break;
        case PM4_REG_RMW: {                       // register = (register & and) | or
            const uint32_t r = d(0) & 0x1FFF;
            const uint32_t andm = (d(0) & (1u << 31)) ? g_regs[d(1) & 0x1FFF] : d(1);
            const uint32_t orm = (d(0) & (1u << 30)) ? g_regs[d(2) & 0x1FFF] : d(2);
            write_reg(r, (g_regs[r] & andm) | orm);
            break;
        }
        case PM4_WAIT_REG_MEM: {                  // WaitInfo, PollAddress, Reference, Mask, WaitCycles
            const uint32_t info = d(0), poll = d(1), ref = d(2), mask = d(3);
            int spins = 0;
            struct WaitLog {                      // (VEGAS_WAITS: how long the CP waited on these, every 10 s)
                std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
                uint32_t poll, info, ref, mask;
                ~WaitLog() {
                    static const bool on = getenv("VEGAS_WAITS") != nullptr;
                    if (!on) return;
                    static double ms = 0;
                    static uint32_t n = 0;
                    static std::map<uint32_t, double> by;
                    static auto last = std::chrono::steady_clock::now();
                    const auto now = std::chrono::steady_clock::now();
                    const double w = std::chrono::duration<double, std::milli>(now - t0).count();
                    ms += w; n++; by[poll] += w;
                    static std::map<uint32_t, uint32_t> refs;   // (what each waited for: info, ref, mask - the last seen)
                    refs[poll] = info;
                    static std::map<uint32_t, std::pair<uint32_t, uint32_t>> rm;
                    rm[poll] = {ref, mask};
                    if (now - last > std::chrono::seconds(10)) {
                        log_info("CP: %.0f ms waiting on memory or registers in %.1f s (%u waits)", ms,
                                 std::chrono::duration<double>(now - last).count(), n);
                        for (auto& [k, v] : by)
                            if (v > 5) log_info("CP:   %.0f ms on %s %08x (function %u, ref %08x, mask %08x)", v,
                                                (refs[k] & 0x10) ? "memory" : "register", k, refs[k] & 7, rm[k].first, rm[k].second);
                        ms = 0; n = 0; by.clear(); last = now;
                    }
                }
            } wait_log{std::chrono::steady_clock::now(), poll, info, ref, mask};
            struct WaitMark { std::chrono::steady_clock::time_point t; ~WaitMark() { g_cp_wait_ns += ns_since(t); } } wait_mark{std::chrono::steady_clock::now()};
            for (; spins < 100000; spins++) {
                const uint32_t v = (info & 0x10) ? gpu_read(poll) : g_regs[poll & 0xFFFF];
                if (compare(info, v & mask, ref)) break;
                if (spins < 2000) std::this_thread::yield();
                else std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            if (trace_irq() && ((poll & 0x1FFFFFF0) == 0x20a000 || spins >= 100000))
                log_info("GPU wait %08x %08x ref %08x mask %08x: %d spins", info, poll, ref, mask, spins);
            break;
        }
        case PM4_COND_WRITE: {                    // WaitInfo, PollAddress, Reference, Mask, WriteAddress, Value
            const uint32_t info = d(0), poll = d(1), ref = d(2), mask = d(3);
            const uint32_t v = (info & 0x10) ? gpu_read(poll) : g_regs[poll & 0xFFFF];
            if (compare(info, v & mask, ref)) {
                if (info & 0x100) gpu_write(d(4), d(5));
                else write_reg(d(4), d(5));
            }
            break;
        }
        case PM4_INTERRUPT:                       // to the processors in the mask
            for (uint32_t cpu = 0; cpu < 6; cpu++)
                if (d(0) & (1u << cpu)) dispatch_interrupt(1, cpu);
            break;
        case PM4_XE_SWAP:                         // (a finished frame)
            if (++g_frames % 600 == 0) log_info("GPU: %llu frames", (unsigned long long)g_frames.load());
            if (trace_frames())
                log_info("GPU frame %llu: %u draws (%u indices), %u constant writes, %u shader loads",
                         (unsigned long long)g_frames.load(), g_frame.draws, g_frame.indices, g_frame.constants,
                         g_frame.shaders);
            g_frame = {};
            {
                const auto t0 = std::chrono::steady_clock::now();
                if (soft::enabled()) soft::swap(g_frontbuffer, g_frames);
                if (d3d::enabled()) d3d::swap(g_frontbuffer, g_frames);
                g_stats.render_ns += ns_since(t0);
                g_cp_swap_ns += ns_since(t0);
            }
            stats_frame();
            break;
        case PM4_DRAW_INDX:                       // VizQuery, then DRAW_INITIATOR (its top half: the index count)
        case PM4_DRAW_INDX_2:                     // DRAW_INITIATOR, (inline indices)
            if (trace_regs()) log_info("GPU draw %08x %08x %08x", d(0), d(1), n > 2 ? d(2) : 0);
            g_frame.draws++;
            g_stats.draws++;
            g_frame.indices += d(op == PM4_DRAW_INDX ? 1 : 0) >> 16;
            if (soft::enabled() || d3d::enabled()) {
                std::vector<uint32_t> inl;
                if (op != PM4_DRAW_INDX)
                    for (uint32_t i = 1; i < n; i++) inl.push_back(d(i));
                const uint32_t init = op == PM4_DRAW_INDX ? d(1) : d(0);
                const uint32_t ib = op == PM4_DRAW_INDX && n > 2 ? d(2) : 0, ii = op == PM4_DRAW_INDX && n > 3 ? d(3) : 0;
                const auto t0 = std::chrono::steady_clock::now();
                if (soft::enabled()) soft::draw(g_regs, init, ib, ii, inl.data(), (uint32_t)inl.size());
                if (d3d::enabled()) d3d::draw(g_regs, init, ib, ii, inl.data(), (uint32_t)inl.size());
                g_stats.render_ns += ns_since(t0);
                g_cp_draw_ns += ns_since(t0);
            }
            break;
        case PM4_SET_CONSTANT: {                  // type << 16 | index, then the values
            g_frame.constants += n - 1;
            const uint32_t type = (d(0) >> 16) & 0xFF, index = d(0) & 0x7FF;
            static const uint32_t base[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
            if (type < 5)
                for (uint32_t i = 1; i < n; i++) write_reg(base[type] + index + i - 1, d(i));
            break;
        }
        case PM4_LOAD_ALU_CONSTANT: {             // address, type << 16 | index, size (dwords)
            const uint32_t addr = gva(d(0) & 0x3FFFFFFF), type = (d(1) >> 16) & 0xFF, index = d(1) & 0x7FF, size = d(2) & 0xFFF;
            static const uint32_t base[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
            if (type < 5)
                for (uint32_t i = 0; i < size; i++) write_reg(base[type] + index + i, g_r32(addr + i * 4));
            break;
        }
        case PM4_IM_LOAD:                         // type | address, start | size (dwords)
            g_frame.shaders++;
            dump_shader(d(0) & 3, gva(d(0) & ~3u), d(1) & 0xFFFF);
            if (soft::enabled() || d3d::enabled()) load_soft_shader(d(0) & 3, gva(d(0) & ~3u), d(1) & 0xFFFF);
            break;
        case PM4_IM_LOAD_IMMEDIATE:               // type, start | size, then the microcode
            g_frame.shaders++;
            dump_shader(d(0) & 3, ptr + 12, d(1) & 0xFFFF);
            if (soft::enabled() || d3d::enabled()) load_soft_shader(d(0) & 3, ptr + 12, d(1) & 0xFFFF);
            break;
        default: {                                // drawing, state, constants, shaders: not yet
            static bool seen[128];
            if (trace_irq() && !seen[op]) { seen[op] = true; log_info("GPU: packet type 3 op %02x not handled (%08x)", op, h); }
            break;
        }
    }
    return 1 + n;
}

uint64_t hash_words(uint32_t addr, uint32_t words) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < words; i++) h = (h ^ g_r32(addr + i * 4)) * 1099511628211ull;
    return h;
}
void execute(uint32_t addr, uint32_t words) {
    const uint64_t before = trace_irq() ? hash_words(addr, words) : 0;
    for (uint32_t i = 0; i < words;) i += packet(addr + i * 4, words - i);
    if (trace_irq() && hash_words(addr, words) != before) log_info("GPU IB %08x +%x changed while it ran", addr, words);
}

// (VEGAS_PROFILE: where the command processor's thread spent its time, every 10 s - the game's
// threads wait on it, and it isn't one of theirs)
void cp_profile_report() {
    static const bool on = getenv("VEGAS_PROFILE") != nullptr;
    if (!on) return;
    static auto since = std::chrono::steady_clock::now();
    const uint64_t ns = ns_since(since);
    if (ns < 10000000000ull) return;
    since = std::chrono::steady_clock::now();
    const double idle = g_cp_idle_ns.exchange(0), wait = g_cp_wait_ns.exchange(0), draw = g_cp_draw_ns.exchange(0),
                 swap = g_cp_swap_ns.exchange(0), all = (double)ns;
    log_info("profile: GPU thread: %.0f%% idle (no commands), %.0f%% waiting on the game (WAIT_REG_MEM), %.0f%% draws, "
             "%.0f%% frame ends (present), %.0f%% the rest (commands, resolves, textures)",
             100 * idle / all, 100 * wait / all, 100 * draw / all, 100 * swap / all,
             std::max(0.0, 100 * (all - idle - wait - draw - swap) / all));
}

// the command processor's thread: follows the ring buffer's write pointer
void command_processor() {
    int idle = 0;
    for (;;) {
        cp_profile_report();
        const uint32_t wptr = g_r32(MMIO + CP_RB_WPTR * 4) & (g_rb_size - 1);
        if (wptr == g_rptr) {
            const auto i0 = std::chrono::steady_clock::now();
            struct IdleMark { std::chrono::steady_clock::time_point t; ~IdleMark() { g_cp_idle_ns += ns_since(t); } } idle_mark{i0};
            // (yielding for a while before sleeping: a sleep is a timer tick
            // on Windows, and the game waits on the GPU every frame)
            if (++idle < 2000) std::this_thread::yield();
            else std::this_thread::sleep_for(std::chrono::microseconds(200));
            continue;
        }
        idle = 0;
        if (trace_irq()) log_info("CP batch %x..%x", g_rptr, wptr);
        while (g_rptr != wptr) {
            const uint32_t end = wptr > g_rptr ? wptr : g_rb_size;
            // a packet that runs past the ring's end continues at its start:
            // it is run from a straight copy
            const uint32_t h = g_r32(g_rb_base + g_rptr * 4), type = h >> 30;
            const uint32_t len = (type == 1) ? 3 : (type == 2 || h == 0 || h == 0xCDCDCDCD) ? 1 : ((h >> 16) & 0x3FFF) + 2;
            uint32_t n;
            if (g_rptr + len > g_rb_size) {
                static const uint32_t straight = guest_alloc(0x10008 * 4, 0x1000, true);
                for (uint32_t i = 0; i < len; i++) g_w32(straight + i * 4, g_r32(g_rb_base + ((g_rptr + i) & (g_rb_size - 1)) * 4));
                if (trace_irq())
                    log_info("CP: packet %08x at %x runs past the end (%u words, wptr %x): %08x %08x %08x", h, g_rptr, len, wptr,
                             g_r32(straight + 4), g_r32(straight + 8), g_r32(straight + 12));
                n = packet(straight, len);
            } else {
                n = packet(g_rb_base + g_rptr * 4, end - g_rptr);
            }
            // (a packet never takes the CP past the write pointer: one that
            // would is cut there, or the CP would go round the whole ring
            // again, running stale buffers)
            const uint32_t left = (wptr - g_rptr) & (g_rb_size - 1);
            if (n > left) {
                static int warned = 0;
                if (warned++ < 8) log_info("CP: packet %08x at %x runs past the write pointer %x (%u words, %u left)", h, g_rptr, wptr, n, left);
                n = left;
            }
            g_rptr = (g_rptr + n) & (g_rb_size - 1);
        }
        if (g_rptr_writeback) g_w32(gva(g_rptr_writeback), g_rptr);
    }
}

// vertical blanks at 60 Hz, as interrupts (source 0) on processor 2
void interrupt_thread() {
    g_irq_ctx = thread_attach_host("GPU interrupts", 2);
    auto next = std::chrono::steady_clock::now();
    for (;;) {
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
        dispatch_interrupt(0, 2);
    }
}

// Registers the CPU reads that the GPU sets: fixed values, as the hardware
// reports them (the EDRAM's timing, the display's position and size), and
// the vertical blank as the pending interrupt.
void preset_registers() {
    g_w32(MMIO + 0x0F00 * 4, 0x08100748);                 // RB_EDRAM_TIMING
    g_w32(MMIO + 0x0F01 * 4, 0x0000200E);                 // RB_BC_CONTROL
    g_w32(MMIO + 0x194C * 4, 0x000002D0);                 // D1MODE_V_COUNTER
    g_w32(MMIO + 0x1951 * 4, 1);                          // interrupt status: vertical blank
    g_w32(MMIO + 0x1961 * 4, 0x050002D0);                 // D1MODE_VIEWPORT_SIZE: 1280x720
}

void start() {
    if (g_started.exchange(true)) return;
    preset_registers();
    soft::init(g_base);
    d3d::init(g_base);
    std::thread(command_processor).detach();
    // the stall report: no frame for 20 seconds (a hang, or a very long load)
    // logs every thread's state and the command processor's, once a stall
    std::thread([] {
        uint64_t last = 0;
        int still = 0, ticks = 0;
        bool reported = false;
        // (VEGAS_REPORT=N: the threads' report every N seconds too, stall or not)
        const int every = getenv("VEGAS_REPORT") ? std::max(5, atoi(getenv("VEGAS_REPORT"))) / 5 : 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            if (every && ++ticks % every == 0) {
                log_info("report at frame %llu; GPU ring read %x write %x", (unsigned long long)g_frames.load(), g_rptr,
                         g_r32(MMIO + CP_RB_WPTR * 4));
                threads_report();
            }
            const uint64_t f = g_frames.load();
            if (f != last) { last = f; still = 0; reported = false; continue; }
            if (f == 0 || reported || ++still < 4) continue;
            reported = true;
            log_info("stall: no frame for 20 s at frame %llu; GPU ring read %x write %x", (unsigned long long)f, g_rptr,
                     g_r32(MMIO + CP_RB_WPTR * 4));
            threads_report();
        }
    }).detach();
    // (the callback runs guest code: on a host stack inside the guest space)
    const uint32_t stack = host_stack_alloc(HOST_THREAD_STACK);
    std::thread([stack] { host_run_on_stack(g_base + stack, HOST_THREAD_STACK, [](void*) { interrupt_thread(); }, nullptr); })
        .detach();
}
}  // namespace

// the gamma ramp as 1024 values per channel for a 10-bit input (PWL: the
// 10-bit front buffer's ramp; else the 256-entry table), and its version
uint32_t gpu_gamma_ramp(bool pwl, float* out_rgb1024x4) {
    for (uint32_t i = 0; i < 1024; i++)
        for (int c = 0; c < 3; c++) {
            float v;
            if (pwl) {
                const uint32_t e = g_lutpwl[i >> 3][c], base = e & 0xFFFF, delta = e >> 16;
                v = ((float)base + (float)((i & 7) * delta) / 8.0f) / (64.0f * 1023.0f);
            } else {
                const uint32_t e = g_lut256[(i * 255 + 511) / 1023];
                v = (float)((e >> (20 - 10 * c)) & 0x3FF) / 1023.0f;
            }
            out_rgb1024x4[i * 4 + c] = v < 0 ? 0 : v > 1 ? 1 : v;
        }
    for (uint32_t i = 0; i < 1024; i++) out_rgb1024x4[i * 4 + 3] = 1.0f;
    return g_lut_gen.load();
}
uint32_t gpu_gamma_generation() { return g_lut_gen.load(); }


// ------------------------------------------------------------ ring buffer --
// VdInitializeRingBuffer(Base (physical), SizeLog2): SizeLog2 counts
// quadwords (2^(SizeLog2+3) bytes), as Xenia reads it. (Read as bytes, the
// ring came out an eighth of its size: the write pointer wrapped at the
// wrong place, and the CP ran stale words as packets.)
KERNEL_FUNC(VdInitializeRingBuffer) {
    g_rb_base = gva(ctx.r3.u32);
    g_rb_size = 1u << (ctx.r4.u32 + 1);
    g_rptr = 0;
    log_info("GPU: ring buffer at %08x, %u dwords", g_rb_base, g_rb_size);
    start();
}
// VdEnableRingBufferRPtrWriteBack(Address, BlockSizeLog2)
KERNEL_FUNC(VdEnableRingBufferRPtrWriteBack) { g_rptr_writeback = ctx.r3.u32; }
// VdSetGraphicsInterruptCallback(Callback, Data)
KERNEL_FUNC(VdSetGraphicsInterruptCallback) {
    g_callback_data = ctx.r4.u32;
    g_callback = ctx.r3.u32;
}
KERNEL_FUNC(VdInitializeEngines) { ctx.r3.u64 = 1; }
KERNEL_FUNC(VdShutdownEngines) {}
// VdGetSystemCommandBuffer(*Buffer, *Id)
KERNEL_FUNC(VdGetSystemCommandBuffer) {
    g_w32(ctx.r3.u32, 0xBEEF0000);
    g_w32(ctx.r4.u32, 0xBEEF0001);
}
KERNEL_FUNC(VdSetSystemCommandBufferGpuIdentifierAddress) {}
KERNEL_FUNC(VdCallGraphicsNotificationRoutines) { ctx.r3.u64 = 0; }
KERNEL_FUNC(VdEnableDisableClockGating) {}
KERNEL_FUNC(VdIsHSIOTrainingSucceeded) { ctx.r3.u64 = 1; }
KERNEL_FUNC(VdRetrainEDRAM) { ctx.r3.u64 = 0; }
KERNEL_FUNC(VdRetrainEDRAMWorker) { ctx.r3.u64 = 0; }

// ---------------------------------------------------------------- display --
// VdSwap(*Buffer (64 dwords in the ring), *FetchConstant, ..., *FrontBuffer, *ColorFormat, ...):
// writes the swap packet the command processor sees as the frame's end
KERNEL_FUNC(VdSwap) {
    const uint32_t b = ctx.r3.u32;
    if (ctx.r4.u32)                                            // (the front buffer, for the software renderer)
        for (int i = 0; i < 6; i++) g_frontbuffer[i] = g_r32(ctx.r4.u32 + i * 4);
    g_w32(b, 0xC0000000u | (62u << 16) | (PM4_XE_SWAP << 8));   // (type 3, 63 dwords)
    g_w32(b + 4, 0x53574150);                                  // 'SWAP'
    for (int i = 2; i < 64; i++) g_w32(b + i * 4, 0x80000000);  // (type-2 NOPs)
    ctx.r3.u64 = 0;
}
// VdGetCurrentDisplayInformation(*X_DISPLAY_INFO): 1280x720, 60 Hz
KERNEL_FUNC(VdGetCurrentDisplayInformation) {
    const uint32_t d = ctx.r3.u32;
    memset(g_base + d, 0, 0x58);
    g_w16(d + 0x00, 1280);
    g_w16(d + 0x02, 720);
    g_w16(d + 0x3C, 1280);
    g_w16(d + 0x3E, 720);
    const float hz = 60.0f;
    uint32_t bits;
    memcpy(&bits, &hz, 4);
    g_w32(d + 0x40, bits);
    g_w16(d + 0x4A, 1280);
}
// VdQueryVideoMode(*XVIDEO_MODE): as XGetVideoMode
KERNEL_FUNC(VdQueryVideoMode) {
    const uint32_t m = ctx.r3.u32;
    memset(g_base + m, 0, 0x30);
    g_w32(m + 0, 1280);
    g_w32(m + 4, 720);
    g_w32(m + 12, 1);
    g_w32(m + 16, 1);
    const float hz = 60.0f;
    uint32_t bits;
    memcpy(&bits, &hz, 4);
    g_w32(m + 20, bits);
    g_w32(m + 24, 1);
}
KERNEL_FUNC(VdQueryVideoFlags) { ctx.r3.u64 = 0x7; }           // widescreen, HD
KERNEL_FUNC(VdSetDisplayMode) { ctx.r3.u64 = 0; }
// VdGetCurrentDisplayGamma(*Type, *Power)
KERNEL_FUNC(VdGetCurrentDisplayGamma) {
    g_w32(ctx.r3.u32, 2);
    const float p = 2.22222233f;
    uint32_t bits;
    memcpy(&bits, &p, 4);
    g_w32(ctx.r4.u32, bits);
}
// VdInitializeScalerCommandBuffer(..., *Dest (the ninth, on the stack)): NOPs; their count
KERNEL_FUNC(VdInitializeScalerCommandBuffer) {
    const uint32_t dest = g_r32(ctx.r1.u32 + 0x54);
    for (uint32_t i = 0; i < 0x1CC / 4; i++) g_w32(dest + i * 4, 0x80000000);
    ctx.r3.u64 = 0x1CC / 4;
}
// VdPersistDisplay(Unknown, *Result)
KERNEL_FUNC(VdPersistDisplay) {
    if (ctx.r4.u32) g_w32(ctx.r4.u32, 0);
    ctx.r3.u64 = 1;
}

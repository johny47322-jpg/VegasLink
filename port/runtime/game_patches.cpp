// game_patches.cpp - changes to the game's own functions (title update 1: each checked against the
// code it expects before it acts, and the original kept otherwise).
#include <atomic>
#include <cstdint>
#include <cstdlib>

#include "ppc_recomp_shared.h"
#include "runtime.h"

// --- occlusion queries answered at once ---
// sub_823BAF20 is D3D's IDirect3DQuery9::GetData for the 360's queries. For an occlusion query (type 9)
// it returns S_FALSE (1) until the GPU's fence has passed the query, and the game calls it in a loop
// until then. Here the GPU is the command processor and the renderer on one thread, so the game's
// thread spun - at 100% of a core - until the renderer had drawn everything submitted before the
// query: game and renderer took turns instead of running side by side, and frames dropped in busy
// scenes. The answer never depends on the wait: the command processor reports a fixed 1000 samples
// passed for every query (gpu.cpp, EVENT_WRITE_ZPD), and GetData's not-ready path has already written
// "visible" (1) to the result. So a not-ready occlusion query is reported done, with that.
// VEGAS_WAIT_QUERIES=1 keeps the old wait.
extern "C" PPC_FUNC(__imp__sub_823BAF20);
namespace {
bool getdata_is_expected() {
    // (the function as title update 1 has it: mflr r12; bl __savegprlr; stwu r1,-208(r1); mr r11,r3;
    // ... lwz r10,4(r11) - the query's type; ... cmpwi cr6,r10,9)
    static const int ok = [] {
        const uint32_t a = 0x823BAF20;
        return g_r32(a) == 0x7D8802A6 && g_r32(a + 8) == 0x9421FF30 && g_r32(a + 12) == 0x7C6B1B78 &&
               g_r32(a + 28) == 0x814B0004 && g_r32(a + 36) == 0x2F0A0009 && !getenv("VEGAS_WAIT_QUERIES");
    }();
    return ok;
}
std::atomic<uint64_t> g_early{0};
}  // namespace

PPC_FUNC(sub_823BAF20) {
    const uint32_t query = ctx.r3.u32;
    const bool occlusion = getdata_is_expected() && query && g_r32(query + 4) == 9;
    __imp__sub_823BAF20(ctx, base);
    if (occlusion && ctx.r3.u32 == 1) {      // (S_FALSE: not done yet - "visible" already in the result)
        ctx.r3.u64 = 0;                      // (S_OK)
        const uint64_t n = ++g_early;
        if (n == 1 || n % 100000 == 0) log_info("occlusion queries answered without waiting for the renderer: %llu", (unsigned long long)n);
    }
}


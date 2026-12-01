// Allocation: best fit among the freed ranges (coalesced with their
// neighbours when freed), else from the untouched end. (The first version
// reused a freed block only for a request of exactly its size; loading a
// mission ran the virtual heap out.)
void log_guest_stack();
#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "runtime.h"

namespace {
struct Heap {
    uint32_t lo, hi, next;
    uint32_t touched;                               // (above this, memory was never used: already zero)
    std::map<uint32_t, uint32_t> blocks;            // address -> size (in use)
    std::map<uint32_t, uint32_t> free_at;           // address -> size (free ranges, coalesced)
    std::multimap<uint32_t, uint32_t> free_by_size; // size -> address (the same ranges)
};
std::mutex mu;
Heap virt{0x40000000u, 0x7F000000u,   // (to the GPU registers' page at 0x7FC80000; the 360's
                                       // virtual space runs to 0x7FFFFFFF)
          0x40000000u, 0x40000000u, {}, {}, {}};
Heap phys{0xA0000000u, 0xC0000000u, 0xA0000000u, 0xA0000000u, {}, {}, {}};

void free_insert(Heap& h, uint32_t a, uint32_t size) {
    h.free_at[a] = size;
    h.free_by_size.emplace(size, a);
}
void free_erase(Heap& h, uint32_t a, uint32_t size) {
    h.free_at.erase(a);
    auto r = h.free_by_size.equal_range(size);
    for (auto i = r.first; i != r.second; ++i)
        if (i->second == a) { h.free_by_size.erase(i); break; }
}
}  // namespace

uint32_t guest_alloc(uint32_t size, uint32_t align, bool physical) {
    std::lock_guard<std::mutex> lk(mu);
    Heap& h = physical ? phys : virt;
    if (!size) size = 1;
    size = (size + 15) & ~15u;
    if (align < 16) align = 16;
    // the smallest free range that holds it, aligned
    for (auto it = h.free_by_size.lower_bound(size); it != h.free_by_size.end(); ++it) {
        const uint32_t fa = it->second, fs = it->first;
        const uint32_t a = (fa + align - 1) & ~(align - 1);
        if ((uint64_t)a + size > (uint64_t)fa + fs) continue;
        free_erase(h, fa, fs);
        if (a > fa) free_insert(h, fa, a - fa);                         // (the alignment's gap)
        if (a + size < fa + fs) free_insert(h, a + size, fa + fs - (a + size));
        h.blocks[a] = size;
        memset(g_base + a, 0, size);
        return a;
    }
    const uint32_t a = (h.next + align - 1) & ~(align - 1);
    if ((uint64_t)a + size > h.hi) {
        log_info("out of guest memory (%s heap): %u bytes (%zu blocks in use, %zu free ranges)", physical ? "physical" : "virtual",
                 size, h.blocks.size(), h.free_at.size());
        log_guest_stack();
        return 0;
    }
    if (a > h.next) free_insert(h, h.next, a - h.next);
    h.next = a + size;
    h.blocks[a] = size;
    if (a < h.touched) memset(g_base + a, 0, std::min(size, h.touched - a));
    h.touched = std::max(h.touched, a + size);
    return a;
}

void guest_free(uint32_t addr) {
    std::lock_guard<std::mutex> lk(mu);
    for (Heap* hp : {&virt, &phys}) {
        Heap& h = *hp;
        auto it = h.blocks.find(addr);
        if (it == h.blocks.end()) continue;
        uint32_t a = it->first, size = it->second;
        h.blocks.erase(it);
        // coalesce with the free ranges either side
        auto next = h.free_at.find(a + size);
        if (next != h.free_at.end()) {
            const uint32_t ns = next->second;
            free_erase(h, a + size, ns);
            size += ns;
        }
        auto prev = h.free_at.lower_bound(a);
        if (prev != h.free_at.begin()) {
            --prev;
            if (prev->first + prev->second == a) {
                const uint32_t pa = prev->first, ps = prev->second;
                free_erase(h, pa, ps);
                a = pa;
                size += ps;
            }
        }
        if (a + size == h.next) h.next = a;               // (the end: back to the untouched space)
        else free_insert(h, a, size);
        return;
    }
}

bool guest_block_containing(uint32_t addr, uint32_t& start, uint32_t& size) {
    std::lock_guard<std::mutex> lk(mu);
    for (Heap* h : {&virt, &phys}) {
        auto it = h->blocks.upper_bound(addr);
        if (it == h->blocks.begin()) continue;
        --it;
        if (addr < it->first + it->second) { start = it->first; size = it->second; return true; }
    }
    return false;
}

uint32_t guest_alloc_size(uint32_t addr) {
    std::lock_guard<std::mutex> lk(mu);
    for (Heap* h : {&virt, &phys}) {
        auto it = h->blocks.find(addr);
        if (it != h->blocks.end()) return it->second;
    }
    return 0;
}

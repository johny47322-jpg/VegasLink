// texture_test.cpp - checks on xenos_texture: the tiled layout is a
// permutation (every texel of a surface gets its own place), tiles of 4-byte
// and larger texels are 32x32 texels, the swaps, and the fetch constant's
// fields.
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

#include "../xenos_texture.h"

static int failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAILED: %s (line %d)\n", #c, __LINE__); failed++; } } while (0)

int main() {
    using namespace xenos;
    // every texel of a 64x96 surface (pitch 64) lands on its own block-aligned place inside it
    for (uint32_t bytes : {1u, 2u, 4u, 8u, 16u}) {
        std::set<uint32_t> seen;
        bool aligned = true, inside = true;
        for (uint32_t y = 0; y < 96; y++)
            for (uint32_t x = 0; x < 64; x++) {
                const uint32_t o = tiled_offset_2d(x, y, 64, bytes);
                seen.insert(o);
                aligned &= o % bytes == 0;
                inside &= o < 64 * 96 * bytes;
            }
        CHECK(seen.size() == 64 * 96);
        CHECK(aligned);
        CHECK(inside || bytes == 1);    // (8-bit surfaces' tiles reach further: their heights are padded more)
        if (bytes < 4) continue;
        // a 32x32 tile is one contiguous block of memory (of 4 KB and more; smaller texels interleave)
        std::set<uint32_t> tile;
        for (uint32_t y = 32; y < 64; y++)
            for (uint32_t x = 32; x < 64; x++) tile.insert(tiled_offset_2d(x, y, 64, bytes) / (32 * 32 * bytes));
        CHECK(tile.size() == 1);
    }
    CHECK(tiled_offset_2d(0, 0, 32, 4) == 0);
    // swaps
    CHECK(swap_endian(0x11223344, 0) == 0x11223344);
    CHECK(swap_endian(0x11223344, 1) == 0x22114433);
    CHECK(swap_endian(0x11223344, 2) == 0x44332211);
    CHECK(swap_endian(0x11223344, 3) == 0x33441122);
    // a fetch constant: 2D, 640x480 DXT1, tiled, pitch 640, at 0x1A000000, 8-in-16
    uint32_t fc[6] = {};
    fc[0] = (20u << 22) | (1u << 31);
    fc[1] = 0x1A000000 | (1u << 6) | k_DXT1;
    fc[2] = (639) | (479u << 13);
    fc[3] = 0x688 << 1;
    fc[5] = 1u << 9;
    const TextureInfo t = decode_fetch_constant(fc);
    CHECK(t.format == k_DXT1);
    CHECK(t.width == 640 && t.height == 480);
    CHECK(t.pitch == 640);
    CHECK(t.tiled);
    CHECK(t.endian == 1);
    CHECK(t.base_address == 0x1A000000);
    CHECK(t.dimension == Dimension::D2);
    CHECK(t.swizzle == 0x688);
    // a linear 2x1 8_8_8_8 texture, big-endian in memory, 8-in-32: comes out as the dwords' values
    TextureInfo lin;
    lin.format = k_8_8_8_8;
    lin.endian = 2;
    lin.pitch = 32;
    const uint8_t mem[8] = {0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44};
    std::vector<uint8_t> out = untile_level(mem, lin, 2, 1);
    uint32_t v0, v1;
    memcpy(&v0, out.data(), 4);
    memcpy(&v1, out.data() + 4, 4);
    CHECK(v0 == 0xAABBCCDD && v1 == 0x11223344);
    printf(failed ? "%d failed\n" : "all passed\n", failed);
    return failed ? 1 : 0;
}

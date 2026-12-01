// xenos_texture.h - the 360 GPU's textures as the game's data holds them:
// the texture fetch constant (where a texture is and what it is), the tiled
// layout, and conversion into what a PC GPU takes (phase 3).
//
// A texture on the 360 is in physical memory, big-endian in 16- or 32-bit
// units (the fetch constant says which), and usually tiled: 32x32-texel
// blocks, texels within a block reordered for the cache. The renderer reads
// it from guest memory, untiles and swaps it, and uploads it, re-reading when
// the game writes over it.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace xenos {

// the texture formats (the GPU's numbering; vertex fetches use the same list)
enum TextureFormat : uint32_t {
    k_8 = 2, k_1_5_5_5 = 3, k_5_6_5 = 4, k_6_5_5 = 5, k_8_8_8_8 = 6, k_2_10_10_10 = 7, k_8_A = 8, k_8_B = 9,
    k_8_8 = 10, k_8_8_8_8_A = 14, k_4_4_4_4 = 15, k_10_11_11 = 16, k_11_11_10 = 17, k_DXT1 = 18, k_DXT2_3 = 19,
    k_DXT4_5 = 20, k_24_8 = 22, k_24_8_FLOAT = 23, k_16 = 24, k_16_16 = 25, k_16_16_16_16 = 26, k_16_EXPAND = 27,
    k_16_16_EXPAND = 28, k_16_16_16_16_EXPAND = 29, k_16_FLOAT = 30,
    k_16_16_FLOAT = 31, k_16_16_16_16_FLOAT = 32, k_32 = 33, k_32_32 = 34, k_32_32_32_32 = 35, k_32_FLOAT = 36,
    k_32_32_FLOAT = 37, k_32_32_32_32_FLOAT = 38, k_DXN = 49, k_DXT3A = 58, k_DXT5A = 59, k_CTX1 = 60,
};

enum class Dimension : uint32_t { D1 = 0, D2 = 1, D3 = 2, Cube = 3 };

// what a texture fetch constant (6 dwords, GPU registers 0x4800 + 6n) says
struct TextureInfo {
    uint32_t base_address = 0;   // physical, bytes
    uint32_t mip_address = 0;    // physical, bytes (0: no mips)
    TextureFormat format = k_8_8_8_8;
    uint32_t endian = 0;         // 0 none, 1 8-in-16, 2 8-in-32, 3 16-in-32
    Dimension dimension = Dimension::D2;
    uint32_t width = 1, height = 1, depth = 1;
    uint32_t pitch = 0;          // texels a row (a multiple of 32)
    bool tiled = false;
    bool packed_mips = false;
    uint32_t swizzle = 0x688;    // 3 bits a component: 0-3 a channel, 4 zero, 5 one (0x688: xyzw)
    uint32_t mip_min = 0, mip_max = 0;
    uint32_t sign[4] = {};       // per component: 0 unsigned, 1 signed, 2 unsigned biased, 3 gamma
    uint32_t clamp[3] = {};      // per axis: the address mode
    uint32_t mag_filter = 0, min_filter = 0, mip_filter = 0, aniso = 0;
};
TextureInfo decode_fetch_constant(const uint32_t fc[6]);

// the format's block (1x1 for uncompressed formats, 4x4 for the DXT family) and its bytes
struct FormatBlock {
    uint32_t width, height, bytes;
};
FormatBlock format_block(TextureFormat f);

// The byte offset of block (X, Y) in a tiled 2D surface Pitch blocks wide
// with Bytes a block (the 360's tiling: the formula its SDK's
// XGAddress2DTiledOffset computes).
uint32_t tiled_offset_2d(uint32_t x, uint32_t y, uint32_t pitch, uint32_t bytes);

// One 2D level (or one cube face, or one slice) as linear blocks, rows
// tightly packed: untiled (if tiled) and swapped to little-endian. Src is the
// level's first byte in guest memory (the GPU's view: from its physical
// address), Width and Height in texels.
std::vector<uint8_t> untile_level(const uint8_t* src, const TextureInfo& t, uint32_t width, uint32_t height);

// a 32-bit value as the GPU reads it in Endian mode, from memory that holds it big-endian
uint32_t swap_endian(uint32_t v, uint32_t endian);

// Where a 2D texture's levels are: the base and each mip level the fetch
// constant has (from its mip address, as the 360 lays them out - Xenia's
// texture_util is the reference): the address of the level's surface, its row
// length in blocks, the level's first block in it (small levels are packed
// together into one tile), and its size in texels.
struct Level {
    uint32_t address = 0, pitch_blocks = 0, x0 = 0, y0 = 0, width = 1, height = 1;
};
std::vector<Level> level_layout(const TextureInfo& t);
// a level as linear blocks, rows tightly packed, untiled and swapped (Src: guest physical memory's start)
std::vector<uint8_t> untile_at(const uint8_t* src, const TextureInfo& t, const Level& l);

}  // namespace xenos

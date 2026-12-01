// xenos_texture.cpp - texture fetch constants, tiling, untiling (see xenos_texture.h).
#include "xenos_texture.h"

#include <algorithm>
#include <cstring>

namespace xenos {

TextureInfo decode_fetch_constant(const uint32_t fc[6]) {
    TextureInfo t;
    // dword 0: type, the four signs, the three clamps, signed_rf_mode, dim_tbd, pitch (texels / 32), tiled
    for (int i = 0; i < 4; i++) t.sign[i] = (fc[0] >> (2 + 2 * i)) & 3;
    for (int i = 0; i < 3; i++) t.clamp[i] = (fc[0] >> (10 + 3 * i)) & 7;
    t.pitch = ((fc[0] >> 22) & 0x1FF) * 32;
    t.tiled = (fc[0] >> 31) & 1;
    // dword 1: format, endianness, request size, stacked, clamp policy, base address (4 KB units)
    t.format = (TextureFormat)(fc[1] & 0x3F);
    t.endian = (fc[1] >> 6) & 3;
    t.base_address = fc[1] & 0xFFFFF000u;
    // dword 5: border colour, ..., dimension, packed mips, mip address
    t.dimension = (Dimension)((fc[5] >> 9) & 3);
    t.packed_mips = (fc[5] >> 11) & 1;
    t.mip_address = fc[5] & 0xFFFFF000u;
    // dword 2: the size (each one less than the real one), by dimension
    switch (t.dimension) {
        case Dimension::D1:
            t.width = (fc[2] & 0xFFFFFF) + 1;
            break;
        case Dimension::D2:
            t.width = (fc[2] & 0x1FFF) + 1;
            t.height = ((fc[2] >> 13) & 0x1FFF) + 1;
            break;
        case Dimension::D3:
            t.width = (fc[2] & 0x7FF) + 1;
            t.height = ((fc[2] >> 11) & 0x7FF) + 1;
            t.depth = ((fc[2] >> 22) & 0x3FF) + 1;
            break;
        case Dimension::Cube:
            t.width = (fc[2] & 0x1FFF) + 1;
            t.height = ((fc[2] >> 13) & 0x1FFF) + 1;
            t.depth = ((fc[2] >> 26) & 0x3F) + 1;
            break;
    }
    // dword 3: num_format, swizzle, exp_adjust, the filters, aniso
    t.swizzle = (fc[3] >> 1) & 0xFFF;
    t.mag_filter = (fc[3] >> 19) & 3;
    t.min_filter = (fc[3] >> 21) & 3;
    t.mip_filter = (fc[3] >> 23) & 3;
    t.aniso = (fc[3] >> 25) & 7;
    // dword 4: volume filters, the mip range
    t.mip_min = (fc[4] >> 2) & 0xF;
    t.mip_max = (fc[4] >> 6) & 0xF;
    return t;
}

FormatBlock format_block(TextureFormat f) {
    switch (f) {
        case k_DXT1: case k_DXT5A: case k_CTX1: case k_DXT3A:
            return {4, 4, 8};
        case k_DXT2_3: case k_DXT4_5: case k_DXN:
            return {4, 4, 16};
        case k_8: case k_8_A: case k_8_B:
            return {1, 1, 1};
        case k_1_5_5_5: case k_5_6_5: case k_6_5_5: case k_8_8: case k_4_4_4_4: case k_16: case k_16_FLOAT:
        case k_16_EXPAND:
            return {1, 1, 2};
        case k_16_16_16_16: case k_16_16_16_16_FLOAT: case k_16_16_16_16_EXPAND: case k_32_32:
        case k_32_32_FLOAT:
            return {1, 1, 8};
        case k_32_32_32_32: case k_32_32_32_32_FLOAT:
            return {1, 1, 16};
        default:
            return {1, 1, 4};
    }
}

uint32_t tiled_offset_2d(uint32_t x, uint32_t y, uint32_t pitch, uint32_t bytes) {
    const uint32_t aligned = (pitch + 31) & ~31u;
    // log2 of the bytes a block (1, 2, 4, 8, 16 -> 0..4)
    const uint32_t log_bpp = (bytes >> 2) + ((bytes >> 1) >> (bytes >> 2));
    const uint32_t macro = ((x >> 5) + (y >> 5) * (aligned >> 5)) << (log_bpp + 7);
    const uint32_t micro = ((x & 7) + ((y & 6) << 2)) << log_bpp;
    const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 8) << (3 + log_bpp)) + ((y & 1) << 4);
    return (((offset & ~511u) << 3) + ((offset & 448) << 2) + (offset & 63) + ((y & 16) << 7) +
            (((((y & 8) >> 2) + (x >> 3)) & 3) << 6));
}

uint32_t swap_endian(uint32_t v, uint32_t endian) {
    switch (endian) {
        case 1: return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
        case 2: return __builtin_bswap32(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

std::vector<uint8_t> untile_level(const uint8_t* src, const TextureInfo& t, uint32_t width, uint32_t height) {
    const FormatBlock b = format_block(t.format);
    const uint32_t bw = (width + b.width - 1) / b.width, bh = (height + b.height - 1) / b.height;
    // the surface's row length in blocks: the fetch constant's pitch, at least the width, whole tiles
    uint32_t pitch = t.pitch / b.width;
    if (pitch < bw) pitch = bw;
    if (t.tiled) pitch = (pitch + 31) & ~31u;
    std::vector<uint8_t> out((size_t)bw * bh * b.bytes);
    for (uint32_t y = 0; y < bh; y++) {
        for (uint32_t x = 0; x < bw; x++) {
            const uint32_t from = t.tiled ? tiled_offset_2d(x, y, pitch, b.bytes) : (y * pitch + x) * b.bytes;
            uint8_t* to = out.data() + ((size_t)y * bw + x) * b.bytes;
            if (b.bytes == 1) { *to = src[from ^ (t.endian == 2 ? 3 : t.endian == 3 ? 2 : t.endian)]; continue; }
            if (b.bytes == 2) {
                // (16-bit texels: a dword holds two, so the swap moves them between neighbours)
                const uint32_t dw = from & ~3u;
                uint32_t v;
                memcpy(&v, src + dw, 4);
                v = swap_endian(v, t.endian);
                const uint16_t h = (uint16_t)(v >> (8 * (from & 2)));
                memcpy(to, &h, 2);
                continue;
            }
            for (uint32_t k = 0; k < b.bytes; k += 4) {
                uint32_t v;
                memcpy(&v, src + from + k, 4);
                v = swap_endian(v, t.endian);
                memcpy(to + k, &v, 4);
            }
        }
    }
    return out;
}


namespace {
uint32_t log2_ceil(uint32_t v) { uint32_t r = 0; while ((1u << r) < v) r++; return r; }
uint32_t log2_floor(uint32_t v) { uint32_t r = 0; while (v >> (r + 1)) r++; return r; }
uint32_t next_pow2(uint32_t v) { return 1u << log2_ceil(v); }
uint32_t align_up(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
}  // namespace

// (Xenia's GetPackedMipOffset, 2D: where level Mip sits in the packed tail,
// in blocks, or false if it isn't packed)
bool packed_mip_offset(uint32_t width, uint32_t height, const FormatBlock& b, uint32_t mip, uint32_t& x, uint32_t& y) {
    const uint32_t lw = log2_ceil(width), lh = log2_ceil(height), ls = lw < lh ? lw : lh;
    x = y = 0;
    if (ls > 4 + mip) return false;
    const uint32_t base = ls > 4 ? ls - 4 : 0, pm = mip - base;
    if (pm < 3) {
        if (lw > lh) y = 16 >> pm;
        else x = 16 >> pm;
    } else {
        if (lw > lh) x = (1u << (lw - base)) >> (pm - 2);
        else y = (1u << (lh - base)) >> (pm - 2);
    }
    x /= b.width;
    y /= b.height;
    return true;
}

std::vector<Level> level_layout(const TextureInfo& t) {
    std::vector<Level> out;
    const FormatBlock b = format_block(t.format);
    const uint32_t w = t.width, h = t.height;
    const uint32_t packed = t.packed_mips ? (log2_ceil(w < h ? w : h) > 4 ? log2_ceil(w < h ? w : h) - 4 : 0) : 0xFFFFFFFFu;
    // the base: at the base address, the fetch constant's pitch (packed into its tail if small)
    {
        Level l{t.base_address, 0, 0, 0, w, h};
        l.pitch_blocks = t.pitch / b.width;
        const uint32_t bw = (w + b.width - 1) / b.width;
        if (l.pitch_blocks < bw) l.pitch_blocks = bw;
        if (t.tiled) l.pitch_blocks = align_up(l.pitch_blocks, 32);
        if (packed == 0) packed_mip_offset(w, h, b, 0, l.x0, l.y0);
        out.push_back(l);
    }
    if (!(t.mip_address & 0x1FFFF000u)) return out;
    uint32_t max_level = t.mip_max;
    const uint32_t size_max = log2_floor(w > h ? w : h);
    if (max_level > size_max) max_level = size_max;
    if (max_level == 0) return out;
    // the levels after the base: each laid out as a level of the texture with
    // its size rounded up to powers of two, rows of whole 32-block tiles, each
    // level 4 KB aligned; from the packed level on, all in that level's tail
    uint32_t offset = 0;
    const uint32_t first_stored = packed == 0 ? 0 : 1;
    std::vector<uint32_t> level_offset(16, 0), level_pitch(16, 0);
    const uint32_t last_stored = packed < max_level ? packed : max_level;
    for (uint32_t s = first_stored; s <= last_stored; s++) {
        const uint32_t pw = std::max(next_pow2(w) >> s, 1u), ph = std::max(next_pow2(h) >> s, 1u);
        uint32_t pitch_blocks = align_up((pw + b.width - 1) / b.width, 32);
        uint32_t pitch_bytes = pitch_blocks * b.bytes;
        if (!t.tiled) { pitch_bytes = align_up(pitch_bytes, 256); pitch_blocks = pitch_bytes / b.bytes; }
        const uint32_t rows = align_up((ph + b.height - 1) / b.height, 32);
        level_offset[s] = offset;
        level_pitch[s] = pitch_blocks;
        offset += align_up(pitch_bytes * rows, 4096);
    }
    for (uint32_t lv = 1; lv <= max_level; lv++) {
        const uint32_t s = lv >= packed ? packed : lv;
        Level l{(t.mip_address & 0xFFFFF000u) + level_offset[s], level_pitch[s], 0, 0, std::max(w >> lv, 1u), std::max(h >> lv, 1u)};
        if (lv >= packed) packed_mip_offset(w, h, b, lv, l.x0, l.y0);
        out.push_back(l);
    }
    return out;
}

std::vector<uint8_t> untile_at(const uint8_t* src, const TextureInfo& t, const Level& l) {
    const FormatBlock b = format_block(t.format);
    const uint32_t bw = (l.width + b.width - 1) / b.width, bh = (l.height + b.height - 1) / b.height;
    std::vector<uint8_t> out((size_t)bw * bh * b.bytes);
    for (uint32_t y = 0; y < bh; y++) {
        for (uint32_t x = 0; x < bw; x++) {
            const uint32_t X = x + l.x0, Y = y + l.y0;
            const uint32_t from = t.tiled ? tiled_offset_2d(X, Y, l.pitch_blocks, b.bytes) : (Y * l.pitch_blocks + X) * b.bytes;
            uint8_t* to = out.data() + ((size_t)y * bw + x) * b.bytes;
            if (b.bytes == 1) { *to = src[from ^ (t.endian == 2 ? 3 : t.endian == 3 ? 2 : t.endian)]; continue; }
            if (b.bytes == 2) {
                const uint32_t dw = from & ~3u;
                uint32_t v;
                memcpy(&v, src + dw, 4);
                v = swap_endian(v, t.endian);
                const uint16_t hh = (uint16_t)(v >> (8 * (from & 2)));
                memcpy(to, &hh, 2);
                continue;
            }
            for (uint32_t k = 0; k < b.bytes; k += 4) {
                uint32_t v;
                memcpy(&v, src + from + k, 4);
                v = swap_endian(v, t.endian);
                memcpy(to + k, &v, 4);
            }
        }
    }
    return out;
}

}  // namespace xenos

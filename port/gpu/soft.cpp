// soft.cpp - the software renderer (see soft.h).
//
// Registers used (GPU register indices; the D3D library writes them as PM4
// type-0 packets): RB_SURFACE_INFO 0x2000 (pitch, MSAA), RB_COLOR_INFO
// 0x2001/0x2003-5 (EDRAM base in tiles, format), RB_DEPTH_INFO 0x2002,
// PA_SC_WINDOW_OFFSET 0x2080, PA_SC_WINDOW_SCISSOR_TL/BR 0x2081-2,
// VGT_INDX_OFFSET 0x2102, RB_COLOR_MASK 0x2104, RB_ALPHA_REF 0x210E,
// PA_CL_VPORT_{X,Y,Z}{SCALE,OFFSET} 0x210F-0x2114, RB_DEPTHCONTROL 0x2200,
// RB_BLENDCONTROL0 0x2201, RB_COLORCONTROL 0x2202, PA_CL_VTE_CNTL 0x2206,
// RB_MODECONTROL 0x2208, RB_COPY_CONTROL/DEST_BASE/DEST_PITCH/DEST_INFO
// 0x2318-0x231B, RB_DEPTH_CLEAR 0x231D, RB_COLOR_CLEAR(_LO) 0x231E-F, the
// float constants 0x4000 (vertex 0-255, pixel 256-511), the fetch constants
// 0x4800, the bool constants 0x4900 and loop constants 0x4908.
#include "soft.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <atomic>
#include <deque>
#include <functional>
#include <thread>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "d3d11.h"
#include "present.h"
#include "xenos_interp.h"
#include "xenos_texture.h"

namespace soft {
namespace {

uint8_t* g_guest;
uint8_t* phys() { return g_guest + 0xA0000000u; }
std::vector<uint8_t> g_edram(2048 * 5120);
std::mutex g_lock;
std::unordered_map<uint64_t, std::unique_ptr<xenos::Interpreter>> g_shaders;
const xenos::Interpreter* g_vs = nullptr;     // (the drawing thread's: the job's shaders)
const xenos::Interpreter* g_ps = nullptr;
const xenos::Interpreter* g_load_vs = nullptr;   // (the command processor's: the last loaded)
const xenos::Interpreter* g_load_ps = nullptr;
uint64_t g_draws = 0;

float as_float(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}
uint32_t swap32(uint32_t v, uint32_t endian) { return xenos::swap_endian(v, endian); }

// Copies of the textures a draw could sample, taken when the draw was
// queued (the game goes on changing them while the drawing thread is behind):
// reads in those ranges come from the copies.
struct Snapshot {
    uint32_t base;
    std::vector<uint8_t> bytes;
};
thread_local const std::vector<Snapshot>* t_snaps = nullptr;
uint64_t g_frame_now = 0;   // (the frame the command processor is in)

uint32_t rd32(uint32_t physical, uint32_t endian) {
    physical &= 0x1FFFFFFF;
    uint32_t v;
    if (t_snaps)
        for (const Snapshot& s : *t_snaps)
            if (physical >= s.base && physical + 4 <= s.base + s.bytes.size()) {
                memcpy(&v, s.bytes.data() + (physical - s.base), 4);
                return swap32(v, endian);
            }
    memcpy(&v, phys() + physical, 4);
    return swap32(v, endian);
}
void wr32(uint32_t physical, uint32_t v, uint32_t endian) {
    v = swap32(v, endian);
    memcpy(phys() + (physical & 0x1FFFFFFF), &v, 4);
}

// ------------------------------------------------------------- EDRAM --
// 2048 tiles of 5120 bytes: 80x16 samples of 32 bits (40x16 of 64 bits)
bool is64(uint32_t color_format) { return color_format == 5 || color_format == 7 || color_format == 12 || color_format == 15; }

uint32_t edram_at(uint32_t base_tile, uint32_t pitch, uint32_t x, uint32_t y, bool wide) {
    const uint32_t tw = wide ? 40 : 80;
    const uint32_t per_row = (pitch + tw - 1) / tw;
    const uint32_t tile = (base_tile + (y / 16) * per_row + x / tw) % 2048;
    return tile * 5120 + ((y % 16) * tw + (x % tw)) * (wide ? 8 : 4);
}

float half_to_float(uint32_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v = e == 0 ? std::ldexp((float)m, -24) : e == 31 ? (m ? NAN : INFINITY) : std::ldexp((float)(m | 0x400), (int)e - 25);
    return s ? -v : v;
}
uint32_t float_to_half(float f) {
    uint32_t x;
    memcpy(&x, &f, 4);
    const uint32_t s = (x >> 16) & 0x8000;
    int e = (int)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t m = (x >> 13) & 0x3FF;
    if (e <= 0) return s;
    if (e >= 31) return s | 0x7C00;
    return s | (e << 10) | m;
}
uint8_t unorm8(float v) { return (uint8_t)std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f); }

// a render target sample to and from its format (x in the low bits)
void color_store(uint32_t fmt, uint8_t* p, const float* c) {
    switch (fmt) {
        case 0: case 1: {
            float g[4];
            for (int i = 0; i < 4; i++) g[i] = (fmt == 1 && i < 3) ? std::pow(std::clamp(c[i], 0.0f, 1.0f), 1.0f / 2.2f) : c[i];
            const uint32_t v = unorm8(g[0]) | unorm8(g[1]) << 8 | unorm8(g[2]) << 16 | (uint32_t)unorm8(g[3]) << 24;
            memcpy(p, &v, 4);
            break;
        }
        case 2: case 3: case 10: {
            auto u10 = [](float x) { return (uint32_t)std::lround(std::clamp(x, 0.0f, 1.0f) * 1023.0f); };
            const uint32_t v = u10(c[0]) | u10(c[1]) << 10 | u10(c[2]) << 20 | (uint32_t)std::lround(std::clamp(c[3], 0.0f, 1.0f) * 3.0f) << 30;
            memcpy(p, &v, 4);
            break;
        }
        case 6: {
            const uint32_t v = float_to_half(c[0]) | float_to_half(c[1]) << 16;
            memcpy(p, &v, 4);
            break;
        }
        case 7: case 12: {
            const uint32_t v[2] = {float_to_half(c[0]) | float_to_half(c[1]) << 16, float_to_half(c[2]) | float_to_half(c[3]) << 16};
            memcpy(p, v, 8);
            break;
        }
        case 14: memcpy(p, c, 4); break;
        case 15: memcpy(p, c, 8); break;
        default: {
            const uint32_t v = unorm8(c[0]) | unorm8(c[1]) << 8 | unorm8(c[2]) << 16 | (uint32_t)unorm8(c[3]) << 24;
            memcpy(p, &v, 4);
            break;
        }
    }
}
void color_load(uint32_t fmt, const uint8_t* p, float* c) {
    uint32_t v[2];
    memcpy(v, p, is64(fmt) ? 8 : 4);
    switch (fmt) {
        case 0: case 1:
            for (int i = 0; i < 4; i++) c[i] = ((v[0] >> (8 * i)) & 0xFF) / 255.0f;
            if (fmt == 1) for (int i = 0; i < 3; i++) c[i] = std::pow(c[i], 2.2f);
            break;
        case 2: case 3: case 10:
            for (int i = 0; i < 3; i++) c[i] = ((v[0] >> (10 * i)) & 0x3FF) / 1023.0f;
            c[3] = (v[0] >> 30) / 3.0f;
            break;
        case 6: c[0] = half_to_float(v[0] & 0xFFFF); c[1] = half_to_float(v[0] >> 16); c[2] = 0; c[3] = 1; break;
        case 7: case 12:
            c[0] = half_to_float(v[0] & 0xFFFF); c[1] = half_to_float(v[0] >> 16);
            c[2] = half_to_float(v[1] & 0xFFFF); c[3] = half_to_float(v[1] >> 16);
            break;
        case 14: c[0] = as_float(v[0]); c[1] = c[2] = 0; c[3] = 1; break;
        case 15: c[0] = as_float(v[0]); c[1] = as_float(v[1]); c[2] = 0; c[3] = 1; break;
        default: for (int i = 0; i < 4; i++) c[i] = ((v[0] >> (8 * i)) & 0xFF) / 255.0f; break;
    }
}

// ----------------------------------------------------------- textures --
void decode_dxt_color(const uint8_t* b, int px, int py, float* out, bool dxt1) {
    uint16_t c0, c1;
    memcpy(&c0, b, 2);
    memcpy(&c1, b + 2, 2);
    uint32_t bits;
    memcpy(&bits, b + 4, 4);
    auto rgb = [](uint16_t c, float* o) {
        o[0] = ((c >> 11) & 31) / 31.0f;
        o[1] = ((c >> 5) & 63) / 63.0f;
        o[2] = (c & 31) / 31.0f;
    };
    float a[3], bb[3];
    rgb(c0, a);
    rgb(c1, bb);
    const uint32_t code = (bits >> (2 * (py * 4 + px))) & 3;
    out[3] = 1.0f;
    for (int i = 0; i < 3; i++) {
        if (c0 > c1 || !dxt1) {
            out[i] = code == 0 ? a[i] : code == 1 ? bb[i] : code == 2 ? (2 * a[i] + bb[i]) / 3 : (a[i] + 2 * bb[i]) / 3;
        } else {
            out[i] = code == 0 ? a[i] : code == 1 ? bb[i] : code == 2 ? (a[i] + bb[i]) / 2 : 0.0f;
            if (code == 3) out[3] = 0.0f;
        }
    }
}
float decode_dxt5_alpha(const uint8_t* b, int px, int py) {
    const float a0 = b[0] / 255.0f, a1 = b[1] / 255.0f;
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    const uint32_t code = (bits >> (3 * (py * 4 + px))) & 7;
    if (code == 0) return a0;
    if (code == 1) return a1;
    if (b[0] > b[1]) return ((8 - code) * a0 + (code - 1) * a1) / 7.0f;
    if (code == 6) return 0.0f;
    if (code == 7) return 1.0f;
    return ((6 - code) * a0 + (code - 1) * a1) / 5.0f;
}

// one texel of level 0 (wrapped or clamped by the caller), RGBA as the format's x, y, z, w
void texel(const xenos::TextureInfo& t, int x, int y, float* out) {
    const xenos::FormatBlock fb = xenos::format_block(t.format);
    const uint32_t bx = x / fb.width, by = y / fb.height;
    uint32_t pitch = t.pitch / fb.width;
    const uint32_t bw = (t.width + fb.width - 1) / fb.width;
    if (pitch < bw) pitch = bw;
    if (t.tiled) pitch = (pitch + 31) & ~31u;
    const uint32_t off = t.tiled ? xenos::tiled_offset_2d(bx, by, pitch, fb.bytes) : (by * pitch + bx) * fb.bytes;
    const uint32_t a = t.base_address + off;
    // the block's bytes as the GPU sees them (swapped)
    uint8_t blk[16];
    for (uint32_t k = 0; k < std::max(fb.bytes, 4u); k += 4) {
        const uint32_t v = rd32((a & ~3u) + k, t.endian);
        memcpy(blk + k, &v, 4);
    }
    const uint8_t* p = blk + (fb.bytes < 4 ? (a & 3) : 0);
    uint32_t v;
    memcpy(&v, p, 4);
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    switch (t.format) {
        case xenos::k_8: case xenos::k_8_A: case xenos::k_8_B: out[0] = p[0] / 255.0f; break;
        case xenos::k_8_8: out[0] = p[0] / 255.0f; out[1] = p[1] / 255.0f; break;
        case xenos::k_5_6_5: {
            const uint16_t h = (uint16_t)v;
            out[0] = (h & 31) / 31.0f; out[1] = ((h >> 5) & 63) / 63.0f; out[2] = ((h >> 11) & 31) / 31.0f;
            break;
        }
        case xenos::k_1_5_5_5: {
            const uint16_t h = (uint16_t)v;
            out[0] = (h & 31) / 31.0f; out[1] = ((h >> 5) & 31) / 31.0f; out[2] = ((h >> 10) & 31) / 31.0f; out[3] = (h >> 15) & 1;
            break;
        }
        case xenos::k_4_4_4_4: {
            const uint16_t h = (uint16_t)v;
            for (int i = 0; i < 4; i++) out[i] = ((h >> (4 * i)) & 15) / 15.0f;
            break;
        }
        case xenos::k_8_8_8_8: case xenos::k_8_8_8_8_A:
            for (int i = 0; i < 4; i++) out[i] = ((v >> (8 * i)) & 0xFF) / 255.0f;
            break;
        case xenos::k_2_10_10_10:
            for (int i = 0; i < 3; i++) out[i] = ((v >> (10 * i)) & 0x3FF) / 1023.0f;
            out[3] = (v >> 30) / 3.0f;
            break;
        case xenos::k_16: out[0] = (v & 0xFFFF) / 65535.0f; break;
        case xenos::k_16_16: out[0] = (v & 0xFFFF) / 65535.0f; out[1] = (v >> 16) / 65535.0f; break;
        case xenos::k_16_FLOAT: out[0] = half_to_float(v & 0xFFFF); break;
        case xenos::k_16_16_FLOAT: out[0] = half_to_float(v & 0xFFFF); out[1] = half_to_float(v >> 16); break;
        // (the _EXPAND formats hold halves, as Xenia reads them)
        case xenos::k_16_EXPAND: out[0] = half_to_float(v & 0xFFFF); break;
        case xenos::k_16_16_EXPAND: out[0] = half_to_float(v & 0xFFFF); out[1] = half_to_float(v >> 16); break;
        case xenos::k_16_16_16_16: {
            uint32_t w2;
            memcpy(&w2, p + 4, 4);
            out[0] = (v & 0xFFFF) / 65535.0f; out[1] = (v >> 16) / 65535.0f;
            out[2] = (w2 & 0xFFFF) / 65535.0f; out[3] = (w2 >> 16) / 65535.0f;
            break;
        }
        case xenos::k_16_16_16_16_EXPAND:
        case xenos::k_16_16_16_16_FLOAT: {
            uint32_t w2;
            memcpy(&w2, p + 4, 4);
            out[0] = half_to_float(v & 0xFFFF); out[1] = half_to_float(v >> 16);
            out[2] = half_to_float(w2 & 0xFFFF); out[3] = half_to_float(w2 >> 16);
            break;
        }
        case xenos::k_32_FLOAT: out[0] = as_float(v); break;
        case xenos::k_24_8: case xenos::k_24_8_FLOAT:   // (a resolved depth buffer: depth as this renderer keeps it)
            out[0] = (v >> 8) / 16777215.0f;
            out[1] = (v & 0xFF) / 255.0f;
            break;
        case xenos::k_DXT1: decode_dxt_color(p, x & 3, y & 3, out, true); break;
        case xenos::k_DXT2_3: {
            decode_dxt_color(p + 8, x & 3, y & 3, out, false);
            const int i = (y & 3) * 4 + (x & 3);
            out[3] = ((p[i / 2] >> (4 * (i & 1))) & 15) / 15.0f;
            break;
        }
        case xenos::k_DXT4_5:
            decode_dxt_color(p + 8, x & 3, y & 3, out, false);
            out[3] = decode_dxt5_alpha(p, x & 3, y & 3);
            break;
        case xenos::k_DXT5A: out[0] = out[1] = out[2] = out[3] = decode_dxt5_alpha(p, x & 3, y & 3); break;
        case xenos::k_DXN:
            out[0] = decode_dxt5_alpha(p, x & 3, y & 3);
            out[1] = decode_dxt5_alpha(p + 8, x & 3, y & 3);
            break;
        default: {                                           // (unknown: magenta)
            static bool seen[64];
            if (!seen[t.format & 63]) {
                seen[t.format & 63] = true;
                fprintf(stderr, "[vegaslink] soft GPU: texture format %u not decoded\n", t.format);
            }
            out[0] = 1; out[1] = 0; out[2] = 1;
            break;
        }
    }
}

int address(int i, int n, uint32_t mode) {
    switch (mode) {
        case 0: i %= n; return i < 0 ? i + n : i;                          // wrap
        case 1: { const int m = 2 * n; i %= m; if (i < 0) i += m; return i < n ? i : m - 1 - i; }   // mirror
        default: return std::clamp(i, 0, n - 1);                           // clamp
    }
}

void sample(const uint32_t* regs, uint32_t fc, uint32_t dim, const float* coord, float, float* out) {
    const xenos::TextureInfo t = xenos::decode_fetch_constant(regs + 0x4800 + fc * 6);
    if (dim != 1 || t.width == 0) {                    // (2D only for now: others give the coordinates' colour)
        out[0] = out[1] = out[2] = 0.5f;
        out[3] = 1;
        return;
    }
    const float u = coord[0] * t.width - 0.5f, v = coord[1] * t.height - 0.5f;
    const bool linear = t.mag_filter == 1 || t.min_filter == 1;
    if (!linear) {
        texel(t, address((int)std::floor(u + 0.5f), t.width, t.clamp[0]), address((int)std::floor(v + 0.5f), t.height, t.clamp[1]), out);
        return;
    }
    const int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
    const float fx = u - x0, fy = v - y0;
    float c[4][4];
    for (int k = 0; k < 4; k++)
        texel(t, address(x0 + (k & 1), t.width, t.clamp[0]), address(y0 + (k >> 1), t.height, t.clamp[1]), c[k]);
    for (int i = 0; i < 4; i++)
        out[i] = (c[0][i] * (1 - fx) + c[1][i] * fx) * (1 - fy) + (c[2][i] * (1 - fx) + c[3][i] * fx) * fy;
}

// -------------------------------------------------------- the pipeline --
struct Vertex {
    float x, y, z, inv_w;       // screen position, 1/w for perspective
    float interp[16][4];
};

xenos::ShaderEnv env_for(const uint32_t* regs, bool pixel, std::vector<float>& consts) {
    consts.resize(256 * 4);
    for (int i = 0; i < 256 * 4; i++) consts[i] = as_float(regs[0x4000 + (pixel ? 1024 : 0) + i]);
    xenos::ShaderEnv e;
    e.consts = consts.data();
    e.bools = regs + 0x4900;
    e.loops = regs + 0x4908;
    e.fetch = regs + 0x4800;
    e.physical = phys();
    e.read32 = [](uint32_t a) { return rd32(a, 0); };   // (through the draw's copies)
    e.sample = [regs](uint32_t fc, uint32_t dim, const float* c, float bias, float* out) { sample(regs, fc, dim, c, bias, out); };
    return e;
}

Vertex shade_vertex(const uint32_t* regs, const xenos::ShaderEnv& env, uint32_t index) {
    xenos::ShaderState s;
    s.r[0][0] = (float)index;
    g_vs->run(s, env);
    Vertex v{};
    float x = s.pos[0], y = s.pos[1], z = s.pos[2], w = s.pos[3];
    const uint32_t vte = regs[0x2206];
    if (!(vte & (1u << 8))) { x /= w; y /= w; }         // (VTX_XY_FMT 0: divide by w)
    if (!(vte & (1u << 9))) z /= w;
    if (vte & 1) x *= as_float(regs[0x210F]);
    if (vte & 2) x += as_float(regs[0x2110]);
    if (vte & 4) y *= as_float(regs[0x2111]);
    if (vte & 8) y += as_float(regs[0x2112]);
    if (vte & 16) z *= as_float(regs[0x2113]);
    if (vte & 32) z += as_float(regs[0x2114]);
    v.x = x;
    v.y = y;
    v.z = z;
    v.inv_w = (vte & (1u << 10)) ? 1.0f / w : 1.0f;
    memcpy(v.interp, s.interp, sizeof v.interp);
    return v;
}

bool depth_pass(uint32_t func, float z, float stored) {
    switch (func) {
        case 0: return false;
        case 1: return z < stored;
        case 2: return z == stored;
        case 3: return z <= stored;
        case 4: return z > stored;
        case 5: return z != stored;
        case 6: return z >= stored;
        default: return true;
    }
}

float blend_factor(uint32_t f, const float* src, const float* dst, int i, const uint32_t* regs) {
    const float sa = src[3], da = dst[3];
    const float cc[4] = {as_float(regs[0x2105]), as_float(regs[0x2106]), as_float(regs[0x2107]), as_float(regs[0x2108])};
    switch (f) {
        case 0: return 0;
        case 1: return 1;
        case 4: return src[i];
        case 5: return 1 - src[i];
        case 6: return sa;
        case 7: return 1 - sa;
        case 8: return dst[i];
        case 9: return 1 - dst[i];
        case 10: return da;
        case 11: return 1 - da;
        case 12: return cc[i];
        case 13: return 1 - cc[i];
        case 14: return cc[3];
        case 15: return 1 - cc[3];
        case 16: return i == 3 ? 1.0f : std::min(sa, 1 - da);
        default: return 1;
    }
}
float combine(uint32_t fn, float s, float d) {
    switch (fn) {
        case 0: return s + d;
        case 1: return s - d;
        case 2: return std::min(s, d);
        case 3: return std::max(s, d);
        case 4: return d - s;
        default: return s + d;
    }
}

struct Target {
    uint32_t pitch, msaa, color_base[4], color_format[4], depth_base, depth_format;
    bool color_on[4];
};
Target target(const uint32_t* regs) {
    Target t{};
    t.pitch = regs[0x2000] & 0x3FFF;
    t.msaa = (regs[0x2000] >> 16) & 3;
    const uint32_t info[4] = {regs[0x2001], regs[0x2003], regs[0x2004], regs[0x2005]};
    for (int i = 0; i < 4; i++) {
        t.color_base[i] = info[i] & 0xFFF;
        t.color_format[i] = (info[i] >> 16) & 0xF;
        t.color_on[i] = ((regs[0x2104] >> (4 * i)) & 0xF) != 0;
    }
    t.depth_base = regs[0x2002] & 0xFFF;
    t.depth_format = (regs[0x2002] >> 16) & 1;
    return t;
}

// the samples a pixel's sample 0 is at, for the MSAA mode (samples are what the EDRAM holds)
void sample_xy(uint32_t msaa, int x, int y, int& sx, int& sy) {
    sx = msaa == 2 ? 2 * x : x;
    sy = msaa >= 1 ? 2 * y : y;
}

// a pixel: its shader once, then each of its samples (1, 2 or 4: what the EDRAM holds) tested and written
void shade_pixel(const uint32_t* regs, const Target& rt, const xenos::ShaderEnv& penv, int x, int y, float z,
                 const float (*in)[4]) {
    const uint32_t dc = regs[0x2200];
    const bool z_enable = (dc >> 1) & 1, z_write = (dc >> 2) & 1;
    const uint32_t pitch_s = rt.msaa == 2 ? rt.pitch * 2 : rt.pitch;
    int sxs[4], sys[4], ns = 0;
    if (rt.msaa == 0) { sxs[0] = x; sys[0] = y; ns = 1; }
    else if (rt.msaa == 1) { for (int j = 0; j < 2; j++) { sxs[ns] = x; sys[ns] = 2 * y + j; ns++; } }
    else { for (int j = 0; j < 2; j++) for (int i = 0; i < 2; i++) { sxs[ns] = 2 * x + i; sys[ns] = 2 * y + j; ns++; } }
    const float zc = std::clamp(z, 0.0f, 1.0f);
    // the stencil (the depth word's low byte): RB_DEPTHCONTROL's stencil
    // enable (0), function (8-10) and its fail / depth-pass / depth-fail
    // operations (11-13, 14-16, 17-19); RB_STENCILREFMASK 0x210D: reference,
    // mask, write mask
    const bool s_enable = dc & 1;
    const uint32_t srm = regs[0x210D], s_ref = srm & 0xFF, s_mask = (srm >> 8) & 0xFF, s_wmask = (srm >> 16) & 0xFF;
    auto s_op = [&](uint32_t op, uint32_t v) -> uint32_t {
        switch (op & 7) {
            case 0: return v;
            case 1: return 0;
            case 2: return s_ref;
            case 3: return v < 255 ? v + 1 : 255;
            case 4: return v > 0 ? v - 1 : 0;
            case 5: return ~v & 0xFF;
            case 6: return (v + 1) & 0xFF;
            default: return (v - 1) & 0xFF;
        }
    };
    auto s_write = [&](int k, uint32_t op) {
        uint8_t* p = &g_edram[edram_at(rt.depth_base, pitch_s, sxs[k], sys[k], false)];
        uint32_t stored;
        memcpy(&stored, p, 4);
        const uint32_t v = stored & 0xFF, nv = (v & ~s_wmask) | (s_op(op, v) & s_wmask);
        stored = (stored & ~0xFFu) | nv;
        memcpy(p, &stored, 4);
    };
    bool any = false, pass[4];
    for (int k = 0; k < ns; k++) {
        uint32_t stored;
        memcpy(&stored, &g_edram[edram_at(rt.depth_base, pitch_s, sxs[k], sys[k], false)], 4);
        const bool s_pass = !s_enable || depth_pass((dc >> 8) & 7, (float)(s_ref & s_mask), (float)(stored & s_mask));
        const bool z_pass = !z_enable || depth_pass((dc >> 4) & 7, zc, (stored >> 8) / 16777215.0f);
        pass[k] = s_pass && z_pass;
        if (s_enable && !pass[k]) s_write(k, !s_pass ? dc >> 11 : dc >> 17);
        any |= pass[k];
    }
    if (!any) return;
    const uint32_t mode = regs[0x2208] & 7;
    xenos::ShaderState s;
    if (mode != 5) {                                    // (5: depth only)
        if (!g_ps) return;
        for (int i = 0; i < 16; i++) memcpy(s.r[i], in[i], 16);
        g_ps->run(s, penv);
        if (s.killed) return;
        const uint32_t cc = regs[0x2202];               // alpha test
        if ((cc >> 3) & 1 && !depth_pass(cc & 7, s.color[0][3], as_float(regs[0x210E]))) return;
        if (s.wrote_depth) z = s.depth;
    }
    const uint32_t bc = regs[0x2201];
    for (int k = 0; k < ns; k++) {
        if (!pass[k]) continue;
        if (mode != 5) {
            for (int t = 0; t < 4; t++) {
                if (!rt.color_on[t]) continue;
                const bool wide = is64(rt.color_format[t]);
                uint8_t* p = &g_edram[edram_at(rt.color_base[t], pitch_s, sxs[k], sys[k], wide)];
                float dst[4];
                color_load(rt.color_format[t], p, dst);
                float out[4];
                const float* src = s.color[t];
                for (int i = 0; i < 4; i++) {
                    const bool alpha = i == 3;
                    const uint32_t sf = alpha ? (bc >> 16) & 31 : bc & 31, df = alpha ? (bc >> 24) & 31 : (bc >> 8) & 31;
                    const uint32_t fn = alpha ? (bc >> 21) & 7 : (bc >> 5) & 7;
                    out[i] = combine(fn, src[i] * blend_factor(sf, src, dst, i, regs), dst[i] * blend_factor(df, src, dst, i, regs));
                }
                const uint32_t mask = (regs[0x2104] >> (4 * t)) & 0xF;
                for (int i = 0; i < 4; i++)
                    if (!(mask & (1u << i))) out[i] = dst[i];
                color_store(rt.color_format[t], p, out);
            }
        }
        if (z_enable && z_write) {
            uint8_t* p = &g_edram[edram_at(rt.depth_base, pitch_s, sxs[k], sys[k], false)];
            uint32_t stored;
            memcpy(&stored, p, 4);
            const uint32_t v = (uint32_t)std::lround(std::clamp(z, 0.0f, 1.0f) * 16777215.0f) << 8 | (stored & 0xFF);
            memcpy(p, &v, 4);
        }
        if (s_enable) s_write(k, dc >> 14);
    }
}

// A rectangle list's fourth corner: opposite the corner where the other two
// meet at a right angle (the three come in any order).
void fourth_corner(const Vertex& a, const Vertex& b, const Vertex& c, float& x, float& y) {
    const Vertex* v[3] = {&a, &b, &c};
    int best = 0;
    float best_dot = 1e30f;
    for (int i = 0; i < 3; i++) {
        const Vertex &p = *v[i], &q = *v[(i + 1) % 3], &r = *v[(i + 2) % 3];
        const float dot = std::fabs((q.x - p.x) * (r.x - p.x) + (q.y - p.y) * (r.y - p.y));
        if (dot < best_dot) { best_dot = dot; best = i; }
    }
    const Vertex &p = *v[best], &q = *v[(best + 1) % 3], &r = *v[(best + 2) % 3];
    x = q.x + r.x - p.x;
    y = q.y + r.y - p.y;
}

// ---------------------------------------------------------------- threads --
// Large triangles are shaded in bands of rows on every core: pixels of one
// triangle never overlap, so the bands write disjoint EDRAM; a triangle is
// finished before the next starts (draw order is kept). VEGAS_SOFT_THREADS
// sets the count (1: no pool).
class Pool {
public:
    Pool() {
        unsigned n = std::thread::hardware_concurrency();
        if (const char* e = getenv("VEGAS_SOFT_THREADS")) n = (unsigned)atoi(e);
        m_n = std::max(1u, std::min(n, 64u));
        for (unsigned i = 1; i < m_n; i++) std::thread([this] { worker(); }).detach();
    }
    unsigned size() const { return m_n; }
    // fn(band) for band 0..bands-1, on the pool and this thread; returns when all are done
    void run(int bands, const std::function<void(int)>& fn) {
        if (m_n == 1 || bands <= 1) {
            for (int b = 0; b < bands; b++) fn(b);
            return;
        }
        const auto* snaps = t_snaps;
        {
            std::lock_guard<std::mutex> lk(m_lock);
            m_fn = &fn;
            m_snaps = snaps;
            m_next = 0;
            m_bands = bands;
            m_left = bands;
            m_gen++;
        }
        m_cv.notify_all();
        work();
        std::unique_lock<std::mutex> lk(m_lock);
        m_done.wait(lk, [this] { return m_left == 0; });
        m_fn = nullptr;
    }

private:
    void work() {
        for (;;) {
            int b;
            const std::function<void(int)>* fn;
            {
                std::lock_guard<std::mutex> lk(m_lock);
                if (!m_fn || m_next >= m_bands) return;
                b = m_next++;
                fn = m_fn;
                t_snaps = m_snaps;          // (this run's draw: a worker can go from one run straight into the next)
            }
            (*fn)(b);
            std::lock_guard<std::mutex> lk(m_lock);
            if (--m_left == 0) m_done.notify_all();
        }
    }
    void worker() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m_lock);
                m_cv.wait(lk, [&] { return m_gen != seen; });
                seen = m_gen;
            }
            work();
        }
    }
    unsigned m_n = 1;
    std::mutex m_lock;
    std::condition_variable m_cv, m_done;
    const std::function<void(int)>* m_fn = nullptr;
    const std::vector<Snapshot>* m_snaps = nullptr;
    int m_next = 0, m_bands = 0, m_left = 0;
    uint64_t m_gen = 0;
};
Pool& pool() {
    static Pool p;
    return p;
}

// a triangle (or, for rectangle lists, the rectangle its three corners span)
void raster(const uint32_t* regs, const Target& rt, const xenos::ShaderEnv& penv, const Vertex& a, const Vertex& b,
            const Vertex& c, bool rect) {
    const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (area == 0 || !std::isfinite(area)) return;
    // the scissor (and the surface)
    const uint32_t tl = regs[0x2081], br = regs[0x2082];
    int x0 = (int)(tl & 0x7FFF), y0 = (int)((tl >> 16) & 0x7FFF);
    int x1 = (int)(br & 0x7FFF), y1 = (int)((br >> 16) & 0x7FFF);
    if (x1 <= x0 || y1 <= y0) { x0 = 0; y0 = 0; x1 = (int)rt.pitch; y1 = 2048; }
    else if (!(tl >> 31)) {                             // (the window offset moves the scissor too, unless disabled)
        auto s15 = [](uint32_t v) { return (int)(v << 17) >> 17; };
        const int ox = s15(regs[0x2080] & 0x7FFF), oy = s15((regs[0x2080] >> 16) & 0x7FFF);
        x0 += ox; x1 += ox; y0 += oy; y1 += oy;
    }
    x0 = std::max(x0, 0); y0 = std::max(y0, 0);
    x1 = std::min(x1, (int)rt.pitch);
    float minx = std::min({a.x, b.x, c.x}), maxx = std::max({a.x, b.x, c.x});
    float miny = std::min({a.y, b.y, c.y}), maxy = std::max({a.y, b.y, c.y});
    if (rect) {
        float d1x, d1y;
        fourth_corner(a, b, c, d1x, d1y);
        minx = std::min(minx, d1x); maxx = std::max(maxx, d1x);
        miny = std::min(miny, d1y); maxy = std::max(maxy, d1y);
    }
    // pixel centres: at .0 (Direct3D's convention, PA_SU_VTX_CNTL's pix_center 0) or .5
    const float center = (regs[0x2302] & 1) ? 0.5f : 0.0f;
    const int px0 = std::max(x0, (int)std::floor(minx - center)), px1 = std::min(x1, (int)std::ceil(maxx - center) + 1);
    const int py0 = std::max(y0, (int)std::floor(miny - center)), py1 = std::min(y1, (int)std::ceil(maxy - center) + 1);
    auto rows = [&](int ya, int yb) {
    float in[16][4];
    for (int y = ya; y < yb; y++) {
        for (int x = px0; x < px1; x++) {
            const float fx = x + center, fy = y + center;
            // barycentrics (for a rectangle, the plane through the three corners extends over all of it)
            const float w1 = ((fx - a.x) * (c.y - a.y) - (fy - a.y) * (c.x - a.x)) / area;
            const float w2 = ((b.x - a.x) * (fy - a.y) - (b.y - a.y) * (fx - a.x)) / area;
            const float w0 = 1 - w1 - w2;
            if (!rect && (w0 < 0 || w1 < 0 || w2 < 0)) continue;
            if (rect && (fx < minx || fx >= maxx || fy < miny || fy >= maxy)) continue;
            const float iw = w0 * a.inv_w + w1 * b.inv_w + w2 * c.inv_w;
            const float pa = w0 * a.inv_w / iw, pb = w1 * b.inv_w / iw, pc = w2 * c.inv_w / iw;
            for (int k = 0; k < 16; k++)
                for (int i = 0; i < 4; i++) in[k][i] = pa * a.interp[k][i] + pb * b.interp[k][i] + pc * c.interp[k][i];
            const float z = w0 * a.z + w1 * b.z + w2 * c.z;
            shade_pixel(regs, rt, penv, x, y, z, in);
        }
    }
    };
    // (small ones here; large ones in bands of 8 rows on the pool)
    const int h = py1 - py0, w = px1 - px0;
    if (h <= 0 || w <= 0) return;
    if ((int64_t)w * h < 4096 || pool().size() == 1) {
        rows(py0, py1);
        return;
    }
    constexpr int BAND = 8;
    pool().run((h + BAND - 1) / BAND, [&](int b) { rows(py0 + b * BAND, std::min(py1, py0 + (b + 1) * BAND)); });
}

// a resolve: the EDRAM's rectangle (the draw's corners) into a texture in guest memory, and clears
void resolve(const uint32_t* regs, const std::vector<Vertex>& corners) {
    const Target rt = target(regs);
    const uint32_t cc = regs[0x2318];
    const uint32_t src = cc & 7;
    const uint32_t dest_base = regs[0x2319], dest_pitch = regs[0x231A] & 0x3FFF, dest_height = (regs[0x231A] >> 16) & 0x3FFF;
    const uint32_t info = regs[0x231B];
    const uint32_t endian = info & 7, dest_format = (info >> 7) & 0x3F;
    const bool swap_rb = (info >> 24) & 1;
    const uint32_t command = (cc >> 20) & 3;
    float minx = 1e9f, miny = 1e9f, maxx = -1e9f, maxy = -1e9f;
    for (const Vertex& v : corners) {
        minx = std::min(minx, v.x); maxx = std::max(maxx, v.x);
        miny = std::min(miny, v.y); maxy = std::max(maxy, v.y);
    }
    if (corners.size() == 3) {          // (the rectangle's fourth corner)
        float fx, fy;
        fourth_corner(corners[0], corners[1], corners[2], fx, fy);
        minx = std::min(minx, fx); maxx = std::max(maxx, fx);
        miny = std::min(miny, fy); maxy = std::max(maxy, fy);
    }
    // (corners at -0.5: the pixels whose centres are inside)
    const float center = (regs[0x2302] & 1) ? 0.5f : 0.0f;
    const int x0 = std::max(0, (int)std::ceil(minx - center)), y0 = std::max(0, (int)std::ceil(miny - center));
    const int x1 = std::min((int)rt.pitch, (int)std::ceil(maxx - center)), y1 = std::min(2048, (int)std::ceil(maxy - center));
    const uint32_t pitch_s = rt.msaa == 2 ? rt.pitch * 2 : rt.pitch;
    if (command != 3 && src == 4 && dest_base) {        // the depth buffer: its words as they are (24-bit depth, 8-bit stencil)
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                const uint32_t dx = x - x0, dy = y - y0;
                if (dx >= std::max(dest_pitch, 1u) || (dest_height && dy >= dest_height)) continue;
                int sx, sy;
                sample_xy(rt.msaa, x, y, sx, sy);
                uint32_t v;
                memcpy(&v, &g_edram[edram_at(rt.depth_base, pitch_s, sx, sy, false)], 4);
                wr32(dest_base + xenos::tiled_offset_2d(dx, dy, std::max(dest_pitch, 32u), 4), v, endian & 3);
            }
    }
    if (command != 3 && src < 4 && dest_base) {
        const uint32_t fmt = rt.color_format[src];
        const bool wide = is64(fmt);
        const xenos::FormatBlock fb = xenos::format_block((xenos::TextureFormat)dest_format);
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                const uint32_t dx = x - x0, dy = y - y0;
                if (dx >= std::max(dest_pitch, 1u) || (dest_height && dy >= dest_height)) continue;
                int sx, sy;
                sample_xy(rt.msaa, x, y, sx, sy);
                float c[4];
                color_load(fmt, &g_edram[edram_at(rt.color_base[src], pitch_s, sx, sy, wide)], c);
                if (swap_rb) std::swap(c[0], c[2]);
                const uint32_t off = xenos::tiled_offset_2d(dx, dy, std::max(dest_pitch, 32u), fb.bytes);
                switch (dest_format) {
                    case xenos::k_8_8_8_8: case xenos::k_8_8_8_8_A: {
                        const uint32_t v = unorm8(c[0]) | unorm8(c[1]) << 8 | unorm8(c[2]) << 16 | (uint32_t)unorm8(c[3]) << 24;
                        wr32(dest_base + off, v, endian & 3);
                        break;
                    }
                    case xenos::k_2_10_10_10: {
                        auto u10 = [](float v) { return (uint32_t)std::lround(std::clamp(v, 0.0f, 1.0f) * 1023.0f); };
                        wr32(dest_base + off, u10(c[0]) | u10(c[1]) << 10 | u10(c[2]) << 20 | (uint32_t)std::lround(std::clamp(c[3], 0.0f, 1.0f) * 3) << 30, endian & 3);
                        break;
                    }
                    case xenos::k_16_16_16_16_FLOAT:
                        wr32(dest_base + off, float_to_half(c[0]) | float_to_half(c[1]) << 16, endian & 3);
                        wr32(dest_base + off + 4, float_to_half(c[2]) | float_to_half(c[3]) << 16, endian & 3);
                        break;
                    case xenos::k_32_FLOAT: {
                        uint32_t v;
                        memcpy(&v, &c[0], 4);
                        wr32(dest_base + off, v, endian & 3);
                        break;
                    }
                    default: break;
                }
            }
        }
    }
    // clears
    if ((cc >> 8) & 1) {
        uint32_t clear[2] = {regs[0x231E], regs[0x231F]};
        for (int t = 0; t < 1; t++) {
            const bool wide = is64(rt.color_format[t]);
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) {
                    int sx, sy;
                    sample_xy(rt.msaa, x, y, sx, sy);
                    memcpy(&g_edram[edram_at(rt.color_base[t], pitch_s, sx, sy, wide)], clear, wide ? 8 : 4);
                }
        }
    }
    if ((cc >> 9) & 1) {
        const uint32_t clear = regs[0x231D];
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++) {
                int sx, sy;
                sample_xy(rt.msaa, x, y, sx, sy);
                memcpy(&g_edram[edram_at(rt.depth_base, pitch_s, sx, sy, false)], &clear, 4);
            }
    }
}

// ---------------------------------------------------------------- PNG --
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            table[i] = v;
        }
        init = true;
    }
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
void write_png(const std::string& path, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 4 + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgba.begin() + (size_t)y * w * 4, rgba.begin() + (size_t)(y + 1) * w * 4);
    }
    // zlib, stored (uncompressed) blocks
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (size_t i = 0; i < raw.size(); i += 65535) {
        const size_t n = std::min<size_t>(65535, raw.size() - i);
        z.push_back(i + n == raw.size() ? 1 : 0);
        z.push_back(n & 0xFF); z.push_back(n >> 8);
        z.push_back(~n & 0xFF); z.push_back((~n >> 8) & 0xFF);
        z.insert(z.end(), raw.begin() + i, raw.begin() + i + n);
    }
    const uint32_t adler = (b << 16) | a;
    for (int k = 3; k >= 0; k--) z.push_back((adler >> (8 * k)) & 0xFF);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    auto chunk = [&](const char* type, const std::vector<uint8_t>& data) {
        uint8_t len[4] = {(uint8_t)(data.size() >> 24), (uint8_t)(data.size() >> 16), (uint8_t)(data.size() >> 8), (uint8_t)data.size()};
        fwrite(len, 1, 4, f);
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), data.begin(), data.end());
        fwrite(td.data(), 1, td.size(), f);
        const uint32_t c = crc32(td.data(), td.size()) ^ 0xFFFFFFFFu;
        uint8_t cb[4] = {(uint8_t)(c >> 24), (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c};
        fwrite(cb, 1, 4, f);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ihdr = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                                 (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0};
    chunk("IHDR", ihdr);
    chunk("IDAT", z);
    chunk("IEND", {});
    fclose(f);
}

struct Job {
    std::vector<uint32_t> regs;          // (the registers as the draw saw them)
    const xenos::Interpreter* vs = nullptr;
    const xenos::Interpreter* ps = nullptr;
    uint32_t initiator = 0;
    std::vector<uint32_t> idx;
    bool is_swap = false;
    uint32_t fc[6] = {};
    uint64_t frame = 0;
    std::vector<Snapshot> snaps;
};

// the bytes of a texture's first level (whole tiles)
uint32_t texture_bytes(const xenos::TextureInfo& t) {
    const xenos::FormatBlock fb = xenos::format_block(t.format);
    uint32_t bw = (t.width + fb.width - 1) / fb.width, bh = (t.height + fb.height - 1) / fb.height;
    uint32_t pitch = std::max(t.pitch / fb.width, bw);
    if (t.tiled) { pitch = (pitch + 31) & ~31u; bh = (bh + 31) & ~31u; }
    return pitch * bh * fb.bytes * (fb.bytes == 1 ? 2 : 1);   // (8-bit tiles reach further)
}

void draw_job(Job& j) {
    const uint32_t* regs = j.regs.data();
    t_snaps = &j.snaps;
    g_vs = j.vs;
    g_ps = j.ps;
    g_draws++;
    const uint32_t prim = j.initiator & 0x3F, count = (uint32_t)j.idx.size();
    const std::vector<uint32_t>& idx = j.idx;
    std::vector<float> vconsts, pconsts;
    const xenos::ShaderEnv venv = env_for(regs, false, vconsts), penv = env_for(regs, true, pconsts);
    std::unordered_map<uint32_t, Vertex> cache;
    // PA_SC_WINDOW_OFFSET (15-bit signed x, y), applied to the positions when
    // PA_SU_SC_MODE_CNTL's vtx_window_offset_enable (bit 16) is on: screen to
    // EDRAM (predicated tiling draws each tile at the EDRAM's origin)
    auto s15 = [](uint32_t v) { return (int)(v << 17) >> 17; };
    const bool use_offset = (regs[0x2205] >> 16) & 1;
    const float wox = use_offset ? (float)s15(regs[0x2080] & 0x7FFF) : 0.0f;
    const float woy = use_offset ? (float)s15((regs[0x2080] >> 16) & 0x7FFF) : 0.0f;
    auto vtx = [&](uint32_t k) -> const Vertex& {
        auto it = cache.find(idx[k]);
        if (it != cache.end()) return it->second;
        Vertex v = shade_vertex(regs, venv, idx[k]);
        v.x += wox;
        v.y += woy;
        return cache.emplace(idx[k], v).first->second;
    };
    const uint32_t mode = regs[0x2208] & 7;
    {   // VEGAS_SOFT_TRACE_DRAWS=N: every draw of the first frame drawn from N on
        static const long from = getenv("VEGAS_SOFT_TRACE_DRAWS") ? atol(getenv("VEGAS_SOFT_TRACE_DRAWS")) : -1;
        static long traced_frame = -1;
        if (from >= 0 && (long)j.frame >= from && (traced_frame < 0 || traced_frame == (long)j.frame)) {
            traced_frame = (long)j.frame;
            float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
            for (uint32_t k = 0; k < count; k++) {
                const Vertex& v = vtx(k);
                mnx = std::min(mnx, v.x); mxx = std::max(mxx, v.x); mny = std::min(mny, v.y); mxy = std::max(mxy, v.y);
            }
            char tex[400] = "";
            int tl = 0;
            for (uint32_t fc = 0; fc < 32 && tl < 300; fc++) {
                const uint32_t* f = regs + 0x4800 + fc * 6;
                if ((f[0] & 3) != 2) continue;
                const xenos::TextureInfo ti = xenos::decode_fetch_constant(f);
                tl += snprintf(tex + tl, sizeof tex - tl, " tf%u:%ux%u/f%u@%08x", fc, ti.width, ti.height, ti.format, ti.base_address);
            }
            fprintf(stderr, "[soft] f%llu draw mode %u prim %u n %u box (%.0f,%.0f)-(%.0f,%.0f) ps %p blend %08x colctl %08x mask %08x "
                    "depth %08x surf %08x col %08x winoff %08x%s\n",
                    (unsigned long long)j.frame, mode, prim, count, mnx, mny, mxx, mxy, (const void*)j.ps, regs[0x2201], regs[0x2202],
                    regs[0x2104], regs[0x2200], regs[0x2000], regs[0x2001], regs[0x2080], tex);
        }
    }
    if (mode == 6) {                                    // a resolve
        std::vector<Vertex> corners;
        for (uint32_t k = 0; k < std::min(count, 3u); k++) corners.push_back(vtx(k));
        if (getenv("VEGAS_SOFT_TRACE") && corners.size() == 3)
            fprintf(stderr, "[soft] resolve (%g,%g) (%g,%g) (%g,%g) copy %08x dest %08x pitch %08x info %08x\n", corners[0].x, corners[0].y,
                    corners[1].x, corners[1].y, corners[2].x, corners[2].y, regs[0x2318], regs[0x2319], regs[0x231A], regs[0x231B]);
        static const long trace_from = getenv("VEGAS_SOFT_TRACE_RESOLVE") ? atol(getenv("VEGAS_SOFT_TRACE_RESOLVE")) : -1;
        static int traced = 0;
        if (trace_from >= 0 && (long)g_frame_now >= trace_from && traced++ < 40 && corners.size() == 3)
            fprintf(stderr, "[soft] frame %llu resolve (%g,%g) (%g,%g) (%g,%g) winoff %08x sumode %08x scissor %08x %08x "
                    "copy %08x dest %08x pitch %08x info %08x pixoff %08x surface %08x color %08x\n",
                    (unsigned long long)g_frame_now, corners[0].x, corners[0].y, corners[1].x, corners[1].y, corners[2].x, corners[2].y,
                    regs[0x2080], regs[0x2205], regs[0x2081], regs[0x2082], regs[0x2318], regs[0x2319], regs[0x231A], regs[0x231B],
                    regs[0x231C], regs[0x2000], regs[0x2001]);
        resolve(regs, corners);
        return;
    }
    if (mode != 4 && mode != 5) return;
    const Target rt = target(regs);
    switch (prim) {
        case 4:                                         // triangle list
            for (uint32_t k = 0; k + 2 < count; k += 3) raster(regs, rt, penv, vtx(k), vtx(k + 1), vtx(k + 2), false);
            break;
        case 5:                                         // triangle fan
            for (uint32_t k = 1; k + 1 < count; k++) raster(regs, rt, penv, vtx(0), vtx(k), vtx(k + 1), false);
            break;
        case 6:                                         // triangle strip
            if (getenv("VEGAS_SOFT_TRACE"))
                for (uint32_t k = 0; k < count; k++)
                    fprintf(stderr, "[soft] strip v%u (%g,%g,%g 1/w %g) interp0 (%g,%g,%g,%g)\n", k, vtx(k).x, vtx(k).y, vtx(k).z,
                            vtx(k).inv_w, vtx(k).interp[0][0], vtx(k).interp[0][1], vtx(k).interp[0][2], vtx(k).interp[0][3]);
            for (uint32_t k = 0; k + 2 < count; k++) {
                if (k & 1) raster(regs, rt, penv, vtx(k + 1), vtx(k), vtx(k + 2), false);
                else raster(regs, rt, penv, vtx(k), vtx(k + 1), vtx(k + 2), false);
            }
            break;
        case 8:                                         // rectangle list
            for (uint32_t k = 0; k + 2 < count; k += 3) {
                if (getenv("VEGAS_SOFT_TRACE"))
                    fprintf(stderr, "[soft] rect (%g,%g) (%g,%g) (%g,%g) z %g, interp0 (%g,%g) (%g,%g) (%g,%g)\n", vtx(k).x, vtx(k).y,
                            vtx(k + 1).x, vtx(k + 1).y, vtx(k + 2).x, vtx(k + 2).y, vtx(k).z, vtx(k).interp[0][0], vtx(k).interp[0][1],
                            vtx(k + 1).interp[0][0], vtx(k + 1).interp[0][1], vtx(k + 2).interp[0][0], vtx(k + 2).interp[0][1]);
                raster(regs, rt, penv, vtx(k), vtx(k + 1), vtx(k + 2), true);
            }
            break;
        case 13:                                        // quad list
            for (uint32_t k = 0; k + 3 < count; k += 4) {
                raster(regs, rt, penv, vtx(k), vtx(k + 1), vtx(k + 2), false);
                raster(regs, rt, penv, vtx(k), vtx(k + 2), vtx(k + 3), false);
            }
            break;
        default:                                        // points and lines: not drawn yet
            break;
    }
}


void swap_job(const Job& j);

// The drawing happens on a thread of its own, from copies of the state, so
// the command processor (and the game, which waits for it) runs at its own
// speed: only the frames that are saved get drawn (VEGAS_SCREENSHOT_EVERY).
std::mutex g_qlock;
std::condition_variable g_qcv;
std::deque<std::unique_ptr<Job>> g_queue;

// VEGAS_SOFT_GPU=async: drawn on a thread of its own from copies of the state,
// only the frames that are saved (fast, but the EDRAM misses what skipped
// frames left in it); otherwise every draw from frame VEGAS_SOFT_START (2) on,
// as the command processor meets it (the game runs as slowly as the drawing)
//
// VEGAS_SOFT_GPU=live (the default with a window): drawn on that thread too,
// whole frames at a time, as many as it keeps up with; the game runs at its
// own speed and the frames the renderer has no time for are skipped
// (VEGAS_SOFT_GPU=sync draws them all, the game waiting).
const char* soft_mode() {
    static const char* m = [] {
        const char* e = getenv("VEGAS_SOFT_GPU");
        if (e && strcmp(e, "async") == 0) return "async";
        if (e && strcmp(e, "live") == 0) return "live";
        if (e && strcmp(e, "sync") == 0) return "sync";
        if (!e && present::available()) return "live";
        return "sync";
    }();
    return m;
}
bool sync_mode() { return soft_mode()[0] == 's'; }
bool live_mode() { return soft_mode()[0] == 'l'; }
std::atomic<int> g_frames_queued{0};
std::atomic<uint64_t> g_shown{0};      // (frames drawn and shown)   // (live: frames handed to the drawing thread, not yet shown)
bool g_take = true;                    // (live: this frame is drawn)
uint64_t sync_start() {
    static const uint64_t s = getenv("VEGAS_SOFT_START") ? strtoull(getenv("VEGAS_SOFT_START"), nullptr, 10) : 2;
    return s;
}

bool wanted(uint64_t frame) {
    static const int every = getenv("VEGAS_SCREENSHOT_EVERY") ? atoi(getenv("VEGAS_SCREENSHOT_EVERY")) : 30;
    return frame <= 3 || frame % std::max(every, 1) == 0;
}

void worker() {
    for (;;) {
        std::unique_ptr<Job> j;
        {
            std::unique_lock<std::mutex> lk(g_qlock);
            g_qcv.wait(lk, [] { return !g_queue.empty(); });
            j = std::move(g_queue.front());
            g_queue.pop_front();
        }
        std::lock_guard<std::mutex> lk(g_lock);
        if (j->is_swap) {
            swap_job(*j);
            if (live_mode()) g_frames_queued--;
        } else draw_job(*j);
        t_snaps = nullptr;
    }
}

void queue(std::unique_ptr<Job> j);
void swap_job(const Job& j) {
    static const char* dir = getenv("VEGAS_SCREENSHOT");
    const uint32_t* fc = j.fc;
    const uint64_t frame = j.frame;
    const xenos::TextureInfo t = xenos::decode_fetch_constant(fc);
    if (!t.width || !t.height || t.width > 4096 || t.height > 4096) return;
    std::vector<uint8_t> rgba((size_t)t.width * t.height * 4);
    for (uint32_t y = 0; y < t.height; y++)
        for (uint32_t x = 0; x < t.width; x++) {
            float c[4];
            texel(t, x, y, c);
            float o[4];
            for (int i = 0; i < 4; i++) {           // (the fetch constant's swizzle)
                const uint32_t s = (t.swizzle >> (3 * i)) & 7;
                o[i] = s < 4 ? c[s] : s == 5 ? 1.0f : 0.0f;
            }
            uint8_t* p = &rgba[((size_t)y * t.width + x) * 4];
            p[0] = unorm8(o[0]); p[1] = unorm8(o[1]); p[2] = unorm8(o[2]); p[3] = 255;
        }
    if (present::available()) present::frame(rgba.data(), t.width, t.height);
    g_shown++;
    static uint64_t last_saved = 0;
    if (!dir) return;
    if (live_mode()) {                       // (whichever frames were drawn: one per VEGAS_SCREENSHOT_EVERY)
        static const uint64_t every = getenv("VEGAS_SCREENSHOT_EVERY") ? strtoull(getenv("VEGAS_SCREENSHOT_EVERY"), nullptr, 10) : 30;
        if (frame > 3 && frame < last_saved + every) return;
    } else if (!wanted(frame)) return;
    last_saved = frame;
    char path[1024];
    snprintf(path, sizeof path, "%s/frame_%05llu.png", dir, (unsigned long long)frame);
    write_png(path, rgba, t.width, t.height);
    fprintf(stderr, "[vegaslink] soft GPU: %s (%ux%u, format %u, %llu draws so far)\n", path, t.width, t.height, t.format,
            (unsigned long long)g_draws);
}

void queue(std::unique_ptr<Job> j) {
    static std::once_flag once;
    std::call_once(once, [] { std::thread(worker).detach(); });
    std::lock_guard<std::mutex> lk(g_qlock);
    if (g_queue.size() > 65536 && !j->is_swap) return;      // (far behind: drop draws, never a frame's end)
    g_queue.push_back(std::move(j));
    g_qcv.notify_one();
}

}  // namespace

uint64_t frames_shown() { return g_shown.load(); }

bool enabled() {
    // on where there is a window to show it in (until the Direct3D renderer: VEGAS_SOFT_GPU=0
    // turns it off), and wherever VEGAS_SOFT_GPU asks for it
    // (with a window: unless the Direct3D renderer took it)
    static const bool on = getenv("VEGAS_SOFT_GPU") ? strcmp(getenv("VEGAS_SOFT_GPU"), "0") != 0
                                                    : present::available() && !d3d::enabled();
    return on;
}

void init(uint8_t* guest) { g_guest = guest; }

void load_shader(uint32_t type, const uint32_t* words, uint32_t count) {
    static std::mutex shader_lock;                   // (not the drawing thread's lock: it may be busy for a while)
    std::lock_guard<std::mutex> lk(shader_lock);
    uint64_t h = 1469598103934665603ull ^ type;
    for (uint32_t i = 0; i < count; i++) h = (h ^ words[i]) * 1099511628211ull;
    auto& slot = g_shaders[h];
    if (!slot) {
        slot = std::make_unique<xenos::Interpreter>(words, count, type == 1 ? xenos::ShaderType::Pixel : xenos::ShaderType::Vertex);
        if (getenv("VEGAS_SOFT_TRACE")) {
            fprintf(stderr, "[soft] shader %p type %u, %u dwords:", (const void*)slot.get(), type, count);
            for (uint32_t i = 0; i < count; i++) fprintf(stderr, " %08x", words[i]);
            fprintf(stderr, "\n");
        }
    }
    (type == 1 ? g_load_ps : g_load_vs) = slot.get();
}

void draw(const uint32_t* regs, uint32_t initiator, uint32_t index_base, uint32_t index_info, const uint32_t* inline_words,
          uint32_t inline_count) {
    if (!g_load_vs) return;
    if (sync_mode() ? g_frame_now < sync_start() : live_mode() ? !g_take : !wanted(g_frame_now)) return;
    const uint32_t prim = initiator & 0x3F, source = (initiator >> 6) & 3, count = initiator >> 16;
    const bool idx32 = (initiator >> 11) & 1;
    // the indices
    std::vector<uint32_t> idx(count);
    for (uint32_t i = 0; i < count; i++) {
        if (source == 2) idx[i] = i;
        else if (source == 0) {
            const uint32_t endian = index_info >> 30;
            if (idx32) idx[i] = rd32(index_base + 4 * i, endian);
            else {
                const uint32_t d = rd32(index_base + 2 * (i & ~1u), endian);
                idx[i] = (i & 1) ? d >> 16 : d & 0xFFFF;
            }
        } else {
            const uint32_t d = i / (idx32 ? 1 : 2) < inline_count ? inline_words[i / (idx32 ? 1 : 2)] : 0;
            idx[i] = idx32 ? d : ((i & 1) ? d >> 16 : d & 0xFFFF);
        }
        idx[i] += regs[0x2102];
    }
    if (getenv("VEGAS_SOFT_TRACE"))
        fprintf(stderr, "[soft] frame %llu draw: prim %u, %u indices (source %u), mode %u, vs %p ps %p, color %08x depth %08x surface %08x, vte %08x, blend %08x mask %08x colorctl %08x depthctl %08x\n",
                (unsigned long long)g_frame_now, prim, count, source, regs[0x2208] & 7, (const void*)g_load_vs, (const void*)g_load_ps,
                regs[0x2001], regs[0x2002], regs[0x2000], regs[0x2206], regs[0x2201], regs[0x2104], regs[0x2202], regs[0x2200]);
    auto job = std::make_unique<Job>();
    job->regs.assign(regs, regs + 0x10000);
    job->vs = g_load_vs;
    job->ps = g_load_ps;
    job->initiator = initiator;
    job->idx = std::move(idx);
    job->frame = g_frame_now;
    // the places resolves write (the drawing thread writes them later: textures there are read
    // when drawn, not copied now)
    static std::vector<std::pair<uint32_t, uint32_t>> resolved;
    if ((regs[0x2208] & 7) == 6) {
        const uint32_t base = regs[0x2319] & 0x1FFFFFFF, pitch = regs[0x231A] & 0x3FFF, height = (regs[0x231A] >> 16) & 0x3FFF;
        const uint32_t n = ((pitch + 31) & ~31u) * ((std::max(height, 1u) + 31) & ~31u) * 8;
        if (std::find(resolved.begin(), resolved.end(), std::make_pair(base, n)) == resolved.end()) resolved.push_back({base, n});
    }
    if (sync_mode()) {                                 // (drawn now: the memory is as the draw sees it)
        std::lock_guard<std::mutex> lk(g_lock);
        draw_job(*job);
        t_snaps = nullptr;
        return;
    }
    // (live: no copies; the frame is drawn soon after, and copying the
    // textures each draw cost the game half its time. VEGAS_SOFT_SNAP=1 makes them.)
    static const bool snap = live_mode() ? getenv("VEGAS_SOFT_SNAP") != nullptr : !getenv("VEGAS_SOFT_NOSNAP");
    for (uint32_t fc = 0; snap && fc < 32; fc++) {  // (the textures: copies as they are now)
        const uint32_t* f = regs + 0x4800 + fc * 6;
        if ((f[0] & 3) != 2) continue;
        const xenos::TextureInfo ti = xenos::decode_fetch_constant(f);
        const uint32_t n = texture_bytes(ti), base = ti.base_address & 0x1FFFFFFF;
        if (!n || n > (32u << 20) || base + n > 0x20000000u) continue;
        bool render_target = false;
        for (const auto& [rb, rn] : resolved) render_target |= base < rb + rn && rb < base + n;
        if (render_target) continue;
        job->snaps.push_back({base, std::vector<uint8_t>(phys() + base, phys() + base + n)});
        if (getenv("VEGAS_SOFT_TRACE")) {
            uint64_t sum = 0;
            for (uint8_t b : job->snaps.back().bytes) sum += b;
            fprintf(stderr, "[soft] frame %llu tf%u %ux%u fmt %u tiled %d endian %u at %08x, %u bytes, sum %llu\n",
                    (unsigned long long)g_frame_now, fc, ti.width, ti.height, ti.format, ti.tiled, ti.endian, base, n,
                    (unsigned long long)sum);
        }
    }
    for (uint32_t k = 0; snap && k < 96; k++) {     // (the vertex buffers: copies as they are now)
        const uint32_t d0 = regs[0x4800 + 2 * k], d1 = regs[0x4800 + 2 * k + 1];
        if ((d0 & 3) != 3) continue;
        const uint32_t base = d0 & 0x1FFFFFFC, n = ((d1 >> 2) & 0xFFFFFF) * 4;
        if (!n || n > (32u << 20) || base + n > 0x20000000u) continue;
        bool have = false;
        for (const Snapshot& s : job->snaps) have |= s.base == base && s.bytes.size() >= n;
        if (!have) job->snaps.push_back({base, std::vector<uint8_t>(phys() + base, phys() + base + n)});
    }
    queue(std::move(job));
}

void swap(const uint32_t fc[6], uint64_t frame) {
    static const char* dir = getenv("VEGAS_SCREENSHOT");
    const bool want = wanted(frame);
    g_frame_now = frame + 1;                 // (the draws after this belong to the next frame)
    if (live_mode()) {
        const bool took = g_take;
        // (the next frame is drawn if the drawing thread has at most this one waiting)
        g_take = g_frames_queued.load() < (took ? 1 : 2);
        if (!took) return;
        g_frames_queued++;
    } else if (!(dir && want) && !(present::available() && sync_mode())) return;
    auto j = std::make_unique<Job>();
    j->is_swap = true;
    memcpy(j->fc, fc, sizeof j->fc);
    j->frame = frame;
    if (sync_mode()) {
        std::lock_guard<std::mutex> lk(g_lock);
        swap_job(*j);
        return;
    }
    queue(std::move(j));
}

void decode_rgba8(const uint32_t fetch[6], const uint8_t* physical, std::vector<uint8_t>& rgba, uint32_t& width,
                  uint32_t& height) {
    if (!g_guest) g_guest = const_cast<uint8_t*>(physical) - 0xA0000000u;
    const xenos::TextureInfo t = xenos::decode_fetch_constant(fetch);
    width = t.width;
    height = t.height;
    rgba.resize((size_t)width * height * 4);
    for (uint32_t y = 0; y < height; y++)
        for (uint32_t x = 0; x < width; x++) {
            float c[4];
            texel(t, (int)x, (int)y, c);
            uint8_t* p = &rgba[((size_t)y * width + x) * 4];
            for (int i = 0; i < 4; i++) p[i] = unorm8(c[i]);
        }
}

// (a PNG, for the Direct3D renderer's resolve dump)
void save_png(const char* path, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) { write_png(path, rgba, w, h); }

}  // namespace soft

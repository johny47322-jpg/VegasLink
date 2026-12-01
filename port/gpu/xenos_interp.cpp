// xenos_interp.cpp - the Xenos shader interpreter (see xenos_interp.h).
#include "xenos_interp.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace xenos {
namespace {

using F4 = std::array<float, 4>;

uint32_t load32(const ShaderEnv& env, uint32_t addr, uint32_t endian) {
    uint32_t v;
    if (env.read32) v = env.read32(addr);
    else memcpy(&v, env.physical + addr, 4);
    switch (endian) {
        case 1: return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
        case 2: return __builtin_bswap32(v);
        case 3: return (v << 16) | (v >> 16);
        default: return v;
    }
}

float norm(uint32_t v, uint32_t bits, bool sgn, bool integer) {
    if (sgn) {
        const int32_t s = (int32_t)(v << (32 - bits)) >> (32 - bits);
        if (integer) return (float)s;
        return std::max((float)s / (float)((1u << (bits - 1)) - 1), -1.0f);
    }
    if (integer) return (float)v;
    return bits == 32 ? (float)((double)v / 4294967295.0) : (float)v / (float)((1u << bits) - 1);
}

float half(uint32_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    if (e == 0) v = std::ldexp((float)m, -24);
    else if (e == 31) v = m ? NAN : INFINITY;
    else v = std::ldexp((float)(m | 0x400), (int)e - 25);
    return s ? -v : v;
}

float as_float(uint32_t v) {
    float f;
    memcpy(&f, &v, 4);
    return f;
}

F4 swz(const float* v, uint32_t s) {
    F4 o;
    for (int i = 0; i < 4; i++) o[i] = v[(i + ((s >> (2 * i)) & 3)) & 3];
    return o;
}

float clamp_inf(float x) { return std::isinf(x) ? (x < 0 ? -FLT_MAX : FLT_MAX) : x; }
float zero_inf(float x) { return std::isinf(x) ? 0.0f : x; }

}  // namespace

void vertex_format(const ShaderEnv& p, uint32_t a, uint32_t e, uint32_t format, bool sgn, bool integer, float out[4]) {
    const uint32_t v = load32(p, a, e);
    auto at = [&](uint32_t k) { return load32(p, a + 4 * k, e); };
    float o[4] = {0, 0, 0, 1};
    switch (format) {
        case 6: for (int i = 0; i < 4; i++) o[i] = norm((v >> (8 * i)) & 0xFF, 8, sgn, integer); break;
        case 7:
            o[0] = norm(v & 0x3FF, 10, sgn, integer);
            o[1] = norm((v >> 10) & 0x3FF, 10, sgn, integer);
            o[2] = norm((v >> 20) & 0x3FF, 10, sgn, integer);
            o[3] = norm(v >> 30, 2, sgn, integer);
            break;
        case 10: o[0] = norm(v & 0xFF, 8, sgn, integer); o[1] = norm((v >> 8) & 0xFF, 8, sgn, integer); o[2] = 0; break;
        case 16:   // 10_11_11: x 11 @0, y 11 @11, z 10 @22 (Xenia)
            o[0] = norm(v & 0x7FF, 11, sgn, integer);
            o[1] = norm((v >> 11) & 0x7FF, 11, sgn, integer);
            o[2] = norm(v >> 22, 10, sgn, integer);
            break;
        case 17:   // 11_11_10: x 10 @0, y 11 @10, z 11 @21
            o[0] = norm(v & 0x3FF, 10, sgn, integer);
            o[1] = norm((v >> 10) & 0x7FF, 11, sgn, integer);
            o[2] = norm(v >> 21, 11, sgn, integer);
            break;
        case 25: o[0] = norm(v & 0xFFFF, 16, sgn, integer); o[1] = norm(v >> 16, 16, sgn, integer); o[2] = 0; break;
        case 26: {
            const uint32_t b = at(1);
            o[0] = norm(v & 0xFFFF, 16, sgn, integer);
            o[1] = norm(v >> 16, 16, sgn, integer);
            o[2] = norm(b & 0xFFFF, 16, sgn, integer);
            o[3] = norm(b >> 16, 16, sgn, integer);
            break;
        }
        case 31: o[0] = half(v & 0xFFFF); o[1] = half(v >> 16); o[2] = 0; break;
        case 32: {
            const uint32_t b = at(1);
            o[0] = half(v & 0xFFFF); o[1] = half(v >> 16); o[2] = half(b & 0xFFFF); o[3] = half(b >> 16);
            break;
        }
        case 33: o[0] = norm(v, 32, sgn, integer); o[1] = o[2] = 0; break;
        case 34: o[0] = norm(v, 32, sgn, integer); o[1] = norm(at(1), 32, sgn, integer); o[2] = 0; break;
        case 35: for (int i = 0; i < 4; i++) o[i] = norm(at(i), 32, sgn, integer); break;
        case 36: o[0] = as_float(v); o[1] = o[2] = 0; break;
        case 37: o[0] = as_float(v); o[1] = as_float(at(1)); o[2] = 0; break;
        case 38: for (int i = 0; i < 4; i++) o[i] = as_float(at(i)); break;
        case 57: for (int i = 0; i < 3; i++) o[i] = as_float(at(i)); break;
        default: o[0] = o[1] = o[2] = 0; break;
    }
    memcpy(out, o, sizeof o);
}

Interpreter::Interpreter(const uint32_t* words, size_t count, ShaderType type)
    : words_(words, words + count), pixel_(type == ShaderType::Pixel) {
    cf_ = decode_control_flow(words, count);
    if (cf_.empty()) ok_ = false;
    for (size_t i = 0; i + 3 <= count; i += 3) {
        alu_.push_back(decode_alu(words + i));
        vfetch_.push_back(decode_vfetch(words + i));
        tfetch_.push_back(decode_tfetch(words + i));
    }
}

void Interpreter::exec_alu(const uint32_t* w, ShaderState& s, const ShaderEnv& env) const {
    const Alu& a = alu_[(w - words_.data()) / 3];
    if (a.predicated && s.p0 != a.pred_condition) return;
    // the three sources (each constant operand takes the next constant slot)
    F4 src[3];
    int cslot = 0;
    for (int i = 0; i < 3; i++) {
        float v[4];
        if (a.sel[i]) {
            uint32_t r = a.reg[i] & 0x3F;
            if (a.reg[i] & 0x40) r = (r + s.aL) & 63;
            memcpy(v, s.r[r], sizeof v);
            if (a.reg[i] & 0x80) for (float& x : v) x = std::fabs(x);
        } else {
            const int slot = cslot++;
            uint32_t c = a.reg[i];
            if (slot < 2 && a.const_rel[slot]) c = (c + (a.address_absolute ? s.a0 : s.aL)) & 255;
            memcpy(v, env.consts + c * 4, sizeof v);
            if (a.abs_constants) for (float& x : v) x = std::fabs(x);
        }
        src[i] = swz(v, a.swz[i]);
        if (a.neg[i]) for (float& x : src[i]) x = -x;
    }
    // the scalar operands: src3's first two components, or a constant and a temporary (*sc)
    float sa = src[2][3], sb = src[2][0];   // (a: the swizzle's W field, b: its X field - Xenia's ucode.h)
    if (a.sop >= 42 && a.sop <= 47) {
        int cs = 0;
        for (int i = 0; i < 2; i++) cs += !a.sel[i];
        uint32_t c = a.reg[2];
        if (cs < 2 && a.const_rel[cs]) c = (c + (a.address_absolute ? s.a0 : s.aL)) & 255;
        float cv[4];
        memcpy(cv, env.consts + c * 4, sizeof cv);
        sa = swz(cv, a.swz[2])[3];                          // (the swizzle's last field: see the translator)
        if (a.abs_constants) sa = std::fabs(sa);
        if (a.neg[2]) sa = -sa;
        const uint32_t treg = (a.sop & 1) | (a.swz[2] & 0x3C) | ((uint32_t)a.sel[2] << 1);
        sb = s.r[treg][a.swz[2] & 3];
        if (a.neg[2]) sb = -sb;
    }
    const F4 &s1 = src[0], &s2 = src[1], &s3 = src[2];
    const bool vec_used = a.vmask || (a.vop >= 20 && a.vop <= 27) || a.vop == 29;
    const bool sca_used = a.smask || a.sop != 50;
    F4 v{};
    bool vp = false, sp = false, set_vp = false, set_sp = false;
    int a0_next = s.a0;
    if (vec_used) {
        auto each = [&](auto f) { for (int i = 0; i < 4; i++) v[i] = f(i); };
        switch (a.vop) {
            case 0: each([&](int i) { return s1[i] + s2[i]; }); break;
            case 1: each([&](int i) { return s1[i] * s2[i]; }); break;
            case 2: each([&](int i) { return std::max(s1[i], s2[i]); }); break;
            case 3: each([&](int i) { return std::min(s1[i], s2[i]); }); break;
            case 4: each([&](int i) { return s1[i] == s2[i] ? 1.0f : 0.0f; }); break;
            case 5: each([&](int i) { return s1[i] > s2[i] ? 1.0f : 0.0f; }); break;
            case 6: each([&](int i) { return s1[i] >= s2[i] ? 1.0f : 0.0f; }); break;
            case 7: each([&](int i) { return s1[i] != s2[i] ? 1.0f : 0.0f; }); break;
            case 8: each([&](int i) { return s1[i] - std::floor(s1[i]); }); break;
            case 9: each([&](int i) { return std::trunc(s1[i]); }); break;
            case 10: each([&](int i) { return std::floor(s1[i]); }); break;
            case 11: each([&](int i) { return s1[i] * s2[i] + s3[i]; }); break;
            case 12: each([&](int i) { return s1[i] == 0.0f ? s2[i] : s3[i]; }); break;
            case 13: each([&](int i) { return s1[i] >= 0.0f ? s2[i] : s3[i]; }); break;
            case 14: each([&](int i) { return s1[i] > 0.0f ? s2[i] : s3[i]; }); break;
            case 15: { const float d = s1[0] * s2[0] + s1[1] * s2[1] + s1[2] * s2[2] + s1[3] * s2[3]; v = {d, d, d, d}; break; }
            case 16: { const float d = s1[0] * s2[0] + s1[1] * s2[1] + s1[2] * s2[2]; v = {d, d, d, d}; break; }
            case 17: { const float d = s1[0] * s2[0] + s1[1] * s2[1] + s3[0]; v = {d, d, d, d}; break; }
            case 18: {                                    // cube (see the HLSL's XenosCube)
                const float dx = s1[2], dy = s2[0], dz = s1[0];
                const float ax = std::fabs(dx), ay = std::fabs(dy), az = std::fabs(dz);
                float face, ma, sc, tc;
                if (az >= ax && az >= ay) { ma = dz; face = dz < 0 ? 5.0f : 4.0f; sc = dz < 0 ? -dx : dx; tc = -dy; }
                else if (ay >= ax) { ma = dy; face = dy < 0 ? 3.0f : 2.0f; sc = dx; tc = dy < 0 ? -dz : dz; }
                else { ma = dx; face = dx < 0 ? 1.0f : 0.0f; sc = dx < 0 ? dz : -dz; tc = -dy; }
                v = {tc, sc, 2.0f * std::fabs(ma), face};
                break;
            }
            case 19: { const float m = std::max(std::max(s1[0], s1[1]), std::max(s1[2], s1[3])); v = {m, m, m, m}; break; }
            case 20: case 21: case 22: case 23: {
                auto cmp = [&](float x) { return a.vop == 20 ? x == 0 : a.vop == 21 ? x != 0 : a.vop == 22 ? x > 0 : x >= 0; };
                vp = cmp(s1[3]) && cmp(s2[3]);
                set_vp = true;
                const float r = vp ? 0.0f : s1[0] + 1.0f;
                v = {r, r, r, r};
                break;
            }
            case 24: case 25: case 26: case 27: {
                bool k = false;
                for (int i = 0; i < 4; i++)
                    k |= a.vop == 24 ? s1[i] == s2[i] : a.vop == 25 ? s1[i] > s2[i] : a.vop == 26 ? s1[i] >= s2[i] : s1[i] != s2[i];
                if (k) s.killed = true;
                const float r = k ? 1.0f : 0.0f;
                v = {r, r, r, r};
                break;
            }
            case 28: v = {1.0f, s1[1] * s2[1], s1[2], s2[3]}; break;
            case 29:
                a0_next = (int)std::clamp(std::floor(s1[3] + 0.5f), -256.0f, 255.0f);
                each([&](int i) { return std::max(s1[i], s2[i]); });
                break;
            default: break;
        }
    }
    float sr = s.ps;
    if (sca_used) {
        switch (a.sop) {
            case 0: sr = sa + sb; break;
            case 1: sr = sa + s.ps; break;
            case 2: sr = sa * sb; break;
            case 3: sr = sa * s.ps; break;
            case 4: sr = (std::isinf(s.ps) || std::isnan(s.ps) || std::isnan(sb) || sb <= 0) ? -FLT_MAX : sa * s.ps; break;
            case 5: sr = std::max(sa, sb); break;
            case 6: sr = std::min(sa, sb); break;
            case 7: sr = sa == 0 ? 1.0f : 0.0f; break;
            case 8: sr = sa > 0 ? 1.0f : 0.0f; break;
            case 9: sr = sa >= 0 ? 1.0f : 0.0f; break;
            case 10: sr = sa != 0 ? 1.0f : 0.0f; break;
            case 11: sr = sa - std::floor(sa); break;
            case 12: sr = std::trunc(sa); break;
            case 13: sr = std::floor(sa); break;
            case 14: sr = std::exp2(sa); break;
            case 15: sr = clamp_inf(std::log2(sa)); break;
            case 16: sr = std::log2(sa); break;
            case 17: sr = clamp_inf(1.0f / sa); break;
            case 18: sr = zero_inf(1.0f / sa); break;
            case 19: sr = 1.0f / sa; break;
            case 20: sr = clamp_inf(1.0f / std::sqrt(sa)); break;
            case 21: sr = zero_inf(1.0f / std::sqrt(sa)); break;
            case 22: sr = 1.0f / std::sqrt(sa); break;
            case 23: a0_next = (int)std::clamp(std::floor(sa + 0.5f), -256.0f, 255.0f); sr = std::max(sa, sb); break;
            case 24: a0_next = (int)std::clamp(std::floor(sa), -256.0f, 255.0f); sr = std::max(sa, sb); break;
            case 25: sr = sa - sb; break;
            case 26: sr = sa - s.ps; break;
            case 27: sp = sa == 0; set_sp = true; sr = sp ? 0.0f : 1.0f; break;
            case 28: sp = sa != 0; set_sp = true; sr = sp ? 0.0f : 1.0f; break;
            case 29: sp = sa > 0; set_sp = true; sr = sp ? 0.0f : 1.0f; break;
            case 30: sp = sa >= 0; set_sp = true; sr = sp ? 0.0f : 1.0f; break;
            case 31: sp = sa == 1; set_sp = true; sr = sp ? 0.0f : (sa == 0 ? 1.0f : sa); break;
            case 32: sp = sa - 1.0f <= 0; set_sp = true; sr = sp ? 0.0f : sa - 1.0f; break;
            case 33: sp = false; set_sp = true; sr = FLT_MAX; break;
            case 34: sp = sa == 0; set_sp = true; sr = sa; break;
            case 35: case 36: case 37: case 38: case 39: {
                const bool k = a.sop == 35 ? sa == 0 : a.sop == 36 ? sa > 0 : a.sop == 37 ? sa >= 0 : a.sop == 38 ? sa != 0 : sa == 1;
                if (k) s.killed = true;
                sr = k ? 1.0f : 0.0f;
                break;
            }
            case 40: sr = std::sqrt(sa); break;
            case 42: case 43: sr = sa * sb; break;
            case 44: case 45: sr = sa + sb; break;
            case 46: case 47: sr = sa - sb; break;
            case 48: sr = std::sin(sa); break;
            case 49: sr = std::cos(sa); break;
            case 50: sr = s.ps; break;
            default: break;
        }
    }
    auto sat = [](float x) { return std::clamp(x, 0.0f, 1.0f); };
    auto write = [&](float* d, uint32_t mask, const F4& val, bool clamp) {
        for (int i = 0; i < 4; i++)
            if (mask & (1u << i)) d[i] = clamp ? sat(val[i]) : val[i];
    };
    const F4 sv = {sr, sr, sr, sr};
    uint32_t vmask = a.vmask, smask = a.smask;
    if (a.export_data) {
        float* d = nullptr;
        float depth4[4] = {s.depth, s.depth, s.depth, s.depth};
        if (pixel_) {
            if (a.vdst <= 3) d = s.color[a.vdst];
            else if (a.vdst == 61) { d = depth4; s.wrote_depth = true; }
        } else {
            if (a.vdst == 62) d = s.pos;
            else if (a.vdst == 63) d = s.point_size;
            else if (a.vdst < 16) d = s.interp[a.vdst];
        }
        if (d) {
            const uint32_t ones = vmask & smask, zeros = a.sdst_rel ? ~(vmask | smask) & 0xF : 0u;   // (see the translator)
            write(d, zeros, {0, 0, 0, 0}, false);
            write(d, ones, {1, 1, 1, 1}, false);
            vmask &= ~ones;
            smask &= ~ones;
            if (vec_used) write(d, vmask, v, a.vclamp);
            if (sca_used) write(d, smask, sv, a.sclamp);
            if (pixel_ && a.vdst == 61) s.depth = d[0];
        }
    } else {
        if (vec_used) write(s.r[a.vdst_rel ? (a.vdst + s.aL) & 63 : a.vdst], vmask, v, a.vclamp);
        if (sca_used) write(s.r[a.sdst_rel ? (a.sdst + s.aL) & 63 : a.sdst], smask, sv, a.sclamp);
    }
    if (set_vp) s.p0 = vp;
    if (set_sp) s.p0 = sp;
    s.a0 = a0_next;
    if (sca_used) s.ps = sr;
}

void Interpreter::exec_vfetch(const uint32_t* w, ShaderState& s, const ShaderEnv& env, uint32_t& vf_index,
                              uint32_t& vf_const, uint32_t& vf_stride) const {
    const VFetch& f = vfetch_[(w - words_.data()) / 3];
    if (f.predicated && s.p0 != f.pred_condition) return;
    if (!f.mini) {
        const float x = s.r[f.src][f.src_comp];
        vf_index = (uint32_t)(int32_t)(f.rounded ? std::round(x) : std::floor(x));
        vf_const = f.fetch_const;
        vf_stride = f.stride;
    }
    const uint32_t base = env.fetch[vf_const * 2] & 0xFFFFFFFCu, endian = env.fetch[vf_const * 2 + 1] & 3;
    const uint32_t addr = base + (uint32_t)((int32_t)(vf_index * vf_stride) + f.offset) * 4;
    float val[4];
    vertex_format(env, addr, endian, f.format, f.is_signed, f.integer, val);
    if (f.exp_adjust) for (float& x : val) x = std::ldexp(x, f.exp_adjust);
    for (int i = 0; i < 4; i++) {
        const uint32_t c = (f.dst_swizzle >> (3 * i)) & 7;
        if (c == 7) continue;
        s.r[f.dst][i] = c < 4 ? val[c] : c == 5 ? 1.0f : 0.0f;
    }
}

void Interpreter::exec_tfetch(const uint32_t* w, ShaderState& s, const ShaderEnv& env) const {
    const TFetch& f = tfetch_[(w - words_.data()) / 3];
    if (f.opcode != 1) return;                    // (gradients, LOD queries: not yet)
    if (f.predicated && s.p0 != f.pred_condition) return;
    float coord[4] = {};
    for (int i = 0; i < 3; i++) coord[i] = s.r[f.src][(f.src_swizzle >> (2 * i)) & 3];
    float t[4] = {0, 0, 0, 1};
    if (env.sample) env.sample(f.fetch_const, f.dimension, coord, f.lod_bias / 16.0f, t);
    // the fetch constant's own swizzle, then the instruction's
    const uint32_t fs = (env.fetch[f.fetch_const * 6 + 3] >> 1) & 0xFFF;
    float u[4];
    for (int i = 0; i < 4; i++) {
        const uint32_t c = (fs >> (3 * i)) & 7;
        u[i] = c < 4 ? t[c] : c == 5 ? 1.0f : 0.0f;
    }
    for (int i = 0; i < 4; i++) {
        const uint32_t c = (f.dst_swizzle >> (3 * i)) & 7;
        if (c == 7) continue;
        s.r[f.dst][i] = c < 4 ? u[c] : c == 5 ? 1.0f : 0.0f;
    }
}

void Interpreter::run(ShaderState& s, const ShaderEnv& env) const {
    uint32_t vf_index = 0, vf_const = 0, vf_stride = 0;
    uint32_t call_stack[4] = {};
    int call_depth = 0;
    uint32_t loop_count[4] = {}, loop_iter[4] = {};
    int loop_step[4] = {}, loop_depth = -1;
    size_t pc = 0;
    for (int guard = 0; guard < 65536 && pc < cf_.size() && !s.killed; guard++) {
        const CfInstr& c = cf_[pc];
        auto boolc = [&](uint32_t i) { return ((env.bools[i >> 5] >> (i & 31)) & 1) != 0; };
        if (cf_is_exec(c)) {
            bool run = true;
            if (c.op == CfInstr::CondExec || c.op == CfInstr::CondExecEnd) run = boolc(c.bool_index) == c.condition;
            else if (c.op != CfInstr::Exec && c.op != CfInstr::ExecEnd) run = s.p0 == c.condition;
            if (run) {
                for (uint32_t k = 0; k < c.count; k++) {
                    const uint32_t slot = c.address + k;
                    if ((slot + 1) * 3 > words_.size()) break;
                    const uint32_t* w = words_.data() + slot * 3;
                    if ((c.serialize >> (2 * k)) & 1) {
                        if ((w[0] & 0x1F) == 0) exec_vfetch(w, s, env, vf_index, vf_const, vf_stride);
                        else exec_tfetch(w, s, env);
                    } else {
                        exec_alu(w, s, env);
                    }
                }
            }
            if (cf_is_end(c)) return;
            pc++;
            continue;
        }
        switch (c.op) {
            case CfInstr::CondJmp: case CfInstr::CondCall: {
                const bool take = c.unconditional || (c.is_predicated ? s.p0 == c.condition : boolc(c.bool_index) == c.condition);
                if (take && c.op == CfInstr::CondCall) call_stack[call_depth++ & 3] = (uint32_t)pc + 1;
                pc = take ? c.address : pc + 1;
                break;
            }
            case CfInstr::Return:
                if (call_depth > 0) pc = call_stack[--call_depth & 3];
                else return;
                break;
            case CfInstr::LoopStart: {
                const uint32_t lc = env.loops[c.bool_index];
                loop_depth++;
                loop_count[loop_depth & 3] = lc & 0xFF;
                loop_iter[loop_depth & 3] = 0;
                s.aL = (int)((lc >> 8) & 0xFF);
                loop_step[loop_depth & 3] = (int8_t)((lc >> 16) & 0xFF);
                if (loop_count[loop_depth & 3] == 0) { loop_depth--; pc = c.address; }
                else pc++;
                break;
            }
            case CfInstr::LoopEnd: {
                const bool brk = c.is_predicated && s.p0 == c.condition;
                loop_iter[loop_depth & 3]++;
                s.aL += loop_step[loop_depth & 3];
                if (!brk && loop_iter[loop_depth & 3] < loop_count[loop_depth & 3]) pc = c.address;
                else { loop_depth--; pc++; }
                break;
            }
            default:
                pc++;
                break;
        }
    }
}

}  // namespace xenos

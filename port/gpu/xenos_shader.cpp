// xenos_shader.cpp - Xenos shader microcode to HLSL (see xenos_shader.h).
//
// The translation is direct: the 64 temporary registers are an array, the
// control flow a loop over a switch on the control flow instruction's index
// (so jumps, calls and loops need nothing special), each ALU instruction the
// vector and the scalar operation side by side (both read their sources
// before either writes), each fetch a load from guest memory or a texture
// sample. The compiler on the PC side does the optimizing.
#include <cctype>
#include "xenos_shader.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <sstream>

namespace xenos {
Alu decode_alu(const uint32_t* w) {
    Alu a{};
    a.vdst = w[0] & 0x3F;
    a.vdst_rel = (w[0] >> 6) & 1;
    a.abs_constants = (w[0] >> 7) & 1;
    a.sdst = (w[0] >> 8) & 0x3F;
    a.sdst_rel = (w[0] >> 14) & 1;
    a.export_data = (w[0] >> 15) & 1;
    a.vmask = (w[0] >> 16) & 0xF;
    a.smask = (w[0] >> 20) & 0xF;
    a.vclamp = (w[0] >> 24) & 1;
    a.sclamp = (w[0] >> 25) & 1;
    a.sop = w[0] >> 26;
    a.swz[0] = (w[1] >> 16) & 0xFF;
    a.swz[1] = (w[1] >> 8) & 0xFF;
    a.swz[2] = w[1] & 0xFF;
    a.neg[0] = (w[1] >> 26) & 1;
    a.neg[1] = (w[1] >> 25) & 1;
    a.neg[2] = (w[1] >> 24) & 1;
    a.pred_condition = (w[1] >> 27) & 1;
    a.predicated = (w[1] >> 28) & 1;
    a.address_absolute = (w[1] >> 29) & 1;
    a.const_rel[1] = (w[1] >> 30) & 1;
    a.const_rel[0] = (w[1] >> 31) & 1;
    a.reg[0] = (w[2] >> 16) & 0xFF;
    a.reg[1] = (w[2] >> 8) & 0xFF;
    a.reg[2] = w[2] & 0xFF;
    a.vop = (w[2] >> 24) & 0x1F;
    a.sel[2] = (w[2] >> 29) & 1;
    a.sel[1] = (w[2] >> 30) & 1;
    a.sel[0] = (w[2] >> 31) & 1;
    return a;
}

VFetch decode_vfetch(const uint32_t* w) {
    VFetch f{};
    f.src = (w[0] >> 5) & 0x3F;
    f.dst = (w[0] >> 12) & 0x3F;
    f.fetch_const = ((w[0] >> 20) & 0x1F) * 3 + ((w[0] >> 25) & 3);
    f.src_comp = (w[0] >> 30) & 3;
    f.dst_swizzle = w[1] & 0xFFF;
    f.is_signed = (w[1] >> 12) & 1;
    f.integer = (w[1] >> 13) & 1;
    f.rounded = (w[1] >> 15) & 1;
    f.format = (w[1] >> 16) & 0x3F;
    f.exp_adjust = (w[1] >> 24) & 0x3F;
    if (f.exp_adjust & 32) f.exp_adjust -= 64;
    f.mini = (w[1] >> 30) & 1;
    f.predicated = (w[1] >> 31) & 1;
    f.stride = w[2] & 0xFF;
    f.offset = (w[2] >> 8) & 0x7FFFFF;
    if (f.offset & 0x400000) f.offset -= 0x800000;
    f.pred_condition = (w[2] >> 31) & 1;
    return f;
}

TFetch decode_tfetch(const uint32_t* w) {
    TFetch f{};
    f.opcode = w[0] & 0x1F;
    f.src = (w[0] >> 5) & 0x3F;
    f.dst = (w[0] >> 12) & 0x3F;
    f.fetch_const = (w[0] >> 20) & 0x1F;
    f.unnormalized = (w[0] >> 25) & 1;
    f.src_swizzle = (w[0] >> 26) & 0x3F;
    f.dst_swizzle = w[1] & 0xFFF;
    f.use_reg_lod = (w[1] >> 29) & 1;
    f.predicated = (w[1] >> 31) & 1;
    f.lod_bias = (w[2] >> 2) & 0x7F;
    if (f.lod_bias & 0x40) f.lod_bias -= 0x80;
    f.dimension = (w[2] >> 14) & 3;
    f.pred_condition = (w[2] >> 31) & 1;
    return f;
}

thread_local bool t_no_gradients = false;
void set_no_gradients(bool on) { t_no_gradients = on; }
namespace {
bool probe_on() { static const bool on = getenv("VEGAS_PROBE") != nullptr; return on; }

const char* const XYZW = "xyzw";

struct Unsupported {
    std::string what;
};

// ------------------------------------------------------------ decoding --
std::pair<CfInstr, CfInstr> decode_cf_pair(const uint32_t* w) {
    const uint32_t d[2][2] = {{w[0], w[1] & 0xFFFF}, {(w[1] >> 16) | (w[2] << 16), w[2] >> 16}};
    CfInstr out[2];
    for (int i = 0; i < 2; i++) {
        const uint32_t d0 = d[i][0], d1 = d[i][1];
        CfInstr& c = out[i];
        c.op = (CfInstr::Op)(d1 >> 12);
        switch (c.op) {
            case CfInstr::Exec: case CfInstr::ExecEnd: case CfInstr::CondExec: case CfInstr::CondExecEnd:
            case CfInstr::CondPredExec: case CfInstr::CondPredExecEnd: case CfInstr::CondExecPredClean:
            case CfInstr::CondExecPredCleanEnd:
                c.address = d0 & 0xFFF;
                c.count = (d0 >> 12) & 7;
                c.serialize = (d0 >> 16) & 0xFFF;
                c.bool_index = (d1 >> 2) & 0xFF;
                c.condition = (d1 >> 10) & 1;
                break;
            case CfInstr::LoopStart: case CfInstr::LoopEnd:
                c.address = d0 & 0x1FFF;            // (loop_start: past the loop; loop_end: its first instruction)
                c.bool_index = (d0 >> 16) & 0x1F;   // (the loop constant)
                // (loop_end: a predicated break - word 0 bit 21, its condition word 1
                // bit 10. Read from word 1 bits 10 and 9, a skinning loop broke after
                // its first bone: people and the helicopter collapsed out of sight)
                c.is_predicated = (d0 >> 21) & 1;
                c.condition = (d1 >> 10) & 1;
                break;
            case CfInstr::CondCall: case CfInstr::CondJmp:
                c.address = d0 & 0x1FFF;
                c.unconditional = (d0 >> 13) & 1;
                c.is_predicated = (d0 >> 14) & 1;
                c.bool_index = (d1 >> 2) & 0xFF;
                c.condition = (d1 >> 10) & 1;
                break;
            case CfInstr::Alloc:
                c.alloc_size = d0 & 7;
                c.alloc_type = (d1 >> 9) & 3;
                break;
            default:
                break;
        }
    }
    return {out[0], out[1]};
}

bool is_exec(const CfInstr& c) {
    switch (c.op) {
        case CfInstr::Exec: case CfInstr::ExecEnd: case CfInstr::CondExec: case CfInstr::CondExecEnd:
        case CfInstr::CondPredExec: case CfInstr::CondPredExecEnd: case CfInstr::CondExecPredClean:
        case CfInstr::CondExecPredCleanEnd:
            return true;
        default:
            return false;
    }
}
bool is_end(const CfInstr& c) {
    return c.op == CfInstr::ExecEnd || c.op == CfInstr::CondExecEnd || c.op == CfInstr::CondPredExecEnd ||
           c.op == CfInstr::CondExecPredCleanEnd;
}

// ------------------------------------------------------------ emitting --
class Emitter {
  public:
    Emitter(const uint32_t* w, size_t n, ShaderType t) : words_(w), count_(n), pixel_(t == ShaderType::Pixel) {}
    std::string run();
    std::vector<std::pair<uint32_t, uint32_t>> textures() const { return {textures_.begin(), textures_.end()}; }
    std::vector<uint32_t> vertex_fetches() const { return {vfetch_consts_.begin(), vfetch_consts_.end()}; }

  private:
    const uint32_t* words_;
    size_t count_;
    bool pixel_;
    std::ostringstream body_;
    std::set<std::pair<uint32_t, uint32_t>> textures_;   // (fetch constant, dimension)
    bool uses_vfetch_ = false;
    std::set<uint32_t> vfetch_consts_;
    bool uses_depth_ = false;            // (a pixel shader that writes depth: early depth tests are off for it)
    int indent_ = 3;
    int probe_fetches_ = 0;          // (the pixel probe's texture slots used)
    bool linear_ = false;                // (control flow without jumps, calls or loops: written straight, no pc loop)
    bool structured_ = false;            // (jumps and loops written as if/else and for: no pc loop)
    bool grad_ok_ = false;               // (being written structured: fetches outside loops may use the mip levels)
    const std::vector<CfInstr>* cf_ = nullptr;
    int loop_level_ = 0;
    void exec_block(const CfInstr& c);
    bool region(size_t begin, size_t end, bool& may_end);
    static std::string jump_condition(const CfInstr& c);

    std::ostringstream& line() {
        for (int i = 0; i < indent_; i++) body_ << "    ";
        return body_;
    }
    std::string source(const Alu& a, int i, int& const_slot, int comps);
    void dest_write(uint32_t reg, bool rel, bool exp, uint32_t mask, bool clamp, const std::string& value);
    void alu(const uint32_t* w);
    void vfetch(const uint32_t* w);
    void tfetch(const uint32_t* w);
    std::string export_name(uint32_t reg);
};

std::string swizzle(uint32_t s, int n) {
    std::string out;
    for (int i = 0; i < n; i++) out += XYZW[(i + ((s >> (2 * i)) & 3)) & 3];
    return out;
}

std::string Emitter::source(const Alu& a, int i, int& const_slot, int comps) {
    std::string t;
    if (a.sel[i]) {                                  // a temporary register (bit 6: relative to aL, bit 7: |abs|)
        const uint32_t r = a.reg[i] & 0x3F;
        t = (a.reg[i] & 0x40) ? "r[(" + std::to_string(r) + " + aL) & 63]" : "r[" + std::to_string(r) + "]";
        if (a.reg[i] & 0x80) t = "abs(" + t + ")";
    } else {                                         // a float constant (relative to a0 or aL by the slot's flag)
        const int slot = const_slot++;
        const bool rel = slot < 2 && a.const_rel[slot];
        t = rel ? "C[(" + std::to_string(a.reg[i]) + " + " + (a.address_absolute ? "a0" : "aL") + ") & 255]"
                : "C[" + std::to_string(a.reg[i]) + "]";
        if (a.abs_constants) t = "abs(" + t + ")";
    }
    t += "." + swizzle(a.swz[i], comps);
    if (a.neg[i]) t = "-" + t;
    return "(" + t + ")";
}

std::string Emitter::export_name(uint32_t reg) {
    if (pixel_) {
        if (reg <= 3) return "oC[" + std::to_string(reg) + "]";
        if (reg == 61) { uses_depth_ = true; return "oDepth4"; }
    } else {
        if (reg == 62) return "oPos";
        if (reg == 63) return "oPts";
        if (reg < 16) return "oInterp[" + std::to_string(reg) + "]";
    }
    throw Unsupported{"export register " + std::to_string(reg) + " (memory export?)"};
}

void Emitter::dest_write(uint32_t reg, bool rel, bool exp, uint32_t mask, bool clamp, const std::string& value) {
    if (!mask) return;
    std::string m;
    for (int i = 0; i < 4; i++)
        if (mask & (1u << i)) m += XYZW[i];
    const std::string d = exp ? export_name(reg) : rel ? "r[(" + std::to_string(reg) + " + aL) & 63]" : "r[" + std::to_string(reg) + "]";
    line() << d << "." << m << " = " << (clamp ? "saturate(" + value + ")" : value) << "." << m << ";\n";
}

void Emitter::alu(const uint32_t* w) {
    const Alu a = decode_alu(w);
    if (a.predicated) {
        line() << "if (p0 == " << (a.pred_condition ? "true" : "false") << ") {\n";
        indent_++;
    }
    int cs = 0;
    const std::string s1 = source(a, 0, cs, 4), s2 = source(a, 1, cs, 4), s3 = source(a, 2, cs, 4);
    // the scalar operation's operands: src3's first two components (a constant and a
    // temporary for the *sc operations)
    std::string sa, sb;
    const bool sc = a.sop >= 42 && a.sop <= 47;
    if (sc) {
        int cs2 = 0;
        Alu c = a;
        c.sel[2] = false;
        // (the constant's component is the swizzle's last field, the
        // temporary's its first: the fields between are the temporary's
        // number. Both from the first field had a skinned mesh's bone index
        // multiplied by c255.y, 0 - every vertex on bone 0, people and the
        // helicopter collapsed out of sight)
        sa = "(" + source(c, 2, cs2, 4) + ").w";
        const uint32_t treg = (a.sop & 1) | (a.swz[2] & 0x3C) | ((uint32_t)a.sel[2] << 1);
        sb = std::string(a.neg[2] ? "-" : "") + "r[" + std::to_string(treg) + "]." + std::string(1, XYZW[a.swz[2] & 3]);
    } else {
        int cs2 = 0;
        // (src3 as the vector half read it: the same constant slot)
        for (int i = 0; i < 2; i++) cs2 += !a.sel[i];
        // (Xenia's ucode.h: a scalar operation's left operand `a` is the
        // swizzle's W field, the right one `b` its X field - not the first two)
        const std::string s = source(a, 2, cs2, 4);
        sa = s + ".w";
        sb = s + ".x";
    }
    const bool vec_used = a.vmask || (a.vop >= 20 && a.vop <= 27) || a.vop == 29;
    const bool sca_used = a.smask || a.sop != 50;
    line() << "{\n";
    indent_++;
    if (vec_used) {
        std::string v;
        switch (a.vop) {
            case 0: v = s1 + " + " + s2; break;
            case 1: v = s1 + " * " + s2; break;
            case 2: v = "max(" + s1 + ", " + s2 + ")"; break;
            case 3: v = "min(" + s1 + ", " + s2 + ")"; break;
            case 4: v = "float4(" + s1 + " == " + s2 + ")"; break;
            case 5: v = "float4(" + s1 + " > " + s2 + ")"; break;
            case 6: v = "float4(" + s1 + " >= " + s2 + ")"; break;
            case 7: v = "float4(" + s1 + " != " + s2 + ")"; break;
            case 8: v = "frac(" + s1 + ")"; break;
            case 9: v = "trunc(" + s1 + ")"; break;
            case 10: v = "floor(" + s1 + ")"; break;
            case 11: v = s1 + " * " + s2 + " + " + s3; break;
            case 12: v = "(" + s1 + " == 0.0 ? " + s2 + " : " + s3 + ")"; break;
            case 13: v = "(" + s1 + " >= 0.0 ? " + s2 + " : " + s3 + ")"; break;
            case 14: v = "(" + s1 + " > 0.0 ? " + s2 + " : " + s3 + ")"; break;
            case 15: v = "dot(" + s1 + ", " + s2 + ").xxxx"; break;
            case 16: v = "dot(" + s1 + ".xyz, " + s2 + ".xyz).xxxx"; break;
            case 17: v = "(dot(" + s1 + ".xy, " + s2 + ".xy) + " + s3 + ".x).xxxx"; break;
            case 18: v = "XenosCube(" + s1 + ", " + s2 + ")"; break;
            case 19: v = "max(max(" + s1 + ".x, " + s1 + ".y), max(" + s1 + ".z, " + s1 + ".w)).xxxx"; break;
            case 20: case 21: case 22: case 23: {          // setp_*_push
                static const char* const cmp[] = {"==", "!=", ">", ">="};
                line() << "bool vp = " << s1 << ".w " << cmp[a.vop - 20] << " 0.0 && " << s2 << ".w " << cmp[a.vop - 20]
                       << " 0.0;\n";
                v = "(vp ? 0.0 : " + s1 + ".x + 1.0).xxxx";
                break;
            }
            case 24: case 25: case 26: case 27: {          // kill_*
                if (!pixel_) throw Unsupported{"kill in a vertex shader"};
                static const char* const cmp[] = {"==", ">", ">=", "!="};
                line() << "bool vk = any(" << s1 << " " << cmp[a.vop - 24] << " " << s2 << ");\n";
                line() << "if (vk) discard;\n";
                v = "(vk ? 1.0 : 0.0).xxxx";
                break;
            }
            case 28: v = "float4(1.0, " + s1 + ".y * " + s2 + ".y, " + s1 + ".z, " + s2 + ".w)"; break;
            case 29: v = "max(" + s1 + ", " + s2 + ")"; break;
            default: throw Unsupported{"vector opcode " + std::to_string(a.vop)};
        }
        line() << "float4 v = " << v << ";\n";
        if (a.vop == 29) line() << "int a0_next = (int)clamp(floor(" << s1 << ".w + 0.5), -256.0, 255.0);\n";
    }
    if (sca_used) {
        std::string s;
        switch (a.sop) {
            case 0: s = sa + " + " + sb; break;
            case 1: s = sa + " + ps"; break;
            case 2: s = sa + " * " + sb; break;
            case 3: s = sa + " * ps"; break;
            case 4: s = "((isinf(ps) || isnan(ps) || isnan(" + sb + ") || " + sb + " <= 0.0) ? -3.402823466e+38 : " + sa + " * ps)"; break;
            case 5: s = "max(" + sa + ", " + sb + ")"; break;
            case 6: s = "min(" + sa + ", " + sb + ")"; break;
            case 7: s = "(" + sa + " == 0.0 ? 1.0 : 0.0)"; break;
            case 8: s = "(" + sa + " > 0.0 ? 1.0 : 0.0)"; break;
            case 9: s = "(" + sa + " >= 0.0 ? 1.0 : 0.0)"; break;
            case 10: s = "(" + sa + " != 0.0 ? 1.0 : 0.0)"; break;
            case 11: s = "frac(" + sa + ")"; break;
            case 12: s = "trunc(" + sa + ")"; break;
            case 13: s = "floor(" + sa + ")"; break;
            case 14: s = "exp2(" + sa + ")"; break;
            case 15: s = "XenosClampInf(log2(" + sa + "))"; break;
            case 16: s = "log2(" + sa + ")"; break;
            case 17: s = "XenosClampInf(1.0 / " + sa + ")"; break;
            case 18: s = "XenosZeroInf(1.0 / " + sa + ")"; break;
            case 19: s = "(1.0 / " + sa + ")"; break;
            case 20: s = "XenosClampInf(rsqrt(" + sa + "))"; break;
            case 21: s = "XenosZeroInf(rsqrt(" + sa + "))"; break;
            case 22: s = "rsqrt(" + sa + ")"; break;
            case 23: s = "max(" + sa + ", " + sb + ")"; break;      // maxas (a0 below)
            case 24: s = "max(" + sa + ", " + sb + ")"; break;      // maxasf
            case 25: s = sa + " - " + sb; break;
            case 26: s = sa + " - ps"; break;
            case 27: line() << "bool sp = " << sa << " == 0.0;\n"; s = "(sp ? 0.0 : 1.0)"; break;
            case 28: line() << "bool sp = " << sa << " != 0.0;\n"; s = "(sp ? 0.0 : 1.0)"; break;
            case 29: line() << "bool sp = " << sa << " > 0.0;\n"; s = "(sp ? 0.0 : 1.0)"; break;
            case 30: line() << "bool sp = " << sa << " >= 0.0;\n"; s = "(sp ? 0.0 : 1.0)"; break;
            case 31: line() << "bool sp = " << sa << " == 1.0;\n"; s = "(sp ? 0.0 : (" + sa + " == 0.0 ? 1.0 : " + sa + "))"; break;
            case 32: line() << "bool sp = " << sa << " - 1.0 <= 0.0;\n"; s = "(sp ? 0.0 : " + sa + " - 1.0)"; break;
            case 33: line() << "bool sp = false;\n"; s = "3.402823466e+38"; break;
            case 34: line() << "bool sp = " << sa << " == 0.0;\n"; s = sa; break;
            case 35: case 36: case 37: case 38: case 39: {   // kills_*
                if (!pixel_) throw Unsupported{"kill in a vertex shader"};
                static const char* const cmp[] = {"== 0.0", "> 0.0", ">= 0.0", "!= 0.0", "== 1.0"};
                line() << "bool sk = " << sa << " " << cmp[a.sop - 35] << ";\n";
                line() << "if (sk) discard;\n";
                s = "(sk ? 1.0 : 0.0)";
                break;
            }
            case 40: s = "sqrt(" + sa + ")"; break;
            case 42: case 43: s = sa + " * " + sb; break;
            case 44: case 45: s = sa + " + " + sb; break;
            case 46: case 47: s = sa + " - " + sb; break;
            case 48: s = "sin(" + sa + ")"; break;
            case 49: s = "cos(" + sa + ")"; break;
            case 50: s = "ps"; break;
            default: throw Unsupported{"scalar opcode " + std::to_string(a.sop)};
        }
        line() << "float s = " << s << ";\n";
    }
    // the results
    uint32_t vmask = a.vmask, smask = a.smask;
    if (a.export_data) {
        // an export: a component in both masks is 1; one in neither is 0 only
        // with the scalar destination's relative bit set (Xenia's ucode.h,
        // GetConstant0WriteMask) - otherwise it's left as it was. (It was
        // always zeroed: a normal or texture coordinate written a component
        // at a time kept only its last - rooftops lost the sky and the sun.)
        const uint32_t ones = vmask & smask, zeros = a.sdst_rel ? ~(vmask | smask) & 0xF : 0u;
        dest_write(a.vdst, false, true, zeros, false, "float4(0.0, 0.0, 0.0, 0.0)");
        dest_write(a.vdst, false, true, ones, false, "float4(1.0, 1.0, 1.0, 1.0)");
        vmask &= ~ones;
        smask &= ~ones;
        if (vec_used) dest_write(a.vdst, false, true, vmask, a.vclamp, "v");
        if (sca_used) dest_write(a.vdst, false, true, smask, a.sclamp, "s.xxxx");
    } else {
        if (vec_used) dest_write(a.vdst, a.vdst_rel, false, vmask, a.vclamp, "v");
        if (sca_used) dest_write(a.sdst, a.sdst_rel, false, smask, a.sclamp, "s.xxxx");
    }
    if (vec_used && a.vop >= 20 && a.vop <= 23) line() << "p0 = vp;\n";
    if (vec_used && a.vop == 29) line() << "a0 = a0_next;\n";
    if (sca_used) {
        if (a.sop >= 27 && a.sop <= 34) line() << "p0 = sp;\n";
        if (a.sop == 23) line() << "a0 = (int)clamp(floor(" << sa << " + 0.5), -256.0, 255.0);\n";
        if (a.sop == 24) line() << "a0 = (int)clamp(floor(" << sa << "), -256.0, 255.0);\n";
        line() << "ps = s;\n";
    }
    indent_--;
    line() << "}\n";
    if (a.predicated) {
        indent_--;
        line() << "}\n";
    }
}

// a fetch's destination swizzle: 3 bits a component (0-3 a component, 4: 0, 5: 1, 7: unwritten)
void fetch_dest(Emitter* e, std::ostringstream& out, const std::string& dst, uint32_t dsw, const std::string& value,
                int indent) {
    (void)e;
    for (int i = 0; i < 4; i++) {
        const uint32_t c = (dsw >> (3 * i)) & 7;
        if (c == 7) continue;
        for (int k = 0; k < indent; k++) out << "    ";
        out << dst << "." << XYZW[i] << " = ";
        if (c < 4) out << value << "." << XYZW[c];
        else if (c == 4) out << "0.0";
        else if (c == 5) out << "1.0";
        else out << "0.0";
        out << ";\n";
    }
}

void Emitter::vfetch(const uint32_t* w) {
    uses_vfetch_ = true;
    const uint32_t src = (w[0] >> 5) & 0x3F, dst = (w[0] >> 12) & 0x3F;
    const uint32_t fc = ((w[0] >> 20) & 0x1F) * 3 + ((w[0] >> 25) & 3);
    const uint32_t ssw = (w[0] >> 30) & 3;
    const uint32_t dsw = w[1] & 0xFFF;
    const bool is_signed = (w[1] >> 12) & 1, integer = (w[1] >> 13) & 1, rounded = (w[1] >> 15) & 1;
    const uint32_t format = (w[1] >> 16) & 0x3F;
    int exp_adjust = (w[1] >> 24) & 0x3F;
    if (exp_adjust & 32) exp_adjust -= 64;
    const bool mini = (w[1] >> 30) & 1, predicated = (w[1] >> 31) & 1;
    const uint32_t stride = w[2] & 0xFF;
    int32_t offset = (w[2] >> 8) & 0x7FFFFF;
    if (offset & 0x400000) offset -= 0x800000;
    const bool pred_condition = (w[2] >> 31) & 1;
    if (predicated) {
        line() << "if (p0 == " << (pred_condition ? "true" : "false") << ") {\n";
        indent_++;
    }
    line() << "{\n";
    indent_++;
    if (!mini) {
        vfetch_consts_.insert(fc);
        line() << "vf_index = (int)" << (rounded ? "round" : "floor") << "(r[" << src << "]." << XYZW[ssw] << ");\n";
        line() << "vf_const = " << fc << ";\n";
        line() << "vf_stride = " << stride << ";\n";
    }
    line() << "uint vaddr = XenosVertexAddress(vf_const, vf_index * (int)vf_stride + " << offset << ");\n";
    line() << "XenosNoZero = " << (((w[1] >> 14) & 1) ? "true" : "false") << ";\n";
    line() << "float4 f = XenosVertexFormat(vaddr, XenosVertexEndian(vf_const), " << format << ", "
           << (is_signed ? "true" : "false") << ", " << (integer ? "true" : "false") << ");\n";
    if (exp_adjust) line() << "f *= exp2(" << exp_adjust << ".0);\n";
    fetch_dest(this, body_, "r[" + std::to_string(dst) + "]", dsw, "f", indent_);
    indent_--;
    line() << "}\n";
    if (predicated) {
        indent_--;
        line() << "}\n";
    }
}

void Emitter::tfetch(const uint32_t* w) {
    const uint32_t op = w[0] & 0x1F;
    if (op != 1) throw Unsupported{"fetch opcode " + std::to_string(op)};
    const uint32_t src = (w[0] >> 5) & 0x3F, dst = (w[0] >> 12) & 0x3F, fc = (w[0] >> 20) & 0x1F;
    const bool denorm = (w[0] >> 25) & 1;
    const uint32_t ssw = (w[0] >> 26) & 0x3F, dsw = w[1] & 0xFFF;
    const bool use_reg_lod = (w[1] >> 29) & 1, predicated = (w[1] >> 31) & 1;
    const uint32_t dim = (w[2] >> 14) & 3;
    int lod_bias = (w[2] >> 2) & 0x7F;
    if (lod_bias & 0x40) lod_bias -= 0x80;
    const bool pred_condition = (w[2] >> 31) & 1;
    if (denorm) throw Unsupported{"texture fetch with unnormalized coordinates"};
    if (use_reg_lod) throw Unsupported{"texture fetch with a register's LOD"};
    textures_.insert({fc, dim});
    if (predicated) {
        line() << "if (p0 == " << (pred_condition ? "true" : "false") << ") {\n";
        indent_++;
    }
    std::string coord = "r[" + std::to_string(src) + "].";
    const int n = dim == 0 ? 1 : dim == 1 ? 2 : 3;
    for (int i = 0; i < n; i++) coord += XYZW[(ssw >> (2 * i)) & 3];
    if (dim == 3) coord = "XenosCubeDir(" + coord + ")";
    if (dim == 0) coord = "float2(" + coord + ", 0.5)";
    // the fetch's offsets (signed 5 bits, half texels): a blur's taps - left
    // out, every tap of the shadow mask's filters read the same texel
    auto off = [&](int at) { int v = (int)((w[2] >> at) & 31); return v >= 16 ? v - 32 : v; };
    const int ox = off(16), oy = off(21);
    if (dim == 1 && (ox || oy))
        coord = "XenosOffset2D(Tex2D_" + std::to_string(fc) + ", " + coord + ", float2(" + std::to_string(ox * 0.5) + ", " +
                std::to_string(oy * 0.5) + "))";
    static const char* const names[] = {"Tex1D_", "Tex2D_", "Tex3D_", "TexCube_"};
    std::string obj = std::string(names[dim]) + std::to_string(fc), samp = "Samp_" + std::to_string(fc);
    std::string bias = lod_bias ? std::to_string(lod_bias / 16.0) : std::string("0.0");
    // (SampleLevel in both: the program runs in a loop over a switch, and fxc
    // refuses gradient operations - Sample, SampleBias - in divergent loops,
    // X4014. The textures have one level for now.)
    // (outside loops, in straight or structured code: the hardware's level
    // of detail, so the textures' mip levels are used - without them distant
    // surfaces sparkle and shimmer. In a loop, or with no_gradients (fxc
    // refused the shader), the top level.)
    const bool grad = pixel_ && !t_no_gradients && (linear_ || (grad_ok_ && loop_level_ == 0));
    std::string call = grad ? obj + ".SampleBias(" + samp + ", " + coord + ", " + bias + ")"
                            : obj + ".SampleLevel(" + samp + ", " + coord + ", 0.0)";
    line() << "{\n";
    indent_++;
    line() << "float4 t = " << (!pixel_ || getenv("VEGAS_OLD_SWIZZLE") ? "XenosTextureSwizzle(" : "XenosTex(") << call << ", " << fc << ");\n";
    // (kept in locals and written at the end: a UAV write in deeply nested
    // branches fails, X3705, "flattened ... contains side effects")
    if (pixel_ && probe_on() && probe_fetches_ < 8) line() << "probe_t[" << probe_fetches_++ << "] = t;\n";
    fetch_dest(this, body_, "r[" + std::to_string(dst) + "]", dsw, "t", indent_);
    indent_--;
    line() << "}\n";
    if (predicated) {
        indent_--;
        line() << "}\n";
    }
}

// the shared declarations and helpers every shader starts with
const char* const PRELUDE = R"(// translated from Xenos microcode (port/gpu/xenos_shader.cpp)
cbuffer XenosConstants : register(b0) { float4 C[256]; };
cbuffer XenosState : register(b1) { uint4 Bools[2]; uint4 Loops[8]; uint4 Fetch[48]; float4 NdcScale; float4 NdcOffset; float4 AlphaTest; };
ByteAddressBuffer Memory : register(t0);
ByteAddressBuffer VRing : register(t40);     // (vertex data that changes each frame: addresses with bit 28)
struct XenosInterp { float4 pos : SV_Position; float4 o[16] : TEXCOORD0; };

uint XenosFetchDword(uint k) { return Fetch[k >> 2][k & 3]; }
bool XenosBool(uint i) { return (Bools[i >> 7][(i >> 5) & 3] >> (i & 31)) & 1; }
float XenosClampInf(float x) { return isinf(x) ? (x < 0.0 ? -3.402823466e+38 : 3.402823466e+38) : x; }
float XenosZeroInf(float x) { return isinf(x) ? 0.0 : x; }
float4 XenosCube(float4 a, float4 b) {
    // The cube instruction takes the direction as a.zzxy, b.yxzz (the compiler's swizzles: x is a.z,
    // y is b.x, z is a.x) and gives (T, S, 2 * major axis, face), D3D's face order (+X -X +Y -Y +Z -Z).
    // (Unchecked against a real cube-mapped draw yet.)
    float3 d = float3(a.z, b.x, a.x), ad = abs(d);
    float face, ma, sc, tc;
    if (ad.z >= ad.x && ad.z >= ad.y) { ma = d.z; face = d.z < 0.0 ? 5.0 : 4.0; sc = d.z < 0.0 ? -d.x : d.x; tc = -d.y; }
    else if (ad.y >= ad.x) { ma = d.y; face = d.y < 0.0 ? 3.0 : 2.0; sc = d.x; tc = d.y < 0.0 ? -d.z : d.z; }
    else { ma = d.x; face = d.x < 0.0 ? 1.0 : 0.0; sc = d.x < 0.0 ? d.z : -d.z; tc = -d.y; }
    return float4(tc, sc, 2.0 * abs(ma), face);
}
float3 XenosCubeDir(float3 c) {
    // a cube fetch's coordinates (T and S scaled into [1, 2] by the shader, the face) as a direction
    float t = (c.x - 1.5) * 2.0, s = (c.y - 1.5) * 2.0;
    uint f = (uint)round(c.z);
    if (f == 0) return float3(1.0, -t, -s);
    if (f == 1) return float3(-1.0, -t, s);
    if (f == 2) return float3(s, 1.0, t);
    if (f == 3) return float3(s, -1.0, -t);
    if (f == 4) return float3(s, -t, 1.0);
    return float3(-s, -t, -1.0);
}
float XenosSignedTexel(float u, float m) {
    // (a texel stored as unsigned bits, read as two's complement: m 255 or 65535)
    float h = (m + 1.0) * 0.5, b = round(u * m);
    return max((b >= h ? b - m - 1.0 : b) / (h - 1.0), -1.0);
}
float2 XenosOffset2D(Texture2D t, float2 c, float2 texels) {
    uint w, h;
    t.GetDimensions(w, h);
    return c + texels / float2(max(w, 1u), max(h, 1u));
}
// (the fetch constant's signs, exponent and swizzle worked out on the CPU per
// draw: a 4x4 matrix and an offset, plus the rare signed and gamma
// components. Decoding them from the fetch constant here cost some 70
// instructions per texture fetch - most of a pixel shader's work.)
cbuffer XenosTex : register(b3) { float4 TexRow[128]; float4 TexK[32]; float4 TexSignM[32]; float4 TexGamma[32]; };
float4 XenosTex(float4 v, uint fc) {
    float4 m = TexSignM[fc];
    if (any(m != 0.0)) {
        float4 h = (m + 1.0) * 0.5, b = round(v * m);
        float4 sv = max((b >= h ? b - m - 1.0 : b) / max(h - 1.0, 1.0), -1.0);
        v = m != 0.0 ? sv : v;
    }
    float4 g = TexGamma[fc];
    if (any(g != 0.0)) v = g != 0.0 ? pow(max(v, 0.0), 2.2) : v;
    return float4(dot(TexRow[fc * 4], v), dot(TexRow[fc * 4 + 1], v), dot(TexRow[fc * 4 + 2], v), dot(TexRow[fc * 4 + 3], v)) + TexK[fc];
}
float4 XenosTextureSwizzle(float4 v, uint fc) {
    // the fetch constant's per-component signs (signed, unsigned biased, gamma)
    // and exponent bias: normal maps fetched as signed read 0 to 1 without them
    uint d0 = XenosFetchDword(fc * 6), fmt = XenosFetchDword(fc * 6 + 1) & 0x3F;
    float m = fmt == 26 ? 65535.0 : ((fmt == 7 || (fmt >= 22 && fmt <= 23) || (fmt >= 27 && fmt <= 38)) ? 0.0 : 255.0);
    [unroll] for (int k = 0; k < 4; k++) {
        uint sg = (d0 >> (2 + 2 * k)) & 3;
        // (AlphaTest.w: the renderer's test switches - 1 decode gamma
        // textures, 2 leave biased ones unbiased; F9 / F10 in the window)
        uint sw = (uint)AlphaTest.w;
        if (sg == 1 && m != 0.0) v[k] = XenosSignedTexel(v[k], m);
        else if (sg == 2 && (sw & 2) == 0) v[k] = v[k] * 2.0 - 1.0;
        else if (sg == 3 && (sw & 1) != 0) v[k] = pow(max(v[k], 0.0), 2.2);
    }
    int e = (int)((XenosFetchDword(fc * 6 + 3) >> 13) & 0x3F);
    if (e >= 32) e -= 64;
    if (e != 0) v *= exp2((float)e);
    uint s = (XenosFetchDword(fc * 6 + 3) >> 1) & 0xFFF;
    float4 o;
    [unroll] for (int i = 0; i < 4; i++) {
        uint c = (s >> (3 * i)) & 7;
        o[i] = c < 4 ? v[c] : (c == 5 ? 1.0 : 0.0);
    }
    return o;
}
uint XenosVertexAddress(uint fc, int dwords) { return (XenosFetchDword(fc * 2) & 0xFFFFFFFC) + (uint)(dwords * 4); }
uint XenosVertexEndian(uint fc) { return XenosFetchDword(fc * 2 + 1) & 3; }
uint XenosSwap(uint v, uint endian) {
    if (endian == 1) return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
    if (endian == 2) return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
    if (endian == 3) return (v << 16) | (v >> 16);
    return v;
}
uint XenosLoad(uint addr, uint endian) {
    return XenosSwap((addr & 0x10000000u) != 0 ? VRing.Load(addr & 0x0FFFFFFFu) : Memory.Load(addr), endian);
}
static bool XenosNoZero = false;   // (the fetch's signed mode: (2s+1)/(2^n-1), no exact zero)
float XenosNorm(uint v, uint bits, bool sgn, bool integer) {
    if (sgn) {
        int s = (int)(v << (32 - bits)) >> (32 - bits);
        if (integer) return (float)s;
        if (XenosNoZero) return ((float)s * 2.0 + 1.0) / (float)((1u << bits) - 1);
        return max((float)s / (float)((1u << (bits - 1)) - 1), -1.0);
    }
    return integer ? (float)v : (float)v / (float)((bits == 32) ? 4294967295.0 : (float)((1u << bits) - 1));
}
float4 XenosVertexFormat(uint addr, uint e, uint format, bool sgn, bool integer) {
    uint a = XenosLoad(addr, e);
    switch (format) {
    case 6:  return float4(XenosNorm(a & 0xFF, 8, sgn, integer), XenosNorm((a >> 8) & 0xFF, 8, sgn, integer),
                           XenosNorm((a >> 16) & 0xFF, 8, sgn, integer), XenosNorm(a >> 24, 8, sgn, integer));
    case 7:  return float4(XenosNorm(a & 0x3FF, 10, sgn, integer), XenosNorm((a >> 10) & 0x3FF, 10, sgn, integer),
                           XenosNorm((a >> 20) & 0x3FF, 10, sgn, integer), XenosNorm(a >> 30, 2, sgn, integer));
    case 10: return float4(XenosNorm(a & 0xFF, 8, sgn, integer), XenosNorm((a >> 8) & 0xFF, 8, sgn, integer), 0.0, 1.0);
    // (the names list the components from the top bits: 10_11_11 is x 11 bits,
    // y 11, z 10 from the bottom - Xenia's vertex fetch. They were swapped.)
    case 16: return float4(XenosNorm(a & 0x7FF, 11, sgn, integer), XenosNorm((a >> 11) & 0x7FF, 11, sgn, integer),
                           XenosNorm(a >> 22, 10, sgn, integer), 1.0);
    case 17: return float4(XenosNorm(a & 0x3FF, 10, sgn, integer), XenosNorm((a >> 10) & 0x7FF, 11, sgn, integer),
                           XenosNorm(a >> 21, 11, sgn, integer), 1.0);
    case 25: return float4(XenosNorm(a & 0xFFFF, 16, sgn, integer), XenosNorm(a >> 16, 16, sgn, integer), 0.0, 1.0);
    case 26: { uint b = XenosLoad(addr + 4, e);
               return float4(XenosNorm(a & 0xFFFF, 16, sgn, integer), XenosNorm(a >> 16, 16, sgn, integer),
                             XenosNorm(b & 0xFFFF, 16, sgn, integer), XenosNorm(b >> 16, 16, sgn, integer)); }
    case 31: return float4(f16tof32(a & 0xFFFF), f16tof32(a >> 16), 0.0, 1.0);
    case 32: { uint b = XenosLoad(addr + 4, e);
               return float4(f16tof32(a & 0xFFFF), f16tof32(a >> 16), f16tof32(b & 0xFFFF), f16tof32(b >> 16)); }
    case 33: return float4(XenosNorm(a, 32, sgn, integer), 0.0, 0.0, 1.0);
    case 34: return float4(XenosNorm(a, 32, sgn, integer), XenosNorm(XenosLoad(addr + 4, e), 32, sgn, integer), 0.0, 1.0);
    case 35: return float4(XenosNorm(a, 32, sgn, integer), XenosNorm(XenosLoad(addr + 4, e), 32, sgn, integer),
                           XenosNorm(XenosLoad(addr + 8, e), 32, sgn, integer), XenosNorm(XenosLoad(addr + 12, e), 32, sgn, integer));
    case 36: return float4(asfloat(a), 0.0, 0.0, 1.0);
    case 37: return float4(asfloat(a), asfloat(XenosLoad(addr + 4, e)), 0.0, 1.0);
    case 38: return float4(asfloat(a), asfloat(XenosLoad(addr + 4, e)), asfloat(XenosLoad(addr + 8, e)), asfloat(XenosLoad(addr + 12, e)));
    case 57: return float4(asfloat(a), asfloat(XenosLoad(addr + 4, e)), asfloat(XenosLoad(addr + 8, e)), 1.0);
    default: return float4(0.0, 0.0, 0.0, 1.0);
    }
    return float4(0.0, 0.0, 0.0, 1.0);   // (fxc wants a return after the switch: X3507)
}
)";

// an exec's instructions (under its condition, if it has one)
void Emitter::exec_block(const CfInstr& c) {
    std::string cond;
    switch (c.op) {
        case CfInstr::CondExec: case CfInstr::CondExecEnd:
            cond = std::string(c.condition ? "" : "!") + "XenosBool(" + std::to_string(c.bool_index) + ")";
            break;
        case CfInstr::CondPredExec: case CfInstr::CondPredExecEnd: case CfInstr::CondExecPredClean:
        case CfInstr::CondExecPredCleanEnd:
            cond = std::string("p0 == ") + (c.condition ? "true" : "false");
            break;
        default:
            break;
    }
    if (!cond.empty()) {
        line() << "if (" << cond << ") {\n";
        indent_++;
    }
    for (uint32_t k = 0; k < c.count; k++) {
        const uint32_t slot = c.address + k;
        if ((slot + 1) * 3 > count_) throw Unsupported{"exec past the end"};
        const uint32_t* w = words_ + slot * 3;
        if ((c.serialize >> (2 * k)) & 1) {
            if ((w[0] & 0x1F) == 0) vfetch(w);
            else tfetch(w);
        } else {
            alu(w);
        }
    }
    if (!cond.empty()) {
        indent_--;
        line() << "}\n";
    }
}

std::string Emitter::jump_condition(const CfInstr& c) {
    return c.unconditional ? "true"
           : c.is_predicated ? std::string("p0 == ") + (c.condition ? "true" : "false")
                             : std::string(c.condition ? "" : "!") + "XenosBool(" + std::to_string(c.bool_index) + ")";
}

// The control flow rebuilt as structured code: forward jumps as if (and a
// jump over an else as if/else), loop_start..loop_end as a for. A shader the
// GPU runs this way does only the work it needs; as a loop over its blocks it
// checked every block on every pass. Anything else - a jump back, a call, a
// jump out of a block - falls back to that loop (false).
bool Emitter::region(size_t begin, size_t end, bool& may_end) {
    const std::vector<CfInstr>& cf = *cf_;
    may_end = false;
    int opened = 0;                                  // (if (!done) blocks after something that may end the program)
    for (size_t i = begin; i < end;) {
        const CfInstr& c = cf[i];
        if (is_exec(c)) {
            exec_block(c);
            if (is_end(c)) {
                if (loop_level_ > 0) return false;
                line() << "done = true;\n";
                may_end = true;
                // (what follows runs only when jumped to - it's inside a region of its own then; here, nothing)
                for (; opened > 0; opened--) { indent_--; line() << "}\n"; }
                return true;
            }
            i++;
            continue;
        }
        switch (c.op) {
            case CfInstr::Nop: case CfInstr::Alloc: case CfInstr::MarkVsFetchDone:
                i++;
                continue;
            case CfInstr::CondJmp: {
                const size_t t = c.address;
                if (t <= i || t > end) return false;
                const std::string jc = jump_condition(c);
                // (then ... jmp E | else ... E: an if/else)
                size_t else_end = 0;
                if (t - 1 > i) {
                    const CfInstr& last = cf[t - 1];
                    if (last.op == CfInstr::CondJmp && last.unconditional && last.address > t && last.address <= end) else_end = last.address;
                }
                bool m1 = false, m2 = false;
                line() << "if (!(" << jc << ")) {\n";
                indent_++;
                if (!region(i + 1, else_end ? t - 1 : t, m1)) return false;
                indent_--;
                if (else_end) {
                    line() << "} else {\n";
                    indent_++;
                    if (!region(t, else_end, m2)) return false;
                    indent_--;
                }
                line() << "}\n";
                i = else_end ? else_end : t;
                if (m1 || m2) {
                    may_end = true;
                    line() << "if (!done) {\n";
                    indent_++;
                    opened++;
                }
                continue;
            }
            case CfInstr::LoopStart: {
                // its loop_end: the next at this depth, looping back to just after the start
                size_t j = i + 1;
                for (int depth = 0; j < end; j++) {
                    if (cf[j].op == CfInstr::LoopStart) depth++;
                    else if (cf[j].op == CfInstr::LoopEnd) { if (depth == 0) break; depth--; }
                }
                if (j >= end || cf[j].address != i + 1 || (c.address != j + 1 && c.address != j)) return false;
                const CfInstr& e = cf[j];
                const std::string v = "L" + std::to_string(loop_level_);
                line() << "{\n";
                indent_++;
                line() << "int " << v << "s = aL;\n";
                line() << "uint " << v << "c = Loops[" << c.bool_index / 4 << "][" << c.bool_index % 4 << "];\n";
                line() << "aL = (int)((" << v << "c >> 8) & 0xFF);\n";
                line() << "[loop] for (uint " << v << " = 0; " << v << " < (" << v << "c & 0xFF); " << v << "++) {\n";
                indent_++;
                loop_level_++;
                bool m = false;
                const bool ok = region(i + 1, j, m);
                loop_level_--;
                if (!ok || m) return false;
                line() << "aL += int8_t_((" << v << "c >> 16) & 0xFF);\n";
                if (e.is_predicated) line() << "if (p0 == " << (e.condition ? "true" : "false") << ") break;\n";
                indent_--;
                line() << "}\n";
                line() << "aL = " << v << "s;\n";
                indent_--;
                line() << "}\n";
                i = j + 1;
                continue;
            }
            default:
                return false;                         // (calls, returns, a loop_end on its own)
        }
    }
    for (; opened > 0; opened--) { indent_--; line() << "}\n"; }
    return true;
}

std::string Emitter::run() {
    // the control flow: two instructions a slot, up to the first slot an exec runs
    std::vector<CfInstr> cf = decode_control_flow(words_, count_);
    if (cf.empty()) throw Unsupported{"no control flow"};
    // Most shaders run their execs in order and end: those are written as
    // straight code. (fxc fails on some of the loop-over-a-switch form with
    // an internal error, and allows no gradients - Sample - in it.)
    linear_ = true;
    for (const CfInstr& c : cf)
        if (!is_exec(c) && c.op != CfInstr::Nop && c.op != CfInstr::Alloc && c.op != CfInstr::MarkVsFetchDone) linear_ = false;
    if (linear_) indent_ = 1;
    if (!linear_ && !getenv("VEGAS_NO_STRUCTURED")) {
        cf_ = &cf;
        indent_ = 1;
        grad_ok_ = true;
        bool may_end = false;
        bool ok = false;
        try { ok = region(0, cf.size(), may_end); } catch (const Unsupported&) { ok = false; }
        if (ok) {
            structured_ = true;
        } else {
            grad_ok_ = false;
            body_.str("");
            body_.clear();
            textures_.clear();
            vfetch_consts_.clear();
            uses_vfetch_ = false;
            uses_depth_ = false;
            probe_fetches_ = 0;
            indent_ = 3;
        }
    }
    for (size_t i = 0; i < cf.size() && !structured_; i++) {
        const CfInstr& c = cf[i];
        if (linear_ && !is_exec(c)) continue;
        if (!linear_) {
            line() << "case " << i << ":\n";
            indent_++;
        }
        std::string cond;
        switch (c.op) {
            case CfInstr::CondExec: case CfInstr::CondExecEnd:
                cond = std::string(c.condition ? "" : "!") + "XenosBool(" + std::to_string(c.bool_index) + ")";
                break;
            case CfInstr::CondPredExec: case CfInstr::CondPredExecEnd: case CfInstr::CondExecPredClean:
            case CfInstr::CondExecPredCleanEnd:
                cond = std::string("p0 == ") + (c.condition ? "true" : "false");
                break;
            default:
                break;
        }
        if (is_exec(c)) {
            if (!cond.empty()) {
                line() << "if (" << cond << ") {\n";
                indent_++;
            }
            for (uint32_t k = 0; k < c.count; k++) {
                const uint32_t slot = c.address + k;
                if ((slot + 1) * 3 > count_) throw Unsupported{"exec past the end"};
                const uint32_t* w = words_ + slot * 3;
                if ((c.serialize >> (2 * k)) & 1) {
                    if ((w[0] & 0x1F) == 0) vfetch(w);
                    else tfetch(w);
                } else {
                    alu(w);
                }
            }
            if (!cond.empty()) {
                indent_--;
                line() << "}\n";
            }
            if (linear_) {
                if (is_end(c)) break;
                continue;
            }
            if (is_end(c)) line() << "done = true; break;\n";
            else line() << "pc = " << i + 1 << "; break;\n";
        } else {
            switch (c.op) {
                case CfInstr::Nop: case CfInstr::Alloc: case CfInstr::MarkVsFetchDone:
                    line() << "pc = " << i + 1 << "; break;\n";
                    break;
                case CfInstr::CondJmp: case CfInstr::CondCall: {
                    std::string jc = c.unconditional ? "true"
                                     : c.is_predicated ? std::string("p0 == ") + (c.condition ? "true" : "false")
                                                       : std::string(c.condition ? "" : "!") + "XenosBool(" + std::to_string(c.bool_index) + ")";
                    if (c.op == CfInstr::CondCall)
                        line() << "if (" << jc << ") { call_stack[call_depth++ & 3] = " << i + 1 << "; pc = " << c.address
                               << "; } else pc = " << i + 1 << "; break;\n";
                    else
                        line() << "pc = (" << jc << ") ? " << c.address << " : " << i + 1 << "; break;\n";
                    break;
                }
                case CfInstr::Return:
                    line() << "if (call_depth > 0) pc = call_stack[--call_depth & 3]; else done = true; break;\n";
                    break;
                case CfInstr::LoopStart:
                    // the loop constant: count (byte 0), start (byte 1), step (byte 2)
                    line() << "{ uint lc = Loops[" << c.bool_index / 4 << "][" << c.bool_index % 4 << "];\n";
                    line() << "  loop_depth++; loop_count[loop_depth & 3] = lc & 0xFF; loop_iter[loop_depth & 3] = 0;\n";
                    line() << "  aL = (int)((lc >> 8) & 0xFF); loop_step[loop_depth & 3] = (int)(int8_t_((lc >> 16) & 0xFF));\n";
                    line() << "  pc = (loop_count[loop_depth & 3] == 0) ? " << c.address << " : " << i + 1 << "; }\n";
                    line() << "if (pc == " << c.address << ") loop_depth--; break;\n";
                    break;
                case CfInstr::LoopEnd: {
                    std::string brk = c.is_predicated ? std::string("p0 == ") + (c.condition ? "true" : "false") : "false";
                    line() << "loop_iter[loop_depth & 3]++; aL += loop_step[loop_depth & 3];\n";
                    line() << "if (!(" << brk << ") && loop_iter[loop_depth & 3] < loop_count[loop_depth & 3]) pc = "
                           << c.address << "; else { loop_depth--; pc = " << i + 1 << "; } break;\n";
                    break;
                }
                default:
                    throw Unsupported{"control flow opcode " + std::to_string((int)c.op)};
            }
        }
        indent_--;
    }

    std::ostringstream out;
    out << PRELUDE;
    out << "int int8_t_(uint v) { return (int)(v << 24) >> 24; }\n";
    for (const auto& [fc, dim] : textures_) {
        // (a 1D texture is bound as a 2D one, one texel high)
        static const char* const types[] = {"Texture2D", "Texture2D", "Texture3D", "TextureCube"};
        static const char* const names[] = {"Tex1D_", "Tex2D_", "Tex3D_", "TexCube_"};
        out << types[dim] << " " << names[dim] << fc << " : register(t" << fc + 1 << ");\n";
        out << "SamplerState Samp_" << fc << " : register(s" << fc << ");\n";
    }
    if (pixel_) {
        out << "struct XenosPixelOut { float4 c[4] : SV_Target0;" << (uses_depth_ ? " float depth : SV_Depth;" : "") << " };\n";
        // (the pixel probe: in a dumped frame, one pixel's inputs, texels and
        // colour for every draw, read back for checking against the interpreter)
        // (only with VEGAS_PROBE: a pixel shader that may write to a UAV is
        // shaded before the depth test - every hidden layer too)
        if (probe_on()) {
            out << "cbuffer XenosProbe : register(b2) { uint4 ProbeInfo; };\n";
            out << "RWStructuredBuffer<float4> Probe : register(u4);\n";
        }
        out << "XenosPixelOut main(XenosInterp input) {\n";
        out << "    float4 r[64];\n";
        // (two loops: ?: evaluates both sides in HLSL, and input.o[16..63] is out of bounds, X3504)
        out << "    [unroll] for (int i = 0; i < 16; i++) r[i] = input.o[i];\n";
        if (probe_on()) {
            out << "    bool probe = ProbeInfo.z != 0 && all(uint2(input.pos.xy) == ProbeInfo.xy); uint pb = ProbeInfo.w * 32;\n";
            out << "    float4 probe_t[8] = { (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0, (float4)0 };\n";
        }
        out << "    [unroll] for (int j = 16; j < 64; j++) r[j] = float4(0.0, 0.0, 0.0, 0.0);\n";
        out << "    float4 oC[4] = { float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0), float4(0.0, 0.0, 0.0, 0.0) };\n";
        out << "    float4 oDepth4 = input.pos.zzzz;\n";
    } else {
        out << "XenosInterp main(uint vertex_id : SV_VertexID) {\n";
        // (precise: the same position from every shader that computes it. A
        // depth pre-pass and the colour pass after it test GEQUAL against the
        // depth the first one wrote; fxc reassociating the two programs'
        // arithmetic differently left pixels failing that test - flickering
        // walls while the camera moves)
        out << "    precise float4 r[64];\n";
        out << "    [unroll] for (int i = 0; i < 64; i++) r[i] = float4(0.0, 0.0, 0.0, 0.0);\n";
        out << "    r[0].x = (float)vertex_id;\n";
        out << "    precise float4 oPos = float4(0.0, 0.0, 0.0, 1.0);\n    float4 oPts = float4(0.0, 0.0, 0.0, 0.0);\n";
        out << "    float4 oInterp[16];\n";
        out << "    [unroll] for (int k = 0; k < 16; k++) oInterp[k] = float4(0.0, 0.0, 0.0, 0.0);\n";
        out << "    int vf_index = 0; uint vf_const = 0, vf_stride = 0;\n";
    }
    out << (pixel_ ? "    " : "    precise ") << "float ps = 0.0;\n    bool p0 = false; int a0 = 0; int aL = 0;\n";
    out << "    uint call_stack[4]; int call_depth = 0;\n";
    out << "    uint loop_count[4], loop_iter[4]; int loop_step[4]; int loop_depth = -1;\n";
    out << "    uint pc = 0; bool done = false;\n";
    if (linear_ || structured_) {
        out << body_.str();
    } else {
        // (the next pc in its own variable: fxc fails with an internal error,
        // "l-value expected", on assigning the switch's own selector inside it)
        std::string body = body_.str();
        for (const char* from : {"pc = ", "pc == "}) {
            const std::string f = from, t = "n" + f;
            for (size_t at = 0; (at = body.find(f, at)) != std::string::npos;) {
                if (at > 0 && (isalnum((unsigned char)body[at - 1]) || body[at - 1] == '_')) { at += f.size(); continue; }
                body.replace(at, f.size(), t);
                at += t.size();
            }
        }
        // (and no switch at all: fxc fails on assignments in a switch's cases in
        // a loop, whatever the variable. The cases become an if chain, their
        // trailing "break;"s dropped: done = true ends the loop.)
        // (the blocks in order, each run when pc reaches it, in one pass: a
        // jump forward runs on in the same pass, and only a jump back - a
        // loop - takes another. As an if/else chain each block cost a pass
        // of its own through every comparison, and the GPU spent most of the
        // frame there.)
        std::istringstream lines(body);
        std::ostringstream chain;
        bool open = false;
        long last = 0;
        for (std::string ln; std::getline(lines, ln);) {
            const size_t c = ln.find_first_not_of(' ');
            if (c != std::string::npos && ln.compare(c, 5, "case ") == 0 && ln.back() == ':') {
                const std::string n = ln.substr(c + 5, ln.size() - c - 6);
                if (open) chain << "                pc = npc;\n            }\n";
                chain << "            if (!done && pc == " << n << ") {\n";
                chain << "                npc = pc + 1;\n";
                last = std::max(last, atol(n.c_str()));
                open = true;
                continue;
            }
            const std::string brk = " break;";
            if (ln.size() >= brk.size() && ln.compare(ln.size() - brk.size(), brk.size(), brk) == 0) ln.resize(ln.size() - brk.size());
            if (ln.find_first_not_of(' ') != std::string::npos) chain << ln << "\n";
        }
        if (open) chain << "                pc = npc;\n            }\n";
        chain << "            if (pc > " << last << ") done = true;\n";
        out << "    [loop] for (uint guard = 0; guard < 65536 && !done; guard++) {\n";
        out << "        uint npc = pc;\n";
        out << chain.str();
        out << "    }\n";
    }
    if (pixel_) {
        if (probe_on()) {
            out << "    if (probe) {\n";
            out << "        [unroll] for (int q = 0; q < 16; q++) Probe[pb + q] = input.o[q];\n";
            out << "        [unroll] for (int u = 0; u < 8; u++) Probe[pb + 16 + u] = probe_t[u];\n";
            out << "        Probe[pb + 24] = oC[0]; Probe[pb + 25] = float4(1.0, input.pos.xy, input.pos.z);\n";
            out << "    }\n";
        }
        // the alpha test (RB_COLORCONTROL): reference, function, on
        out << "    if (AlphaTest.z != 0.0) {\n";
        out << "        float a = oC[0].w, ref = AlphaTest.x; uint f = (uint)AlphaTest.y; bool passed = true;\n";
        out << "        if (f == 0) passed = false; else if (f == 1) passed = a < ref; else if (f == 2) passed = a == ref;\n";
        out << "        else if (f == 3) passed = a <= ref; else if (f == 4) passed = a > ref; else if (f == 5) passed = a != ref;\n";
        out << "        else if (f == 6) passed = a >= ref;\n";
        out << "        if (!passed) discard;\n";
        out << "    }\n";
        out << "    XenosPixelOut o;\n";
        out << "    o.c = oC;" << (uses_depth_ ? " o.depth = oDepth4.x;" : "") << "\n";
        out << "    return o;\n";
    } else {
        out << "    XenosInterp o;\n";
        out << "    precise float W = NdcScale.w != 0.0 ? oPos.w : 1.0;\n";
        out << "    precise float4 P = float4(oPos.xyz * NdcScale.xyz + NdcOffset.xyz * W, W);\n    o.pos = P;\n";
        out << "    o.o = oInterp;\n";
        out << "    return o;\n";
    }
    out << "}\n";
    (void)uses_vfetch_;
    return out.str();
}

}  // namespace

std::vector<CfInstr> decode_control_flow(const uint32_t* words, size_t count) {
    std::vector<CfInstr> cf;
    size_t end = count / 3;
    for (size_t slot = 0; slot < end; slot++) {
        auto [a, b] = decode_cf_pair(words + slot * 3);
        for (const CfInstr& c : {a, b}) {
            cf.push_back(c);
            if (is_exec(c) && c.count && c.address < end) end = c.address;
        }
    }
    // (the last real instruction ends the program: trailing nops and allocs after it are padding)
    return cf;
}

// The registers as 64 variables of their own rather than an array: fxc,
// optimizing little or not at all (big shaders take it minutes otherwise),
// kept the array as an indexable temporary - memory, not registers - and every
// register access in every shader went through it; the GPU's frame was mostly
// that. (A shader addressing registers relative to aL keeps the array.)
std::string scalar_registers(std::string s) {
    if (s.find("r[(") != std::string::npos) return s;
    auto replace_all = [&](const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    };
    std::string decl = "    float4 r0";
    for (int i = 1; i < 64; i++) decl += ", r" + std::to_string(i);
    decl += ";\n";
    std::string zero;
    for (int i = 0; i < 64; i++) zero += "    r" + std::to_string(i) + " = float4(0.0, 0.0, 0.0, 0.0);\n";
    std::string first16, rest;
    for (int i = 0; i < 16; i++) first16 += "    r" + std::to_string(i) + " = input.o[" + std::to_string(i) + "];\n";
    for (int i = 16; i < 64; i++) rest += "    r" + std::to_string(i) + " = float4(0.0, 0.0, 0.0, 0.0);\n";
    replace_all("    float4 r[64];\n    [unroll] for (int i = 0; i < 16; i++) r[i] = input.o[i];\n", decl + first16);
    replace_all("    [unroll] for (int j = 16; j < 64; j++) r[j] = float4(0.0, 0.0, 0.0, 0.0);\n", rest);
    replace_all("    float4 r[64];\n    [unroll] for (int i = 0; i < 64; i++) r[i] = float4(0.0, 0.0, 0.0, 0.0);\n", decl + zero);
    replace_all("    precise float4 r[64];\n    [unroll] for (int i = 0; i < 64; i++) r[i] = float4(0.0, 0.0, 0.0, 0.0);\n",
                "    precise " + decl.substr(4) + zero);
    if (s.find("r[i]") != std::string::npos || s.find("r[j]") != std::string::npos || s.find("float4 r[64]") != std::string::npos) return s;   // (not the expected layout: as it was)
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == 'r' && i + 1 < s.size() && s[i + 1] == '[' && (i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '_'))) {
            size_t j = i + 2;
            while (j < s.size() && isdigit((unsigned char)s[j])) j++;
            if (j > i + 2 && j < s.size() && s[j] == ']') {
                out += 'r';
                out.append(s, i + 2, j - (i + 2));
                i = j;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

// The interpolants: as many as the vertex shader writes, or the pixel shader
// reads - not 16 always. Sixteen float4s out of every vertex and into every
// pixel cost the GPU most of the scene's time (thousands of small draws, each
// paying for 64 interpolated values a vertex and a pixel). Both declare the
// first N, so a pair's registers line up; a pixel shader reading past what its
// vertex shader wrote reads nothing written there, as on the console.
std::string trim_interpolants(std::string s, bool pixel) {
    // (scanned without the registers' declaration)
    std::string body = s;
    if (size_t d = body.find("    float4 r0, r1"); d != std::string::npos) body.erase(d, body.find('\n', d) - d);
    auto max_index = [&](const std::string& prefix, int limit, const char* skip) {
        const std::string& s = body;
        int best = -1;
        for (size_t at = 0; (at = s.find(prefix, at)) != std::string::npos; at += prefix.size()) {
            if (at > 0 && (isalnum((unsigned char)s[at - 1]) || s[at - 1] == '_' || s[at - 1] == '.')) continue;
            size_t j = at + prefix.size();
            int v = 0, digits = 0;
            while (j < s.size() && isdigit((unsigned char)s[j])) { v = v * 10 + (s[j] - '0'); j++; digits++; }
            if (!digits || (j < s.size() && (isalnum((unsigned char)s[j]) || s[j] == '_'))) continue;
            if (skip && s.compare(j, strlen(skip), skip) == 0) continue;     // (the inputs' own copies)
            if (v < limit) best = std::max(best, v);
        }
        return best;
    };
    int n;
    if (pixel) {
        if (s.find("r[") != std::string::npos && s.find("float4 r[64]") != std::string::npos) return s;   // (registers as an array: all 16)
        // (an input is a register component read before anything writes it:
        // the body in program order, each mention a read of its swizzle's
        // components or a write of its mask's)
        n = 0;
        uint32_t written[16] = {}, read_first = 0;
        size_t at = body.find("input.o[15]");
        at = at == std::string::npos ? 0 : body.find('\n', at);
        for (; at < body.size(); at++) {
            if (body[at] != 'r' || (at > 0 && (isalnum((unsigned char)body[at - 1]) || body[at - 1] == '_' || body[at - 1] == '.'))) continue;
            size_t e = at + 1;
            int k = 0, digits = 0;
            while (e < body.size() && isdigit((unsigned char)body[e])) { k = k * 10 + (body[e] - '0'); e++; digits++; }
            if (!digits || k >= 16 || (e < body.size() && (isalnum((unsigned char)body[e]) || body[e] == '_'))) continue;
            uint32_t comps = 0;
            size_t f = e;
            if (f < body.size() && body[f] == '.') {
                f++;
                while (f < body.size() && strchr("xyzw", body[f])) { comps |= 1u << (strchr("xyzw", body[f]) - "xyzw"); f++; }
            } else comps = 15;
            if (body.compare(f, 3, " = ") == 0) written[k] |= comps;
            else if (comps & ~written[k]) read_first |= 1u << k;
            at = f - 1;
        }
        for (int k = 15; k >= 0; k--)
            if (read_first & (1u << k)) { n = k + 1; break; }
        (void)max_index;
    } else {
        n = -1;
        for (size_t at = 0; (at = s.find("oInterp[", at)) != std::string::npos; at += 8) {
            size_t j = at + 8;
            int v = 0, digits = 0;
            while (j < s.size() && isdigit((unsigned char)s[j])) { v = v * 10 + (s[j] - '0'); j++; digits++; }
            if (!digits) { if (s.compare(at + 8, 1, "k") != 0 && s.compare(at + 8, 1, "m") != 0) return s; continue; }    // (a computed index: all 16)
            if (v < 16) n = std::max(n, v);              // (not the declaration's [16])
        }
        n++;
    }
    n = std::max(n, 1);
    auto replace_all = [&](const std::string& from, const std::string& to) {
        for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size()) s.replace(at, from.size(), to);
    };
    replace_all("float4 o[16] : TEXCOORD0;", "float4 o[" + std::to_string(n) + "] : TEXCOORD0;");
    if (pixel) {
        for (int i = n; i < 16; i++)
            replace_all("    r" + std::to_string(i) + " = input.o[" + std::to_string(i) + "];\n",
                        "    r" + std::to_string(i) + " = float4(0.0, 0.0, 0.0, 0.0);\n");
        replace_all("[unroll] for (int q = 0; q < 16; q++) Probe[pb + q] = input.o[q];",
                    "[unroll] for (int q = 0; q < " + std::to_string(n) + "; q++) Probe[pb + q] = input.o[q];");
    } else {
        replace_all("    o.o = oInterp;\n", "    [unroll] for (int m = 0; m < " + std::to_string(n) + "; m++) o.o[m] = oInterp[m];\n");
    }
    return s;
}

std::string translate_hlsl(const uint32_t* words, size_t count, ShaderType type, std::string* error,
                           std::vector<std::pair<uint32_t, uint32_t>>* textures, std::vector<uint32_t>* vertex_fetches) {
    try {
        Emitter e(words, count, type);
        std::string s = trim_interpolants(scalar_registers(e.run()), type == ShaderType::Pixel);
        if (textures) *textures = e.textures();
        if (vertex_fetches) *vertex_fetches = e.vertex_fetches();
        return s;
    } catch (const Unsupported& u) {
        if (error) *error = u.what;
        return {};
    }
}

}  // namespace xenos

namespace xenos {
bool cf_is_exec(const CfInstr& c) { return is_exec(c); }
bool cf_is_end(const CfInstr& c) { return is_end(c); }
}  // namespace xenos

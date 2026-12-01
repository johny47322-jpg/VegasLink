#!/usr/bin/env python3
"""Disassembles Xenos (the 360's GPU) shader microcode, as the game loads it
(gpu.cpp's VEGAS_DUMP_SHADERS writes the files): the first step of the
shader translator (docs/NATIVE-PORT.md, phase 3), and the reference the
translator's output is checked against.

  xenos_dis.py FILE...     (vs_*.bin: vertex shaders, ps_*.bin: pixel shaders)

The microcode is big-endian dwords in 3-dword slots. Control flow comes
first, two 48-bit instructions a slot; the exec instructions point at the
slots after it, each of which is one ALU instruction (a vector and a scalar
operation side by side) or one fetch (vertex or texture).
"""
import struct
import sys

CF_OPS = ["nop", "exec", "exec_end", "cond_exec", "cond_exec_end", "cond_pred_exec", "cond_pred_exec_end",
          "loop_start", "loop_end", "cond_call", "return", "cond_jmp", "alloc", "cond_exec_pred_clean",
          "cond_exec_pred_clean_end", "mark_vs_fetch_done"]
VEC_OPS = ["add", "mul", "max", "min", "seq", "sgt", "sge", "sne", "frc", "trunc", "floor", "mad", "cnde",
           "cndge", "cndgt", "dp4", "dp3", "dp2add", "cube", "max4", "setp_eq_push", "setp_ne_push",
           "setp_gt_push", "setp_ge_push", "kill_eq", "kill_gt", "kill_ge", "kill_ne", "dst", "maxa"]
# vector operations: how many sources they read
VEC_SRCS = {"add": 2, "mul": 2, "max": 2, "min": 2, "seq": 2, "sgt": 2, "sge": 2, "sne": 2, "frc": 1, "trunc": 1,
            "floor": 1, "mad": 3, "cnde": 3, "cndge": 3, "cndgt": 3, "dp4": 2, "dp3": 2, "dp2add": 3, "cube": 2,
            "max4": 1, "setp_eq_push": 2, "setp_ne_push": 2, "setp_gt_push": 2, "setp_ge_push": 2, "kill_eq": 2,
            "kill_gt": 2, "kill_ge": 2, "kill_ne": 2, "dst": 2, "maxa": 2}
SCA_OPS = ["adds", "adds_prev", "muls", "muls_prev", "muls_prev2", "maxs", "mins", "seqs", "sgts", "sges", "snes",
           "frcs", "truncs", "floors", "exp", "logc", "log", "rcpc", "rcpf", "rcp", "rsqc", "rsqf", "rsq", "maxas",
           "maxasf", "subs", "subs_prev", "setp_eq", "setp_ne", "setp_gt", "setp_ge", "setp_inv", "setp_pop",
           "setp_clr", "setp_rstr", "kills_eq", "kills_gt", "kills_ge", "kills_ne", "kills_one", "sqrt", "op41",
           "mulsc0", "mulsc1", "addsc0", "addsc1", "subsc0", "subsc1", "sin", "cos", "retain_prev"]
# scalar operations on a constant and a register (src3's register, and its constant in src3's other bits)
SCA_CONST = {"mulsc0", "mulsc1", "addsc0", "addsc1", "subsc0", "subsc1"}
ALLOC = ["none", "position", "interpolators", "memory"]
# vertex formats (the ones a fetch names; the rest by number)
FORMATS = {6: "8_8_8_8", 7: "2_10_10_10", 10: "8_8", 16: "10_11_11", 17: "11_11_10", 25: "16_16",
           26: "16_16_16_16", 31: "16_16_FLOAT",
           32: "16_16_16_16_FLOAT", 33: "32", 34: "32_32", 35: "32_32_32_32", 36: "32_FLOAT", 37: "32_32_FLOAT",
           38: "32_32_32_32_FLOAT", 57: "32_32_32_FLOAT"}
TEX_DIMS = ["1D", "2D", "3D", "cube"]
XYZW = "xyzw"


def cf_pair(w0, w1, w2):
    """The slot's two control flow instructions, each as (dword0, dword1's low 16 bits)."""
    return (w0, w1 & 0xFFFF), (((w1 >> 16) | (w2 << 16)) & 0xFFFFFFFF, w2 >> 16)


def cf_text(d0, d1, is_pixel=False):
    op = CF_OPS[d1 >> 12]
    if op in ("exec", "exec_end", "cond_exec", "cond_exec_end", "cond_pred_exec", "cond_pred_exec_end",
              "cond_exec_pred_clean", "cond_exec_pred_clean_end"):
        addr, count, serialize = d0 & 0xFFF, (d0 >> 12) & 7, (d0 >> 16) & 0xFFF
        kinds = "".join("F" if (serialize >> (2 * i)) & 1 else "A" for i in range(count))
        extra = ""
        if op.startswith("cond_exec") and "pred" not in op:
            extra = f" b{(d1 >> 2) & 0xFF} == {(d1 >> 10) & 1}"    # (the bool constant tested)
        elif "pred" in op:
            extra = f" p0 == {(d1 >> 10) & 1}"
        return op, f"{op} {addr} x{count} [{kinds}]{extra}", (addr, count, serialize)
    if op == "alloc":
        kind = ALLOC[(d1 >> 9) & 3]
        return op, f"alloc {'colors' if is_pixel and kind == 'interpolators' else kind} {d0 & 7}", None
    if op in ("loop_start", "loop_end", "cond_call", "cond_jmp"):
        return op, f"{op} {d0 & 0x3FFF} (loop/bool {(d0 >> 16) & 0x1F})", None
    return op, op, None


def swizzle(s, n=4):
    """A source's swizzle: 2 bits a component, as an offset from the component itself."""
    return "".join(XYZW[(i + ((s >> (2 * i)) & 3)) & 3] for i in range(n))


def src(reg, sel, swz, neg, abs_constants, const_rel, n=4):
    """sel set: a temporary register (bit 7 its absolute value); clear: a constant."""
    if sel:
        t = f"r{reg & 0x3F}"
        if reg & 0x80:
            t = f"|{t}|"
    else:
        t = f"c{reg}" + ("[a0]" if const_rel else "")
        if abs_constants:
            t = f"|{t}|"
    sw = swizzle(swz, n)
    if sw != "xyzw"[:n]:
        t += "." + sw
    return ("-" if neg else "") + t


def dest(reg, mask, export, is_pixel, clamp):
    if export:
        if is_pixel:
            name = {0: "oC0", 1: "oC1", 2: "oC2", 3: "oC3", 61: "oDepth"}.get(reg, f"export{reg}")
        else:
            name = {62: "oPos", 63: "oPts"}.get(reg, f"o{reg}" if reg < 16 else f"export{reg}")
    else:
        name = f"r{reg}"
    m = "".join(XYZW[i] if mask & (1 << i) else "_" for i in range(4))
    return name + "." + m + ("_sat" if clamp else "")


def alu_text(w0, w1, w2, is_pixel):
    vdst, sdst = w0 & 0x3F, (w0 >> 8) & 0x3F
    abs_c, export = (w0 >> 7) & 1, (w0 >> 15) & 1
    vmask, smask = (w0 >> 16) & 0xF, (w0 >> 20) & 0xF
    vclamp, sclamp = (w0 >> 24) & 1, (w0 >> 25) & 1
    sop = SCA_OPS[w0 >> 26] if (w0 >> 26) < len(SCA_OPS) else f"sop{w0 >> 26}"
    swz = [(w1 >> 16) & 0xFF, (w1 >> 8) & 0xFF, w1 & 0xFF]           # src1, src2, src3
    neg = [(w1 >> 26) & 1, (w1 >> 25) & 1, (w1 >> 24) & 1]
    pred, predicated = (w1 >> 27) & 1, (w1 >> 28) & 1
    c_rel = [(w1 >> 31) & 1, (w1 >> 30) & 1]                       # (the first and second constant)
    regs = [(w2 >> 16) & 0xFF, (w2 >> 8) & 0xFF, w2 & 0xFF]
    vop = VEC_OPS[(w2 >> 24) & 0x1F] if ((w2 >> 24) & 0x1F) < len(VEC_OPS) else f"vop{(w2 >> 24) & 0x1F}"
    sel = [(w2 >> 31) & 1, (w2 >> 30) & 1, (w2 >> 29) & 1]
    pre = (f"({'' if pred else '!'}p0) " if predicated else "")
    out = []
    # (each constant operand takes the next constant slot: their relative flags in that order)
    crel = iter(c_rel)
    srcs = [src(regs[i], sel[i], swz[i], neg[i], abs_c, 0 if sel[i] else next(crel, 0)) for i in range(3)]
    if export:
        # An export writes its whole register in one instruction: a component in both write
        # masks is 1, one in neither is 0, the rest come from the vector or the scalar result.
        ones, zeros = vmask & smask, ~(vmask | smask) & 0xF
        if zeros:
            out.append(f"{pre}mov {dest(vdst, zeros, 1, is_pixel, 0)}, 0")
        if ones:
            out.append(f"{pre}mov {dest(vdst, ones, 1, is_pixel, 0)}, 1")
        vmask, smask = vmask & ~ones, smask & ~ones
    if vmask or vop.startswith(("kill", "setp")):
        nsrc = VEC_SRCS.get(vop, 2)
        out.append(f"{pre}{vop} {dest(vdst, vmask, export, is_pixel, vclamp)}, {', '.join(srcs[:nsrc])}")
    if sop != "retain_prev" or smask:
        if sop in SCA_CONST:
            # the constant is src3 (its index in the register field); the temporary's number
            # is spread over the opcode's low bit, src3's swizzle and its select bit
            a = src(regs[2], 0, swz[2], neg[2], abs_c, 0, 1)
            b = f"r{((w0 >> 26) & 1) | (swz[2] & 0x3C) | (sel[2] << 1)}.{XYZW[swz[2] & 3]}"
            s_src = f"{a}, {b}"
        else:
            s_src = src(regs[2], sel[2], swz[2], neg[2], abs_c, 0, 2)
        sd = dest(vdst if export else sdst, smask, export, is_pixel, sclamp)   # (an export's both halves go to one register)
        out.append(f"{pre}{sop} {sd}, {s_src}")
    return out or ["nop"]


def vfetch_text(w0, w1, w2):
    srcr, dst = (w0 >> 5) & 0x3F, (w0 >> 12) & 0x3F
    const = ((w0 >> 20) & 0x1F) * 3 + ((w0 >> 25) & 3)
    comps = []
    for i in range(4):
        c = (w1 >> (3 * i)) & 7
        comps.append("xyzw01??"[c] if c != 7 else "_")
    fmt = (w1 >> 16) & 0x3F
    signed, normalized = (w1 >> 12) & 1, not ((w1 >> 13) & 1)
    exp_adj = ((w1 >> 24) & 0x3F)
    mini = (w1 >> 30) & 1
    stride, offset = w2 & 0xFF, (w2 >> 8) & 0x7FFFFF
    sw = "xyzw"[(w0 >> 30) & 3]
    s = (f"vfetch{'_mini' if mini else ''} r{dst}.{''.join(comps)}, r{srcr}.{sw}, vf{const} "
         f"format={FORMATS.get(fmt, fmt)}{' signed' if signed else ''}{' normalized' if normalized else ''}"
         f" stride={stride} offset={offset}")
    if exp_adj:
        s += f" exp_adjust={exp_adj - 64 if exp_adj & 32 else exp_adj}"
    return s


def tfetch_text(w0, w1, w2):
    srcr, dst = (w0 >> 5) & 0x3F, (w0 >> 12) & 0x3F
    const = (w0 >> 20) & 0x1F
    ssw = (w0 >> 26) & 0x3F
    comps = []
    for i in range(4):
        c = (w1 >> (3 * i)) & 7
        comps.append("xyzw01??"[c] if c != 7 else "_")
    dim = TEX_DIMS[(w2 >> 14) & 3]
    sw = "".join(XYZW[(ssw >> (2 * i)) & 3] for i in range(3))
    return f"tfetch{dim} r{dst}.{''.join(comps)}, r{srcr}.{sw}, tf{const}"


def disassemble(words, is_pixel):
    lines, execs = [], []
    # control flow: up to the first slot an exec points at
    cf_end = len(words) // 3
    i = 0
    while i < cf_end:
        for d0, d1 in cf_pair(*words[i * 3:i * 3 + 3]):
            op, text, ex = cf_text(d0, d1, is_pixel)
            lines.append(f"  {text}")
            if ex:
                execs.append(ex)
                cf_end = min(cf_end, ex[0]) if ex[1] else cf_end
        i += 1
    for addr, count, serialize in execs:
        lines.append(f"  // exec {addr}")
        for k in range(count):
            w = words[(addr + k) * 3:(addr + k) * 3 + 3]
            if len(w) < 3:
                lines.append("    (past the end)")
                break
            if (serialize >> (2 * k)) & 1:
                op = w[0] & 0x1F
                lines.append("    " + (vfetch_text(*w) if op == 0 else tfetch_text(*w) if op == 1 else f"fetch op {op}"))
            else:
                lines.extend("    " + t for t in alu_text(*w, is_pixel))
    return lines


def main():
    for path in sys.argv[1:]:
        data = open(path, "rb").read()
        words = list(struct.unpack(f">{len(data) // 4}I", data[:len(data) // 4 * 4]))
        is_pixel = "ps_" in path.rsplit("/", 1)[-1]
        print(f"{path}: {'pixel' if is_pixel else 'vertex'} shader, {len(words)} dwords")
        print("\n".join(disassemble(words, is_pixel)))


if __name__ == "__main__":
    main()

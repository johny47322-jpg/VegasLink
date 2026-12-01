#!/usr/bin/env python3
"""Jump tables XenonAnalyse misses, added to its switch_tables.toml.

XenonAnalyse finds a switch by its bounds check (cmplwi rX,N; bgt default). Some
of the game's switches have none: each case loads a constant index and branches
to one shared dispatch -

    li   r11,3 ; b dispatch
    dispatch: lis r12,T@ha ; addi r12,r12,T@l ; slwi r0,r11,2
              lwzx r0,r12,r0 ; mtctr r0 ; bctr

- and without the table the recompiler treats the bctr as a call through a
pointer, which lands in the middle of the function ("no recompiled function
starts" there). This finds every such dispatch whose table isn't listed, reads
the table's entries while they point into the dispatching function, and appends
it in XenonAnalyse's own format. Running it again adds nothing.

usage: extra_switches.py IMAGE BASE_ADDRESS FUNCTIONS_TXT SWITCH_TABLES_TOML
  IMAGE: the title's loaded image (xex_tool image); FUNCTIONS_TXT: "start size" (hex) lines
"""
import bisect
import re
import struct
import sys

MARK = "# ---- VegasLink: tables without a bounds check (port/tools/extra_switches.py) ----"


def main():
    image_path, base_text, funcs_path, toml_path = sys.argv[1:5]
    img = open(image_path, "rb").read()
    base = int(base_text, 16)
    toml = open(toml_path).read()
    if MARK in toml:
        return
    known = {int(m, 16) for m in re.findall(r"^base = (0x[0-9A-Fa-f]+)", toml, re.M)}
    starts, ends = [], []
    for line in open(funcs_path):
        p = line.split()
        if len(p) >= 2:
            starts.append(int(p[0], 16))
            ends.append(int(p[0], 16) + int(p[1], 16))
    order = sorted(range(len(starts)), key=lambda i: starts[i])
    starts = [starts[i] for i in order]
    ends = [ends[i] for i in order]

    def word(a):
        o = a - base
        return struct.unpack(">I", img[o:o + 4])[0] if 0 <= o <= len(img) - 4 else None

    def function_of(a):
        i = bisect.bisect_right(starts, a) - 1
        return (starts[i], ends[i]) if i >= 0 and starts[i] <= a < ends[i] else None

    found = []
    for o in range(0, len(img) - 24, 4):
        w = struct.unpack(">I", img[o:o + 4])[0]
        if w >> 16 != 0x3D80:                                   # lis r12,hi
            continue
        a = base + o
        addi, slwi, lwzx, mtctr, bctr = (word(a + 4 * k) for k in range(1, 6))
        if addi is None or addi >> 16 != 0x398C:                 # addi r12,r12,lo
            continue
        if slwi & 0xFC1FFFFF != 0x5400103A:                      # rlwinm r0,rX,2,0,29 (slwi r0,rX,2)
            continue
        if lwzx != 0x7C0C002E or mtctr != 0x7C0903A6 or bctr != 0x4E800420:
            continue
        if a in known:
            continue
        f = function_of(a)
        if not f:
            continue
        lo = addi & 0xFFFF
        table = ((w & 0xFFFF) << 16) + (lo - 0x10000 if lo & 0x8000 else lo)
        labels = []
        while len(labels) < 512:
            v = word(table + 4 * len(labels))
            if v is None or v & 3 or not f[0] <= v < f[1]:
                break
            labels.append(v)
        if len(labels) < 2:
            continue
        found.append((a, (slwi >> 21) & 31, labels))

    with open(toml_path, "a") as out:
        out.write("\n" + MARK + "\n")
        for a, r, labels in found:
            out.write("[[switch]]\nbase = 0x%08X\nr = %d\ndefault = 0x%08X\nlabels = [\n" % (a, r, labels[0]))
            for v in labels:
                out.write("    0x%08X,\n" % v)
            out.write("]\n\n")
    print("extra_switches: %d table(s) without a bounds check added" % len(found))


if __name__ == "__main__":
    main()

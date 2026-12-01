#!/usr/bin/env python3
"""tu_map.py - carries the function list over to a title update's executable.

A title update is a full relink: the same functions, most unchanged, at new addresses. Each image's .pdata lists
its functions (start, length); the two lists are aligned by each function's length and the shape of its code
(opcodes and registers, branch offsets and address halves masked), and every address in the base list maps through
the function it falls in. Functions the update added come straight from its .pdata.

    tu_map.py BASE.img TU.img BASE_FUNCS.tsv BASE_EXTRA.tsv R6V.toml OUT_functions.txt OUT_R6V.toml [OUT_report.txt
              [switch_tables.toml]]

R6V.toml's helper addresses (register save/restore, setjmp/longjmp) are found again by their code, address halves
masked.
"""
import bisect
import re
import difflib
import struct
import sys

BASE = 0x82000000


def pdata(img):
    # .pdata: (start, packed) pairs; length = (packed >> 8) & 0x3FFFFF words. Its section is found by scanning for
    # a long run of ascending starts inside .text.
    words = struct.unpack(">%dI" % (len(img) // 4), img[:len(img) // 4 * 4])
    best, run, out = [], [], []
    for i in range(0, len(words) - 1, 2):
        s, p = words[i], words[i + 1]
        n = (p >> 8) & 0x3FFFFF
        if 0x82300000 <= s < 0x84000000 and n and (not run or s > run[-1][0]):
            run.append((s, n * 4))
        else:
            if len(run) > len(best):
                best = run
            run = []
    return max(best, run, key=len)


def shape(img, start, size):
    o = start - BASE
    ws = struct.unpack(">%dI" % (size // 4), img[o:o + size])
    out = []
    for w in ws:
        op = w >> 26
        if op in (18,):                   # b/bl: displacement masked
            out.append(w & 0xFC000003)
        elif op in (14, 15, 24, 25, 32, 36, 34, 38, 40, 44, 48, 52, 50, 54, 58, 62):  # immediates (addresses) masked
            out.append(w & 0xFFFF0000)
        else:
            out.append(w)
    return hash(tuple(out))


def main():
    base_img, tu_img = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read()
    bp, tp = pdata(base_img), pdata(tu_img)
    bk = [(n, shape(base_img, s, n)) for s, n in bp]
    tk = [(n, shape(tu_img, s, n)) for s, n in tp]
    sm = difflib.SequenceMatcher(None, bk, tk, autojunk=False)
    fmap = {}   # base pdata start -> (tu start, same length?)
    for tag, i1, i2, j1, j2 in sm.get_opcodes():
        if tag == "equal" or (tag == "replace" and i2 - i1 == j2 - j1):
            for k in range(i2 - i1):
                fmap[bp[i1 + k][0]] = (tp[j1 + k][0], bp[i1 + k][1] == tp[j1 + k][1], tag == "equal")
    bstarts = [s for s, _ in bp]
    eq = sum(1 for v in fmap.values() if v[2])
    rep = [f"base .pdata {len(bp)}, update .pdata {len(tp)}; identical {eq}, same-place changed {len(fmap) - eq}"]

    def map_addr(a):
        i = bisect.bisect_right(bstarts, a) - 1
        if i < 0:
            return None
        s, n = bp[i]
        if s not in fmap:
            return None
        t, same_len, _ = fmap[s]
        off = a - s
        if off >= n:   # in the gap after this function: by the next function if it maps too
            if i + 1 < len(bp) and bp[i + 1][0] in fmap:
                t2 = fmap[bp[i + 1][0]][0]
                d = a - bp[i + 1][0]
                return t2 + d if t2 + d > t else None
            return t + off if same_len else None
        if not same_len and off:
            return None
        return t + off

    bw = struct.unpack(">%dI" % (len(base_img) // 4), base_img[:len(base_img) // 4 * 4])
    tw = struct.unpack(">%dI" % (len(tu_img) // 4), tu_img[:len(tu_img) // 4 * 4])

    def masked(ws, a, n):
        i = (a - BASE) // 4
        return [w & 0xFC000003 if w >> 26 == 18 else
                w & 0xFFFF0000 if (w >> 26) in (14, 15, 24, 25, 32, 34, 36, 38, 40, 44, 48, 50, 52, 54, 58, 62) else w
                for w in ws[i:i + max(1, min(n, 64) // 4)]]

    def same_code(a, m, n):
        return masked(bw, a, n) == masked(tw, m, n)

    def near(a, m, n):
        # an entry whose code moved a little (inside a changed stretch): the one place nearby with the same code
        want = masked(bw, a, n)
        if len(want) < 2:
            return None
        hits = [c for c in range(m - 0x800, m + 0x800, 4) if masked(tw, c, n) == want]
        if len(hits) > 1:   # several alike (a family of small functions): the one with the same bytes, nearest
            o, k = a - BASE, min(n, 64)
            exact = [c for c in hits if tu_img[c - BASE:c - BASE + k] == base_img[o:o + k]]
            hits = sorted(exact or hits, key=lambda c: abs(c - m))[:1]
        return hits[0] if hits else None

    out, lost = dict(tp), 0     # the update's own .pdata first: its functions' true lengths
    toml_in, out_funcs, toml_out = sys.argv[5], sys.argv[6], sys.argv[7]
    report = sys.argv[8] if len(sys.argv) > 8 else None
    for name in (sys.argv[3], sys.argv[4]):
        for l in open(name):
            if not l.startswith("0x"):
                continue
            p = l.split("\t")
            a, n = int(p[0], 16), int(p[1], 16)
            m = map_addr(a)
            if m is not None and not same_code(a, m, n):
                m = near(a, m, n)
            if m is None:
                lost += 1
                continue
            out.setdefault(m, n)
    for s, n in tp:          # every function the update has
        out.setdefault(s, n)
    # code in the gaps between listed functions (thunks, small functions without unwind data, as extra_entries.tsv
    # has them for the base game): each stretch between zero padding gets an entry
    lo, hi = tp[0][0], tp[-1][0] + tp[-1][1]
    starts = sorted(out)
    gaps = 0
    for k, a in enumerate(starts):
        end = a + out[a]
        nxt = starts[k + 1] if k + 1 < len(starts) else hi
        c = max(end, lo)
        while c < nxt:
            while c < nxt and tw[(c - BASE) // 4] == 0:
                c += 4
            e = c
            while e < nxt and tw[(e - BASE) // 4] != 0:
                e += 4
            if e > c:
                out.setdefault(c, e - c)
                gaps += 1
            c = e
    rep.append(f"entries for code between listed functions {gaps}")
    # code the update reaches that still has no entry: bl targets, and addresses its data holds or its code builds
    # (lis + addi/ori) that look like a function's start (after a return, a branch or padding, or a prologue)
    switch_labels = set()
    if len(sys.argv) > 9:
        switch_labels = set(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{8})", open(sys.argv[9]).read()))
    tlo, thi = lo, hi
    keys = sorted(out)

    def startish(v):
        i = (v - BASE) // 4
        prev, cur = tw[i - 1], tw[i]
        return (prev in (0, 0x4E800020, 0x4E800420) or (prev >> 26 == 18 and not prev & 1) or cur == 0x7D8802A6
                or cur >> 16 == 0x9421)

    found = set()
    hi_reg = {}
    for i in range(len(tw)):
        a, x = BASE + i * 4, tw[i]
        if tlo <= a < thi:
            op = x >> 26
            if op == 18 and x & 3 == 1:
                d = x & 0x3FFFFFC
                d -= 0x4000000 if d & 0x2000000 else 0
                found.add(a + d)
            elif op == 15 and (x >> 16) & 31 == 0:          # lis rD, hi
                hi_reg[(x >> 21) & 31] = (x & 0xFFFF) << 16
            elif op in (14, 24) and (x >> 16) & 31 in hi_reg:  # addi/ori rD, rA, lo
                v = hi_reg[(x >> 16) & 31] + ((x & 0xFFFF) - (0x10000 if op == 14 and x & 0x8000 else 0))
                v &= 0xFFFFFFFF
                if tlo <= v < thi and v % 4 == 0 and startish(v):
                    found.add(v)
            if x == 0x4E800020:
                hi_reg = {}
        elif tlo <= x < thi and x % 4 == 0 and startish(x):
            found.add(x)
    added = 0
    for v in sorted(found):
        if v in out or v in switch_labels or not (tlo <= v < thi):
            continue
        k = bisect.bisect_right(keys, v)
        nxt = keys[k] if k < len(keys) else thi
        prev = keys[k - 1] if k else None
        end = prev + out[prev] if prev is not None and prev + out[prev] > v else nxt
        out[v] = min(end, nxt) - v
        added += 1
    rep.append(f"entries for code the update reaches that had none {added}")
    # an entry that ends without a return or branch falls through into the code after it (a shared tail: the
    # small wrappers that each move one more argument, then the next's): it runs on to the next return or branch
    def ends(x):
        return x in (0x4E800020, 0x4E800420) or (x >> 26 == 18 and not x & 1)
    extended = 0
    pdata_starts = set(s0 for s0, _ in tp)   # (.pdata's lengths are the compiler's own: kept)
    for a in list(out):
        if a in pdata_starts:
            continue
        n = out[a]
        e = a + n
        last = e - 4
        while last > a and tw[(last - BASE) // 4] == 0:   # (zero padding after it)
            last -= 4
        if n <= 0 or last < e - 4 or ends(tw[(last - BASE) // 4]):
            continue
        c = e
        while c < hi and c - a < 0x4000 and tw[(c - BASE) // 4] != 0 and not ends(tw[(c - BASE) // 4]):
            c += 4
        if c < hi and ends(tw[(c - BASE) // 4]):
            out[a] = c + 4 - a
            extended += 1
    rep.append(f"entries run on to their branch {extended}")
    rep.append(f"listed entries mapped {len(out)}, not mapped {lost}")

    cfg = open(toml_in).read()
    tw = struct.unpack(">%dI" % (len(tu_img) // 4), tu_img[:len(tu_img) // 4 * 4])
    tmask = [w & 0xFFFF0000 if (w >> 26) in (14, 15, 24, 25) else w for w in tw]

    def find_helper(m):
        a = int(m.group(2), 16)
        o = (a - BASE) // 4
        pat = [w & 0xFFFF0000 if (w >> 26) in (14, 15, 24, 25) else w
               for w in struct.unpack(">16I", base_img[o * 4:o * 4 + 64])]
        guess = map_addr(a)
        cands = [guess] if guess else []
        cands += [BASE + i * 4 for i in range(len(tmask) - 16) if tmask[i] == pat[0] and tmask[i:i + 16] == pat]
        for c in cands:
            i = (c - BASE) // 4
            if tmask[i:i + 16] == pat:
                return f"{m.group(1)}0x{c:08X}"
        raise SystemExit(f"tu_map: {m.group(0)} not found in the update")
    cfg = re.sub(r"^(\w+_address = )0x([0-9A-Fa-f]{8})", find_helper, cfg, flags=re.M)
    open(toml_out, "w").write(cfg)
    with open(out_funcs, "w") as f:
        for a in sorted(out):
            f.write(f"{a:x} {out[a]:x}\n")
    print("\n".join(rep))
    if report:
        with open(report, "w") as f:
            f.write("\n".join(rep) + "\n")
            for s, n in bp:
                if s in fmap:
                    f.write(f"{s:08x} -> {fmap[s][0]:08x}{'' if fmap[s][2] else ' changed'}\n")
                else:
                    f.write(f"{s:08x} -> gone\n")


if __name__ == "__main__":
    main()

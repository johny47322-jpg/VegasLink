#!/usr/bin/env python3
"""Builds a small Xbox disc image (XDVDFS) from a folder, for testing the
setup (port/tools/setup_test.cpp) without a real disc. The image is sparse, with the game partition at
one of the real layouts' offsets.

  make_test_iso.py SRC_DIR OUT.iso [--layout xgd1|xgd2|xgd3|none]
"""
import argparse
import os
import struct

SECTOR = 2048
LAYOUT = {"none": 0, "xgd3": 0x02080000, "xgd2": 0x0FD90000, "xgd1": 0x18300000}


def build(src, first=33):
    """[(sector, bytes)] for the partition and the root directory (sector, size)."""
    chunks = []
    nxt = [first]                       # first free sector after the volume descriptor

    def alloc(n):
        s = nxt[0]
        nxt[0] += max(1, (n + SECTOR - 1) // SECTOR)
        return s

    def directory(path):
        names = sorted(os.listdir(path), key=str.upper)
        items = []
        for n in names:
            p = os.path.join(path, n)
            if os.path.isdir(p):
                s, size = directory(p)
                items.append((n, s, size, 0x10))
            else:
                data = open(p, "rb").read()
                s = alloc(len(data))
                chunks.append((s, data))
                items.append((n, s, len(data), 0x80))
        # a degenerate tree: each entry's right subtree is the next entry
        offs, o = [], 0
        for n, *_ in items:
            offs.append(o)
            o = (o + 14 + len(n) + 3) & ~3
        table = bytearray()
        for k, (n, s, size, attr) in enumerate(items):
            right = offs[k + 1] // 4 if k + 1 < len(items) else 0
            e = struct.pack("<HHIIBB", 0, right, s, size, attr, len(n)) + n.encode("latin-1")
            e += b"\xff" * (((len(e) + 3) & ~3) - len(e))
            table += e
        if not table:
            table = b"\xff" * 16
        table += b"\xff" * ((-len(table)) % SECTOR)
        s = alloc(len(table))
        chunks.append((s, bytes(table)))
        return s, len(table)

    root = directory(src)
    return chunks, root


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("--layout", default="xgd2", choices=LAYOUT)
    ap.add_argument("--first-sector", type=int, default=33, help="where file data starts (large: test offsets past 4 GB)")
    a = ap.parse_args()
    base = LAYOUT[a.layout]
    chunks, (rs, rsize) = build(a.src, a.first_sector)
    with open(a.out, "wb") as f:
        vd = b"MICROSOFT*XBOX*MEDIA" + struct.pack("<IIQ", rs, rsize, 0)
        vd += b"\0" * (0x7EC - len(vd)) + b"MICROSOFT*XBOX*MEDIA"
        vd += b"\0" * (SECTOR - len(vd))
        f.seek(base + 32 * SECTOR)
        f.write(vd)
        end = 0
        for s, data in chunks:
            f.seek(base + s * SECTOR)
            f.write(data)
            end = max(end, base + s * SECTOR + ((len(data) + SECTOR - 1) // SECTOR) * SECTOR)
        f.truncate(end)
    print(f"{a.out}: {len(chunks)} chunks, layout {a.layout}")


if __name__ == "__main__":
    main()

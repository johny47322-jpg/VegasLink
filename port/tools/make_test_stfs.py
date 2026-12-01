#!/usr/bin/env python3
"""Builds a console content package (STFS, "LIVE") holding one file, the way a title update is kept on the
console's drive, for testing VegasLink's setup without a console: port/tools/setup_test.cpp.

  make_test_stfs.py FILE OUT [--name default.xexp] [--scattered] [--title 555307D6]

--scattered stores the file's blocks out of order (followed through the hash tables) instead of in one run.
--readonly lays it out as a read-only package (one hash table per group of blocks, as title updates are).
"""
import argparse
import hashlib
import random
import struct

BLOCK = 0x1000
HEADER = 0xAD0E                    # (a LIVE package's header: data from 0xB000, hash tables in pairs)
FIRST = (HEADER + 0xFFF) & ~0xFFF
SHIFT = 1                          # (hash tables in pairs; --readonly: one)


def backing(b):
    global SHIFT
    r = b + (((b + 0xAA) // 0xAA) << SHIFT)
    if b >= 0xAA:
        r += ((b + 0x70E4) // 0x70E4) << SHIFT
    if b >= 0x70E4:
        r += ((b + 0x4AF768) // 0x4AF768) << SHIFT
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("out")
    ap.add_argument("--name", default="default.xexp")
    ap.add_argument("--scattered", action="store_true")
    ap.add_argument("--title", default="555307D6")
    ap.add_argument("--readonly", action="store_true")
    a = ap.parse_args()
    global SHIFT
    SHIFT = 0 if a.readonly else 1
    data = open(a.file, "rb").read()
    nblocks = (len(data) + BLOCK - 1) // BLOCK
    # data block 0: the file table; the file's blocks after it (shuffled if scattered)
    order = list(range(1, 1 + nblocks))
    if a.scattered:
        random.Random(7).shuffle(order)
    total = 1 + nblocks
    size = FIRST + (backing(total - 1) + 1) * BLOCK
    out = bytearray(size)
    out[0:4] = b"LIVE"
    struct.pack_into(">I", out, 0x340, HEADER)
    struct.pack_into(">I", out, 0x344, 0x000B0000)                 # title update
    struct.pack_into(">I", out, 0x360, int(a.title, 16))
    out[0x379] = 0x24
    out[0x37B] = 1 if a.readonly else 0
    struct.pack_into("<H", out, 0x37C, 1)                          # file table: 1 block
    out[0x37E:0x381] = (0).to_bytes(3, "little")                   # at data block 0
    struct.pack_into(">I", out, 0x395, total)

    def put(b, payload, nxt):
        payload = payload.ljust(BLOCK, b"\0")
        o = FIRST + backing(b) * BLOCK
        out[o:o + BLOCK] = payload
        t = backing(b - b % 0xAA) - (1 << SHIFT)                   # its level-0 hash table (the pair's first copy)
        h = FIRST + t * BLOCK + (b % 0xAA) * 0x18
        out[h:h + 20] = hashlib.sha1(payload).digest()
        out[h + 20] = 0x80
        out[h + 21:h + 24] = nxt.to_bytes(3, "big")

    entry = bytearray(0x40)
    name = a.name.encode()
    entry[0:len(name)] = name
    entry[0x28] = len(name) | (0 if a.scattered else 0x40)
    entry[0x29:0x2C] = nblocks.to_bytes(3, "little")
    entry[0x2C:0x2F] = nblocks.to_bytes(3, "little")
    entry[0x2F:0x32] = order[0].to_bytes(3, "little")
    struct.pack_into(">H", entry, 0x32, 0xFFFF)
    struct.pack_into(">I", entry, 0x34, len(data))
    put(0, bytes(entry), 0xFFFFFF)
    for i, b in enumerate(order):
        nxt = order[i + 1] if i + 1 < len(order) else 0xFFFFFF
        put(b, data[i * BLOCK:(i + 1) * BLOCK], nxt)
    open(a.out, "wb").write(out)
    print(f"{a.out}: {nblocks} blocks of {a.name}{' (scattered)' if a.scattered else ''}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Writes a tiny stand-in GameCube disc image for the downloads' checks.

    make-test-disc.py <disc.iso> <main.dol>

The image has a header, an apploader without code, a main.dol of one text
section and a file system table with one file: enough for the kit's
qilin-disc to read it as the launcher's first step does (qilin-disc dol), and
for the check to compare what it wrote with the main.dol written here. Made
from nothing of any game.
"""
import struct
import sys

DOL_AT, FST_AT, FILE_AT, SIZE = 0x4000, 0x8000, 0x9000, 0x10000


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    disc = bytearray(SIZE)
    disc[0:6] = b"GQLE01"
    struct.pack_into(">I", disc, 0x1C, 0xC2339F3D)
    disc[0x20:0x20 + 14] = b"QILIN STAND-IN"
    # The apploader: its date, no code and no trailer.
    disc[0x2440:0x2440 + 10] = b"2026/01/01"
    # main.dol: one text section of 0x100 bytes at 0x80003100, its entry point.
    dol = bytearray(0x200)
    struct.pack_into(">I", dol, 0x00, 0x100)
    struct.pack_into(">I", dol, 0x48, 0x80003100)
    struct.pack_into(">I", dol, 0x90, 0x100)
    struct.pack_into(">I", dol, 0xE0, 0x80003100)
    for i in range(0x100, 0x200, 4):
        struct.pack_into(">I", dol, i, 0x60000000)  # nop
    disc[DOL_AT:DOL_AT + len(dol)] = dol
    # The file system table: the root and one file.
    names = b"a.bin\0"
    fst = struct.pack(">III", 0x01000000, 0, 2) + struct.pack(">III", 0, FILE_AT, 4) + names
    fst += b"\0" * (-len(fst) % 4)
    disc[FST_AT:FST_AT + len(fst)] = fst
    disc[FILE_AT:FILE_AT + 4] = b"QLN\n"
    struct.pack_into(">IIII", disc, 0x420, DOL_AT, FST_AT, len(fst), len(fst))
    with open(sys.argv[1], "wb") as out:
        out.write(disc)
    with open(sys.argv[2], "wb") as out:
        out.write(dol)


if __name__ == "__main__":
    main()

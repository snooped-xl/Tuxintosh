#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Prints the processor slices of Mach-O files: scripts/macho-archs.py FILE...

Exit status 0 if every file has an x86_64 slice, 1 otherwise. PLAN.md, phase 1, uses it to
make sure that a firmware root holds x86_64 code.
"""
import struct
import sys

CPU = {0x01000007: "x86_64", 0x0100000C: "arm64", 7: "i386", 12: "arm"}


def name(cputype: int, subtype: int) -> str:
    n = CPU.get(cputype, hex(cputype))
    sub = subtype & 0x00FFFFFF
    if n == "arm64" and sub == 2:
        return "arm64e"
    if n == "x86_64" and sub == 8:
        return "x86_64h"
    return n


def archs(path: str) -> list[str]:
    with open(path, "rb") as f:
        head = f.read(4096)
    if len(head) < 8:
        return []
    magic = struct.unpack(">I", head[:4])[0]
    if magic in (0xCAFEBABE, 0xCAFEBABF):  # fat, big-endian
        count = struct.unpack(">I", head[4:8])[0]
        size = 20 if magic == 0xCAFEBABE else 32
        return [name(*struct.unpack(">Ii", head[8 + i * size : 16 + i * size])) for i in range(min(count, 16))]
    if struct.unpack("<I", head[:4])[0] == 0xFEEDFACF:  # thin, 64-bit
        return [name(*struct.unpack("<Ii", head[4:12]))]
    return []


def main() -> int:
    ok = True
    for path in sys.argv[1:]:
        try:
            a = archs(path)
        except OSError as e:
            a = []
            print(f"{path}: {e.strerror}")
        else:
            print(f"{path}: {' '.join(a) if a else 'not a Mach-O file'}")
        ok = ok and any(x.startswith("x86_64") for x in a)
    return 0 if ok and len(sys.argv) > 1 else 1


if __name__ == "__main__":
    sys.exit(main())

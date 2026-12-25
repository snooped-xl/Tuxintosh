#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Names guest addresses of the shared cache: scripts/sym.py [-r ROOT] ADDR...

Prints the image and the nearest symbol below each address. The cache keeps only the
symbols that an image exports, so a name can be that of an earlier function. The layout
of the cache header is that of dyld's dyld_cache_format.h.
"""
import glob, mmap, os, struct, sys

def main():
    args = sys.argv[1:]
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "work", "root-intel")
    if args[:1] == ["-r"]:
        root, args = args[1], args[2:]
    files = []
    for d in ("System/Library/dyld", "System/Cryptexes/OS/System/Library/dyld"):
        files += [f for f in glob.glob(os.path.join(root, d, "dyld_shared_cache_x86_64*"))
                  if not f.endswith((".symbols", ".map"))]
    if not files or not args:
        sys.exit(__doc__)
    maps, first = [], None
    for f in sorted(files):
        with open(f, "rb") as fh:
            m = mmap.mmap(fh.fileno(), 0, prot=mmap.PROT_READ)
        if m[:4] != b"dyld":
            continue
        if first is None:
            first = m
        off, n = struct.unpack_from("<II", m, 16)
        for i in range(n):
            addr, size, foff = struct.unpack_from("<QQQ", m, off + 32 * i)
            maps.append((addr, size, foff, m))

    def read(addr, n):
        for a, s, fo, m in maps:
            if a <= addr < a + s:
                return m[fo + addr - a: fo + addr - a + n]
        return b""

    def cstr(addr):
        b = read(addr, 512)
        return b[:b.find(b"\0")].decode("utf-8", "replace")

    off, n = struct.unpack_from("<II", first, 0x1C0)
    base = maps[0][0]
    images = []
    for i in range(n):
        addr, _, _, poff = struct.unpack_from("<QQQI", first, off + 32 * i)
        end = first.find(b"\0", poff)
        images.append((addr, first[poff:end].decode()))
    images.sort()
    for arg in args:
        a = int(arg, 16)
        img = None
        for addr, path in images:
            if addr <= a:
                img = (addr, path)
        if not img:
            print(arg, "?")
            continue
        addr, path = img
        ncmds = struct.unpack_from("<I", read(addr + 16, 4))[0]
        at, link, sym, text_end = addr + 32, None, None, 0
        for _ in range(ncmds):
            cmd, size = struct.unpack("<II", read(at, 8))
            if cmd == 0x19:
                name = read(at + 8, 16).rstrip(b"\0")
                vmaddr, vmsize, fileoff = struct.unpack("<QQQ", read(at + 24, 24))
                if name == b"__LINKEDIT":
                    link = (vmaddr, fileoff)
                if name == b"__TEXT":
                    text_end = vmaddr + vmsize
            if cmd == 2:
                sym = struct.unpack("<IIII", read(at + 8, 16))
            at += size
        best = (0, "")
        if link and sym and a < text_end:
            symoff, nsyms, stroff, _ = sym
            tab = read(link[0] + symoff - link[1], nsyms * 16)
            for i in range(len(tab) // 16):
                strx, typ, _, _, value = struct.unpack_from("<IBBHQ", tab, 16 * i)
                if typ & 0xE0 or (typ & 0x0E) != 0x0E:
                    continue
                if best[0] < value <= a:
                    best = (value, cstr(link[0] + stroff - link[1] + strx))
        where = f"{best[1]} + {a - best[0]:#x}" if best[0] else f"+ {a - addr:#x}"
        print(arg, os.path.basename(path), where if a < text_end else "(past the image's text)")

main()

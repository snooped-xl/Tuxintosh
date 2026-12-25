#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Lists the exported symbols of one image of the shared cache and writes its __TEXT to a file.
# usage: cacheimg.py DYLD_DIR IMAGE_BASENAME OUT
import glob, mmap, os, struct, sys
d, want, out = sys.argv[1:4]
maps, first = [], None
for f in sorted(glob.glob(os.path.join(d, "dyld_shared_cache_x86_64h*"))):
    with open(f, "rb") as fh:
        m = mmap.mmap(fh.fileno(), 0, prot=mmap.PROT_READ)
    if m[:4] != b"dyld": continue
    first = first or m
    off, n = struct.unpack_from("<II", m, 16)
    for i in range(n):
        a, s, fo = struct.unpack_from("<QQQ", m, off + 32 * i)
        maps.append((a, s, fo, m))
def read(addr, n):
    for a, s, fo, m in maps:
        if a <= addr < a + s: return m[fo + addr - a: fo + addr - a + n]
    return b""
off, n = struct.unpack_from("<II", first, 0x1C0)
for i in range(n):
    addr, _, _, poff = struct.unpack_from("<QQQI", first, off + 32 * i)
    path = first[poff:first.find(b"\0", poff)].decode()
    if os.path.basename(path) != want: continue
    ncmds = struct.unpack_from("<I", read(addr + 16, 4))[0]
    at = addr + 32
    for _ in range(ncmds):
        cmd, size = struct.unpack("<II", read(at, 8))
        if cmd == 0x19:
            name = read(at + 8, 16).rstrip(b"\0")
            vmaddr, vmsize, fileoff = struct.unpack("<QQQ", read(at + 24, 24))
            if name == b"__LINKEDIT": link = (vmaddr, fileoff)
            if name == b"__TEXT":
                open(out, "wb").write(read(vmaddr, vmsize)); print("text %#x %#x" % (vmaddr, vmsize))
        if cmd == 2: sym = struct.unpack("<IIII", read(at + 8, 16))
        at += size
    symoff, nsyms, stroff, _ = sym
    tab = read(link[0] + symoff - link[1], nsyms * 16)
    for i in range(nsyms):
        strx, typ, _, _, value = struct.unpack_from("<IBBHQ", tab, 16 * i)
        if typ & 0xE0 or (typ & 0x0E) != 0x0E: continue
        b = read(link[0] + stroff - link[1] + strx, 200)
        print("%#x %s" % (value, b[:b.find(b"\0")].decode()))

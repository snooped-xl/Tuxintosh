#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Reads one frame from the panel link and writes it as a PNG: grab.py OUT [PORT]
import socket, struct, sys, zlib
s = socket.create_connection(("127.0.0.1", int(sys.argv[2]) if len(sys.argv) > 2 else 27042), timeout=10)
def rd(n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise SystemExit("link closed")
        b += c
    return b
while True:
    magic, w, h, seq = struct.unpack("<4I", rd(16))
    if magic == 0x42464449: break
px = rd(w * h * 4)
raw = b"".join(b"\0" + bytes(px[y*w*4:(y+1)*w*4]) for y in range(h))
def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
# colour type 6 (RGBA); the alpha byte is forced to opaque
row = bytearray(raw)
for y in range(h):
    base = y * (w * 4 + 1) + 1
    row[base + 3: base + w * 4: 4] = b"\xff" * w
open(sys.argv[1], "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(row), 3)) + chunk(b"IEND", b""))
print(w, h, seq, "distinct bytes", len(set(px[::997])))

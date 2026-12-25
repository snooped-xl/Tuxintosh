#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Sends input to the panel link. input.py drag X0 Y0 X1 Y1 | tap X Y | key USAGE | ptr X Y BUTTONS (new message)
# Also: click X Y | dclick X Y (two clicks in 0.25 s) | move X0 Y0 X1 Y1 [BUTTONS] | combo USAGE... (keys held
# together, for example combo 0xE3 0x11 for Command-N; 0xE3 Command, 0xE1 Shift, 0xE2 Option, 0xE0 Control)
# | rclick X Y (right button) | wheel DISTANCE (10 is one notch, positive scrolls down)
# | type TEXT (the keys of a US keyboard for TEXT; a line feed in TEXT is Return)
import socket, struct, sys, time
s = socket.create_connection(("127.0.0.1", 27042), timeout=10)
def touch(phase, x, y): s.sendall(struct.pack("<IIIff", 0x43544449, 0, phase, x, y))
def ptr(x, y, b): s.sendall(struct.pack("<IffII", 0x52504449, x, y, b, 0))
c = sys.argv[1]
if c == "type":  # type TEXT: the keys of a US keyboard for the text, and Return for a line feed
    def key(u, d): s.sendall(struct.pack("<IIIII", 0x594b4449, 7, u, d, 0)); time.sleep(0.03)
    plain = "abcdefghijklmnopqrstuvwxyz1234567890\n\x1b\b\t -=[]\\#;'`,./"
    shifted = "ABCDEFGHIJKLMNOPQRSTUVWXYZ!@#$%^&*()\n\x1b\b\t _+{}|\0:\"~<>?"  # the key 0x32 has no "~" on a US keyboard
    for ch in " ".join(sys.argv[2:]):
        up = ch in shifted and ch not in plain
        i = (shifted if up else plain).find(ch)
        if i < 0: sys.exit("input.py: no key for " + repr(ch))
        if up: key(0xE1, 1)
        key(4 + i, 1); key(4 + i, 0)
        if up: key(0xE1, 0)
    time.sleep(0.5); sys.exit(0)
a = [float(int(v, 0)) if v.lower().startswith("0x") else float(v) for v in sys.argv[2:]]
if c == "drag":
    touch(0, a[0], a[1]); time.sleep(0.05)
    for i in range(1, 21):
        touch(1, a[0] + (a[2]-a[0])*i/20, a[1] + (a[3]-a[1])*i/20); time.sleep(0.02)
    touch(2, a[2], a[3])
elif c == "tap":
    touch(0, a[0], a[1]); time.sleep(0.05); touch(2, a[0], a[1])
elif c == "key":
    for d in (1, 0):
        s.sendall(struct.pack("<IIIII", 0x594b4449, 7, int(a[0]), d, 0)); time.sleep(0.05)
elif c == "ptr":
    ptr(a[0], a[1], int(a[2]))
elif c == "move":   # pointer path from a to b with buttons
    for i in range(0, 21):
        ptr(a[0] + (a[2]-a[0])*i/20, a[1] + (a[3]-a[1])*i/20, int(a[4]) if len(a) > 4 else 0); time.sleep(0.02)
elif c == "click":
    ptr(a[0], a[1], 0); time.sleep(0.1); ptr(a[0], a[1], 1); time.sleep(0.1); ptr(a[0], a[1], 0)
elif c == "rclick":  # the right button (mask 2)
    ptr(a[0], a[1], 0); time.sleep(0.1); ptr(a[0], a[1], 2); time.sleep(0.1); ptr(a[0], a[1], 0)
elif c == "wheel":   # wheel DISTANCE: 10 is one notch, positive scrolls down
    s.sendall(struct.pack("<IfIII", 0x52434449, a[0], 0, 0, 0))
elif c == "dclick":
    ptr(a[0], a[1], 0); time.sleep(0.06)
    for i in range(2):
        ptr(a[0], a[1], 1); time.sleep(0.06); ptr(a[0], a[1], 0); time.sleep(0.06)
elif c == "combo":
    for u in a:
        s.sendall(struct.pack("<IIIII", 0x594b4449, 7, int(u), 1, 0)); time.sleep(0.08)
    for u in reversed(a):
        s.sendall(struct.pack("<IIIII", 0x594b4449, 7, int(u), 0, 0)); time.sleep(0.08)
else:
    sys.exit("input.py: unknown command " + c)
time.sleep(0.5)

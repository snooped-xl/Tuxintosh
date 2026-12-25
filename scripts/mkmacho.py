#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Wraps position-independent x86_64 code in a static Mach-O executable.

    scripts/mkmacho.py CODE.bin OUT

The LLVM linker for Mach-O makes no static executables (its -static is not implemented), and
its output needs dyld. The first guest tests must run before dyld does, so this writes the
file a static link would: __PAGEZERO, a __TEXT segment with the code on its second page, and
LC_UNIXTHREAD with the start address in rip. The layouts are the Mach-O format's
(mach-o/loader.h, mach/i386/thread_status.h: x86_THREAD_STATE64 is flavor 4, 42 words).
"""
import struct
import sys

PAGE = 0x1000
BASE = 0x100000000


def segment(name: bytes, vmaddr: int, vmsize: int, fileoff: int, filesize: int, prot: int, sections: bytes, nsects: int) -> bytes:
    return struct.pack("<II16sQQQQiiII", 0x19, 72 + len(sections), name, vmaddr, vmsize, fileoff, filesize,
                       prot, prot, nsects, 0) + sections


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    code = open(sys.argv[1], "rb").read()
    text_size = PAGE + (len(code) + PAGE - 1) // PAGE * PAGE
    entry = BASE + PAGE
    section = struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", entry, len(code), PAGE, 4, 0, 0,
                          0x80000400, 0, 0, 0)  # S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS
    state = [0] * 21  # rax rbx rcx rdx rdi rsi rbp rsp r8..r15 rip rflags cs fs gs
    state[16] = entry
    thread = struct.pack("<IIII", 0x5, 16 + 8 * 21, 4, 42) + struct.pack("<21Q", *state)
    cmds = (segment(b"__PAGEZERO", 0, BASE, 0, 0, 0, b"", 0)
            + segment(b"__TEXT", BASE, text_size, 0, text_size, 5, section, 1)
            + thread)
    header = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x01000007, 3, 2, 3, len(cmds), 0x1, 0)
    out = (header + cmds).ljust(PAGE, b"\0") + code.ljust(text_size - PAGE, b"\0")
    with open(sys.argv[2], "wb") as f:
        f.write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())

// SPDX-License-Identifier: GPL-3.0-or-later

// The first guest program of Apfelkern (PLAN.md, phase 2): a static x86_64 Mach-O that needs no
// library and no dyld. It writes a line with the BSD write call and ends with exit, both as
// raw `syscall` instructions (class 2 << 24 | number: write 4, exit 1).
// Build: scripts/build-guest.sh (clang and scripts/mkmacho.py; no macOS SDK).
    // Labels start with L: the assembler resolves them itself, with no relocation left for
    // a linker (scripts/mkmacho.py takes the section as it is).
    .text
    .globl start
start:
    movl $0x2000004, %eax           // write(1, Lmessage, length)
    movl $1, %edi
    leaq Lmessage(%rip), %rsi
    movl $(Lmessage_end - Lmessage), %edx
    syscall
    jc   Lfailed
    movl $0x2000001, %eax           // exit(0)
    xorl %edi, %edi
    syscall
Lfailed:
    movl $0x2000001, %eax           // exit(1): write gave an error
    movl $1, %edi
    syscall
    hlt

Lmessage:
    .ascii "hello from x86_64 macOS code on Linux\n"
Lmessage_end:

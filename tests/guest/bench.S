// SPDX-License-Identifier: GPL-3.0-or-later

// The cost of one system call (PLAN.md, phase 5): 1,000,000 getpid calls. The program
// always ends with status 0. Time it from outside: `time ikernel --root DIR /bench`.
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    movl $1000000, %ebx
Lloop:
    movl $0x2000014, %eax           // getpid()
    syscall
    decl %ebx
    jnz  Lloop
    movl $0x2000001, %eax           // exit(0)
    xorl %edi, %edi
    syscall
    hlt

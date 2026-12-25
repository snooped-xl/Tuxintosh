// SPDX-License-Identifier: GPL-3.0-or-later

// A system call from a stack that ends at its stack pointer (PLAN.md, phase 5): the
// kernel reads the stack arguments of a call from above the stack pointer, and must not
// fault where there is no memory. The program maps one page, puts the stack pointer 8
// bytes under its end (the page after it is not mapped: the kernel gives the lowest free
// address, and the test asks for the page above to be unmapped first), and calls getpid.
// Exit status: 0 pass, 1 mmap failed, 2 getpid failed.
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    movl $0x20000c5, %eax           // mmap(0, 0x2000, RW, MAP_ANON|MAP_PRIVATE, -1, 0)
    xorl %edi, %edi
    movl $0x2000, %esi
    movl $3, %edx
    movl $0x1002, %r10d
    movq $-1, %r8
    xorl %r9d, %r9d
    syscall
    jc   Lfail1
    movq %rax, %rbx
    movl $0x2000049, %eax           // munmap(page + 0x1000, 0x1000)
    leaq 0x1000(%rbx), %rdi
    movl $0x1000, %esi
    syscall
    leaq 0xff8(%rbx), %rsp          // sp + 8 is the first byte that is not mapped
    movl $0x2000014, %eax           // getpid()
    syscall
    jc   Lfail2
    testq %rax, %rax
    jle  Lfail2
    xorl %edi, %edi
    jmp  Lexit
Lfail1:
    movl $1, %edi
    jmp  Lexit
Lfail2:
    movl $2, %edi
Lexit:
    movl $0x2000001, %eax
    syscall
    hlt

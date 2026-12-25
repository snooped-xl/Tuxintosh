// SPDX-License-Identifier: GPL-3.0-or-later

// The nanotime fields of the commpage (PLAN.md, phase 3): the program computes
// mach_absolute_time as libsystem does, ns_base + (((tsc - tsc_base) * scale) >> 32),
// sleeps 50 ms in select, and computes it again. Exit status: 0 pass, 1 the version is
// not 14 or the generation is 0, 2 the time went by less than 40 ms or more than 2 s.
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    movabsq $0x7fffffe00000, %rbx
    cmpw $14, 0x1e(%rbx)
    jne  Lfail1
    cmpl $0, 0x68(%rbx)
    je   Lfail1
    call Lnow
    movq %rax, %r12

    subq $16, %rsp                  // struct timeval: 0 s, 50000 us
    movq $0, (%rsp)
    movq $50000, 8(%rsp)
    movl $0x200005d, %eax           // select(0, 0, 0, 0, &tv)
    xorl %edi, %edi
    xorl %esi, %esi
    xorl %edx, %edx
    xorl %r10d, %r10d
    movq %rsp, %r8
    syscall
    addq $16, %rsp

    call Lnow
    subq %r12, %rax
    cmpq $40000000, %rax
    jb   Lfail2
    movl $2000000000, %ecx
    cmpq %rcx, %rax
    ja   Lfail2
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

Lnow:
    rdtsc
    shlq $32, %rdx
    orq  %rdx, %rax
    subq 0x50(%rbx), %rax
    movl 0x58(%rbx), %ecx
    mulq %rcx                       // rdx:rax = delta * scale
    shrdq $32, %rdx, %rax
    addq 0x60(%rbx), %rax
    ret

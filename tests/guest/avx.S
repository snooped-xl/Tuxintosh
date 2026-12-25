// SPDX-License-Identifier: GPL-3.0-or-later

// The AVX registers across a signal (PLAN.md, phase 4). The program fills ymm5 (both
// halves) and ymm12, sends itself SIGUSR1, and the handler overwrites both registers and
// clears every upper half (vzeroupper), as compiled code does on its way out. After
// sigreturn the registers must hold the first values again: the interrupted code's.
// Needs a processor with AVX: on another the program ends on an illegal instruction.
// Exit status: 0 pass, 1 sigaction or kill failed,
// 3 ymm5 changed, 4 ymm12 changed, 5 sigreturn returned.
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    subq $32, %rsp
    leaq Lhandler(%rip), %rax
    movq %rax, (%rsp)
    leaq Ltramp(%rip), %rax
    movq %rax, 8(%rsp)
    movl $0, 16(%rsp)
    movl $0x40, 20(%rsp)            // SA_SIGINFO
    movl $0x200002e, %eax           // sigaction(30, &act, 0)
    movl $30, %edi
    movq %rsp, %rsi
    xorl %edx, %edx
    syscall
    jc   Lfail1

    vmovdqu Lpattern(%rip), %ymm5
    vmovdqu Lpattern+32(%rip), %ymm12
    movl $0x2000014, %eax           // getpid()
    syscall
    movq %rax, %rdi
    movl $0x2000025, %eax           // kill(pid, 30)
    movl $30, %esi
    movl $1, %edx
    syscall
    jc   Lfail1
    vpcmpeqb Lpattern(%rip), %ymm5, %ymm0
    vpmovmskb %ymm0, %eax
    cmpl $-1, %eax
    jne  Lfail3
    vpcmpeqb Lpattern+32(%rip), %ymm12, %ymm0
    vpmovmskb %ymm0, %eax
    cmpl $-1, %eax
    jne  Lfail4
    xorl %edi, %edi
    jmp  Lexit
Lfail1:
    movl $1, %edi
    jmp  Lexit
Lfail3:
    movl $3, %edi
    jmp  Lexit
Lfail4:
    movl $4, %edi
    jmp  Lexit
Lfail5:
    movl $5, %edi
Lexit:
    movl $0x2000001, %eax
    syscall
    hlt

Ltramp:
    movq %r8, %rbx
    movl %esi, %r15d
    movq %r9, %r14
    movq %rdi, %rax
    movl %edx, %edi
    movq %rcx, %rsi
    movq %r8, %rdx
    call *%rax
    movl $0x20000b8, %eax           // sigreturn(ucontext, style, token)
    movq %rbx, %rdi
    movl %r15d, %esi
    movq %r14, %rdx
    syscall
    jmp  Lfail5

Lhandler:
    vpcmpeqb %ymm5, %ymm5, %ymm5    // all ones
    vpxor %ymm12, %ymm12, %ymm12
    vzeroupper
    ret

Lpattern:
    .byte 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32
    .byte 101,102,103,104,105,106,107,108,109,110,111,112,113,114,115,116
    .byte 117,118,119,120,121,122,123,124,125,126,127,128,129,130,131,132

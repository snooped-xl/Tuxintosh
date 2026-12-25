// SPDX-License-Identifier: GPL-3.0-or-later

// A signal to a handler and back, from a static program (PLAN.md, phase 4, a first look).
// The program installs a handler for SIGUSR1 (30) with its own trampoline, as libsystem
// does with _sigtramp, and sends the signal to itself. The kernel enters the trampoline
// with rdi = handler, esi = style, edx = signal, rcx = siginfo, r8 = ucontext, r9 = token.
// The handler writes 0x5a into the saved r12 of the machine context (ucontext + 48 is the
// pointer to it, r12 is at 16 + 12 * 8 in it), so the test sees both that the handler ran
// with the right arguments and that sigreturn restores the registers from the context.
// Exit status: 0 pass, 1 sigaction failed, 2 kill failed, 3 r12 is not the handler's
// value, 4 r13 or the stack pointer changed, 5 sigreturn returned.
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    subq $32, %rsp                  // struct __sigaction: handler, trampoline, mask, flags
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

    movl $0x2000014, %eax           // getpid()
    syscall
    movq %rax, %rdi
    xorl %r12d, %r12d
    movabsq $0x1234567812345678, %r13
    movq %rsp, %r14
    movl $0x2000025, %eax           // kill(pid, 30)
    movl $30, %esi
    movl $1, %edx
    syscall
    jc   Lfail2
    cmpq $0x5a, %r12
    jne  Lfail3
    movabsq $0x1234567812345678, %rax
    cmpq %rax, %r13
    jne  Lfail4
    cmpq %rsp, %r14
    jne  Lfail4
    xorl %edi, %edi
    jmp  Lexit
Lfail1:
    movl $1, %edi
    jmp  Lexit
Lfail2:
    movl $2, %edi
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
    movl $0x2000001, %eax           // exit(edi)
    syscall
    hlt

// The trampoline: handler(signal, siginfo, ucontext), then sigreturn(ucontext, style, token).
Ltramp:
    movq %r8, %rbx
    movl %esi, %r15d
    movq %r9, %r14
    movq %rdi, %rax
    movl %edx, %edi
    movq %rcx, %rsi
    movq %r8, %rdx
    call *%rax
    movl $0x20000b8, %eax           // sigreturn
    movq %rbx, %rdi
    movl %r15d, %esi
    movq %r14, %rdx
    syscall
    jmp  Lfail5

Lhandler:
    cmpl $30, %edi
    jne  Lhret
    movq 48(%rdx), %rax             // uc_mcontext
    movq $0x5a, 112(%rax)           // its r12
Lhret:
    ret

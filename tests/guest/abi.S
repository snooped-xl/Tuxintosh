// SPDX-License-Identifier: GPL-3.0-or-later

// The system call convention of x86_64 Darwin, as a static program sees it (PLAN.md,
// phase 2). Each test that fails sets a bit of the exit status; 0 means all passed.
//   1   a BSD error: write to a closed descriptor gives carry set and rax = EBADF (9)
//   2   a BSD success clears carry: getpid gives a positive pid
//   4   a Mach trap (class 1): task_self_trap (28) gives a port name, not 0
//   8   the machine dependent call 3 sets the gs base: %gs:0 reads the block it named
//   16  the indirect system call (number 0): syscall(getpid) gives the same pid
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    xorl %ebx, %ebx                 // rbx: the failed tests

    movl $0x2000004, %eax           // write(99, ., 1)
    movl $99, %edi
    leaq Lok(%rip), %rsi
    movl $1, %edx
    syscall
    jnc  Lfail1
    cmpq $9, %rax
    je   Ltest2
Lfail1:
    orl  $1, %ebx

Ltest2:
    movl $0x2000014, %eax           // getpid()
    syscall
    jc   Lfail2
    movq %rax, %r12                 // r12: the pid
    testq %rax, %rax
    jg   Ltest4
Lfail2:
    orl  $2, %ebx

Ltest4:
    movl $0x100001c, %eax           // task_self_trap()
    syscall
    testl %eax, %eax
    jnz  Ltest8
    orl  $4, %ebx

Ltest8:
    subq $32, %rsp                  // a thread block on the stack, with a mark in it
    movabsq $0x1122334455667788, %rax
    movq %rax, (%rsp)
    movl $0x3000003, %eax           // thread_fast_set_cthread_self64(block)
    movq %rsp, %rdi
    syscall
    movabsq $0x1122334455667788, %rax
    cmpq %gs:0, %rax
    je   Ltest16
    orl  $8, %ebx
Ltest16:
    addq $32, %rsp

    movl $0x2000000, %eax           // syscall(SYS_getpid)
    movl $20, %edi
    syscall
    jc   Lfail16
    cmpq %r12, %rax
    je   Ldone
Lfail16:
    orl  $16, %ebx

Ldone:
    testl %ebx, %ebx
    jnz  Lexit
    movl $0x2000004, %eax           // write(1, "abi ok\n", 7)
    movl $1, %edi
    leaq Lok(%rip), %rsi
    movl $7, %edx
    syscall
Lexit:
    movl $0x2000001, %eax           // exit(failed tests)
    movl %ebx, %edi
    syscall
    hlt

Lok:
    .ascii "abi ok\n"

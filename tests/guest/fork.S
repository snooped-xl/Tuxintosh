// SPDX-License-Identifier: GPL-3.0-or-later

// fork and wait4 from a static program (PLAN.md, phase 4, a first look). Darwin's fork
// returns twice: in the parent rax is the child's pid and rdx is 0, in the child rdx is 1.
// The child ends with status 7; the parent waits for it and ends with 0 if wait4 gave the
// child's pid and that status, else with 1 (fork failed), 2 (wait4 failed) or 3 (the status).
// Build: scripts/build-guest.sh. Labels start with L (see hello.S).
    .text
    .globl start
start:
    movl $0x2000002, %eax           // fork()
    syscall
    jc   Lfail1
    testl %edx, %edx
    jnz  Lchild
    movq %rax, %r12                 // the child's pid

    subq $16, %rsp
    movl $0x2000007, %eax           // wait4(pid, &status, 0, 0)
    movq %r12, %rdi
    movq %rsp, %rsi
    xorl %edx, %edx
    xorl %r10d, %r10d
    syscall
    jc   Lfail2
    cmpq %r12, %rax
    jne  Lfail2
    movl (%rsp), %eax               // exited normally with 7: status 0x0700
    cmpl $0x0700, %eax
    jne  Lfail3
    xorl %edi, %edi
    jmp  Lexit
Lchild:
    movl $7, %edi
    jmp  Lexit
Lfail1:
    movl $1, %edi
    jmp  Lexit
Lfail2:
    movl $2, %edi
    jmp  Lexit
Lfail3:
    movl $3, %edi
Lexit:
    movl $0x2000001, %eax           // exit(edi)
    syscall
    hlt

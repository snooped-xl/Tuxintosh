// SPDX-License-Identifier: GPL-3.0-or-later

#include "host_stack.h"

// Entering guest code on x86_64, and the small routines the signal handler knows by
// address. The x86_64 form of iDroid kernel/entry.S, which is much shorter here: the guest
// and the host share no register. The guest's thread pointer is the gs base and the
// host's (bionic's) is the fs base, so a signal handler runs with the host's world as it
// is, and nothing is switched on the way in or out.
//
// The system calls of libsystem_kernel and the cache's dyld do not come through SIGSYS:
// the loader rewrites them to jump to idroid_fast_syscall_entry (below), which runs the
// call on the thread's host stack. Every other `syscall` of the guest takes the signal.

    .text

// void idroid_enter_guest_regs(const uint64_t regs[11])
//   regs[0..7]  arguments (the first six in rdi, rsi, rdx, rcx, r8, r9)
//   regs[8]     sp
//   regs[9]     pc
//   regs[10]    the guest's thread pointer (threads.h GuestRegs.x18): the gs base
    .globl idroid_enter_guest_regs
    .type idroid_enter_guest_regs, @function
idroid_enter_guest_regs:
    movq %rdi, %rbx
    movl $158, %eax                 // arch_prctl(ARCH_SET_GS, regs[10]): a host system call,
    movl $0x1001, %edi              // made from host code, so the filter lets it pass
    movq 80(%rbx), %rsi
    syscall
    movq 64(%rbx), %rsp
    movq 72(%rbx), %r11
    movq 0(%rbx), %rdi
    movq 8(%rbx), %rsi
    movq 16(%rbx), %rdx
    movq 24(%rbx), %rcx
    movq 32(%rbx), %r8
    movq 40(%rbx), %r9
    xorl %eax, %eax
    xorl %ebx, %ebx
    xorl %ebp, %ebp
    xorl %r10d, %r10d
    xorl %r12d, %r12d
    xorl %r13d, %r13d
    xorl %r14d, %r14d
    xorl %r15d, %r15d
    cld
    jmp *%r11
    .size idroid_enter_guest_regs, .-idroid_enter_guest_regs

// void idroid_signal_entry(int sig, siginfo_t*, void* ucontext)  (SA_SIGINFO|SA_ONSTACK)
    .globl idroid_signal_entry
    .type idroid_signal_entry, @function
idroid_signal_entry:
    jmp idroid_signal_dispatch
    .size idroid_signal_entry, .-idroid_signal_entry

// int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired)
// Fault-contained 32-bit compare-exchange on guest memory. Returns 1 on swap, 0 on mismatch
// (*expected updated), -1 on SIGSEGV/SIGBUS: signals.cpp sends a fault in
// [fault_lo, fault_hi) to recover.
    .globl idroid_guest_cas32
    .type idroid_guest_cas32, @function
    .globl idroid_guest_cas32_fault_lo
    .globl idroid_guest_cas32_fault_hi
    .globl idroid_guest_cas32_recover
idroid_guest_cas32:
    movl (%rsi), %eax
idroid_guest_cas32_fault_lo:
    lock cmpxchgl %edx, (%rdi)
idroid_guest_cas32_fault_hi:
    jne 1f
    movl $1, %eax
    ret
1:  movl %eax, (%rsi)
    xorl %eax, %eax
    ret
idroid_guest_cas32_recover:
    movl $-1, %eax
    ret
    .size idroid_guest_cas32, .-idroid_guest_cas32

    .section .note.GNU-stack,"",@progbits

// The fast system call entry (PLAN.md, phase 5; the x86_64 form of iDroid's
// idroid_fast_svc_entry). A rewritten `syscall` site jumps to its trampoline (loader.cpp,
// patch_shared_cache_fast_syscall), which jumps here with
//   rcx = the address after the `syscall` (where the call returns to)
//   r11 = the address in the trampoline that runs the call again (for a restart)
//   every other register, the stack and the SSE state as the guest has them.
// A real `syscall` destroys rcx and r11 too, so the guest expects nothing in them.
// The thread's ThreadHost is found through the host's thread pointer (fs), which guest
// code never changes: tuxintosh_fast_th is a thread-local variable of signals.cpp.
// The guest's registers go into th->fast_uc, laid out as the signal handler's ucontext, so
// trap::dispatch and all it calls (signal delivery, fork, sigreturn) work on it unchanged.
// The way out restores every register, the flags and the SSE state from there: a call
// that changed the whole context (sigreturn, a signal to deliver) returns into it.
#define TH_FAST_XSAVE 80
#define TH_FAST_Q   128
#define TH_FAST_UC  960
#define G(n)        (TH_FAST_UC + 40 + 8 * (n))   /* uc_mcontext.gregs[n] */
#define G_R8 0
#define G_R9 1
#define G_R10 2
#define G_R11 3
#define G_R12 4
#define G_R13 5
#define G_R14 6
#define G_R15 7
#define G_RDI 8
#define G_RSI 9
#define G_RBP 10
#define G_RBX 11
#define G_RDX 12
#define G_RAX 13
#define G_RCX 14
#define G_RSP 15
#define G_RIP 16
#define G_EFL 17

    .text
    .globl idroid_fast_syscall_entry
    .type idroid_fast_syscall_entry, @function
idroid_fast_syscall_entry:
    movq %r11, %fs:tuxintosh_fast_restart@tpoff
    movq %fs:tuxintosh_fast_th@tpoff, %r11
    movq %r8,  G(G_R8)(%r11)
    movq %r9,  G(G_R9)(%r11)
    movq %r10, G(G_R10)(%r11)
    movq %r12, G(G_R12)(%r11)
    movq %r13, G(G_R13)(%r11)
    movq %r14, G(G_R14)(%r11)
    movq %r15, G(G_R15)(%r11)
    movq %rdi, G(G_RDI)(%r11)
    movq %rsi, G(G_RSI)(%r11)
    movq %rbp, G(G_RBP)(%r11)
    movq %rbx, G(G_RBX)(%r11)
    movq %rdx, G(G_RDX)(%r11)
    movq %rax, G(G_RAX)(%r11)
    movq %rcx, G(G_RCX)(%r11)
    movq %rcx, G(G_RIP)(%r11)
    movq %rsp, G(G_RSP)(%r11)
    cmpb $0, TH_FAST_XSAVE(%r11)
    je   1f
    movl $7, %eax                  // x87, SSE and AVX (YMMH) states
    xorl %edx, %edx
    xsave64 TH_FAST_Q(%r11)
    // The Linux signal-frame description of the XSAVE state, so host_ymmh finds the
    // upper halves if a guest signal is delivered during this call.
    movl $0x46505853, TH_FAST_Q+464(%r11)  // _fpx_sw_bytes.magic1 = FP_XSTATE_MAGIC1
    movl $832, TH_FAST_Q+468(%r11)         // extended_size
    movq TH_FAST_Q+512(%r11), %rax         // xstate_bv header
    movq %rax, TH_FAST_Q+472(%r11)         // _fpx_sw_bytes.xfeatures
    movl $832, TH_FAST_Q+480(%r11)         // xstate_size
    jmp  2f
1:  fxsave64 TH_FAST_Q(%r11)
2:  // The host stack: inside the thread's block, so current_thread() and the alternate
    // signal stack both know it. Nothing was written under the guest's stack pointer.
    leaq TUXINTOSH_X86_HOST_STACK_SIZE - 32(%r11), %rsp
    pushfq
    popq %rax
    movq %rax, G(G_EFL)(%r11)
    andq $~0x40500, %rax           // host code: no guest TF (100), DF (400) or AC (40000)
    pushq %rax
    popfq
    xorl %ebp, %ebp
    movq %r11, %rdi
    leaq TH_FAST_UC(%r11), %rsi
    call idroid_fast_svc_dispatch

    // Back (also in a forked child, and in a workqueue thread that starts over).
    movq %rsp, %r11
    andq $~(TUXINTOSH_X86_HOST_STACK_SIZE - 1), %r11
    cmpb $0, TH_FAST_XSAVE(%r11)
    je   3f
    movl $7, %eax
    xorl %edx, %edx
    xrstor64 TH_FAST_Q(%r11)
    jmp  4f
3:  fxrstor64 TH_FAST_Q(%r11)
4:  movq G(G_RIP)(%r11), %rax
    movq %rax, %fs:tuxintosh_fast_pc@tpoff
    pushq G(G_EFL)(%r11)
    popfq
    movq G(G_R8)(%r11), %r8
    movq G(G_R9)(%r11), %r9
    movq G(G_R10)(%r11), %r10
    movq G(G_R12)(%r11), %r12
    movq G(G_R13)(%r11), %r13
    movq G(G_R14)(%r11), %r14
    movq G(G_R15)(%r11), %r15
    movq G(G_RDI)(%r11), %rdi
    movq G(G_RSI)(%r11), %rsi
    movq G(G_RBP)(%r11), %rbp
    movq G(G_RBX)(%r11), %rbx
    movq G(G_RDX)(%r11), %rdx
    movq G(G_RAX)(%r11), %rax
    movq G(G_RCX)(%r11), %rcx
    movq G(G_RSP)(%r11), %rsp
    movq G(G_R11)(%r11), %r11
    jmp *%fs:tuxintosh_fast_pc@tpoff
    .size idroid_fast_syscall_entry, .-idroid_fast_syscall_entry

    .section .note.GNU-stack,"",@progbits

// int idroid_guest_read3(uint64_t dst[3], const uint64_t* src)
// Reads three words of guest memory that may not be mapped (the stack arguments of a system
// call, arch/x86_64/trap.cpp). Returns 1, or 0 on SIGSEGV/SIGBUS: signals.cpp sends a
// fault in [fault_lo, fault_hi) to recover, as for idroid_guest_cas32.
    .text
    .globl idroid_guest_read3
    .type idroid_guest_read3, @function
    .globl idroid_guest_read3_fault_lo
    .globl idroid_guest_read3_fault_hi
    .globl idroid_guest_read3_recover
idroid_guest_read3:
idroid_guest_read3_fault_lo:
    movq 0(%rsi), %rax
    movq 8(%rsi), %rcx
    movq 16(%rsi), %rdx
idroid_guest_read3_fault_hi:
    movq %rax, 0(%rdi)
    movq %rcx, 8(%rdi)
    movq %rdx, 16(%rdi)
    movl $1, %eax
    ret
idroid_guest_read3_recover:
    xorl %eax, %eax
    ret
    .size idroid_guest_read3, .-idroid_guest_read3

    .section .note.GNU-stack,"",@progbits

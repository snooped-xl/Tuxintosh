// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's registers on x86_64, as the host's signal frame holds them, and the Darwin
// system call convention on them. ikernel on arm64 reads uc_mcontext.regs[], sp, pc and
// pstate directly (iDroid kernel/trap.cpp, signals.cpp); the x86_64 code goes through here.
//
// The convention (XNU osfmk/mach/i386/syscall_sw.h and the syscall stubs of
// libsystem_kernel):
//   rax              class << 24 | number: class 1 Mach trap, 2 BSD, 3 machine dependent
//   rdi rsi rdx r10 r8 r9, then 8(%rsp)...   arguments
//   rax, rdx         results; a BSD error is rax = errno with the carry flag set
//   rcx, r11         lost, as the `syscall` instruction loses them
#pragma once
#include <cstdint>
#include <ucontext.h>

namespace idroid::arch {

inline constexpr uint64_t kCarry = 1;        // rflags CF
inline constexpr uint64_t kSyscallLen = 2;   // bytes of `syscall` (0f 05)
inline constexpr uint32_t kClassShift = 24;
inline constexpr uint32_t kClassMach = 1, kClassBsd = 2, kClassMdep = 3, kClassDiag = 4;
inline constexpr uint32_t kNumberMask = 0x00FFFFFF;
// Machine dependent call 3: thread_fast_set_cthread_self64(base): the gs base.
inline constexpr uint32_t kMdepSetCthread = 3;

inline uint64_t& reg(ucontext_t* uc, int r) { return reinterpret_cast<uint64_t&>(uc->uc_mcontext.gregs[r]); }
inline uint64_t& pc(ucontext_t* uc) { return reg(uc, REG_RIP); }
inline uint64_t& sp(ucontext_t* uc) { return reg(uc, REG_RSP); }
inline uint64_t& fp(ucontext_t* uc) { return reg(uc, REG_RBP); }
inline uint64_t& flags(ucontext_t* uc) { return reg(uc, REG_EFL); }
inline uint64_t& result(ucontext_t* uc) { return reg(uc, REG_RAX); }
inline uint64_t& result2(ucontext_t* uc) { return reg(uc, REG_RDX); }

// The registers that carry the first six arguments, in order.
inline constexpr int kArgReg[6] = {REG_RDI, REG_RSI, REG_RDX, REG_R10, REG_R8, REG_R9};

// The guest's thread pointer is the gs base (Linux and bionic use fs).
bool set_thread_pointer(uint64_t base);
uint64_t thread_pointer();

}  // namespace idroid::arch

// SPDX-License-Identifier: GPL-3.0-or-later

// Trap dispatch on x86_64: every guest `syscall` arrives here (SIGSYS from seccomp).
// The x86_64 form of iDroid kernel/trap.cpp (commit bb5e85d), which stays in the tree as
// the reference and is not built. The families (bsd, mach) and the logs are the same; the
// registers and the call classes are x86_64's (regs.h).
#include "trap.h"

#include <asm/prctl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "proc.h"
#include "regs.h"
#include "signals.h"
#include "vm.h"

namespace idroid::arch {

bool set_thread_pointer(uint64_t base) { return syscall(SYS_arch_prctl, ARCH_SET_GS, base) == 0; }
uint64_t thread_pointer() {
  uint64_t base = 0;
  syscall(SYS_arch_prctl, ARCH_GET_GS, &base);
  return base;
}

}  // namespace idroid::arch

namespace idroid::trap {
namespace {

// The guest's return addresses: the frame-pointer chain (frames are in guest memory, which
// is this process's memory).
void log_frames(int tid, ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx", tid, (unsigned long long)arch::pc(uc));
  uint64_t fp = arch::fp(uc);
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    memcpy(f, reinterpret_cast<void*>(fp), 16);
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)f[1]);
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

// The call's arguments: six in registers, the rest above the return address on the stack.
void arguments(ucontext_t* uc, uint64_t* a, int first_reg) {
  int i = 0;
  for (int r = first_reg; r < 6; ++r) a[i++] = arch::reg(uc, arch::kArgReg[r]);
  // Three words of the stack, read in place: no host call on the way of every guest call.
  // Where they are not all mapped (a stack that ends here), the call has none of them.
  const uint64_t stack = arch::sp(uc) + 8;
  uint64_t words[3] = {0, 0, 0};
  if (!vm::range_in_guest(stack, sizeof words) || !idroid_guest_read3(words, reinterpret_cast<const uint64_t*>(stack)))
    words[0] = words[1] = words[2] = 0;
  for (int w = 0; i < 9 && w < 3; ++i, ++w) a[i] = words[w];
  for (; i < 9; ++i) a[i] = 0;
}

}  // namespace

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

static void call(ucontext_t* uc) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  Ctx c{uc, current_thread()};
  const int tid = c.th ? c.th->host_tid : 0;
  const uint64_t orig_rax = arch::result(uc);
  const uint64_t orig_flags = arch::flags(uc);
  const uint32_t cls = static_cast<uint32_t>(orig_rax) >> arch::kClassShift;
  int n = static_cast<int>(orig_rax & arch::kNumberMask);

  if (cls == arch::kClassMdep) {
    if (static_cast<uint32_t>(n) == arch::kMdepSetCthread) {
      const uint64_t base = arch::reg(uc, REG_RDI);
      if (c.th) c.th->tsd = base;
      arch::set_thread_pointer(base);
      arch::result(uc) = 0;
    } else {
      ILOG(kMissing, "machine dependent call %d", n);
      arch::result(uc) = 0;
    }
    return;
  }
  if (cls == arch::kClassMach) {
    uint64_t a[9];
    arguments(uc, a, 0);
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", tid, mach_name(n),
         (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
         (unsigned long long)a[3], (unsigned long long)a[4], (unsigned long long)a[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(tid, uc);
    uint64_t kr = mach(c, n, a);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", tid, mach_name(n),
         (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
         (unsigned long long)a[3], (unsigned long long)kr);
    arch::result(uc) = kr;
    return;
  }
  if (cls != arch::kClassBsd) {
    ILOG(kMissing, "system call class %u number %d", cls, n);
    arch::result(uc) = static_cast<uint64_t>(darwin::ENOSYS_);
    arch::flags(uc) |= arch::kCarry;
    return;
  }

  uint64_t a[9];
  if (n == 0) {  // the indirect system call: the number is the first argument
    n = static_cast<int>(arch::reg(uc, REG_RDI));
    arguments(uc, a, 1);
  } else {
    arguments(uc, a, 0);
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", tid, bsd_name(n), (unsigned long long)a[0],
       (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(tid, uc);
  if (__builtin_expect(n == gen::B_sigreturn, 0)) {
    int err = 0;
    if (guest_sigreturn(c.th, uc, a[0], static_cast<int>(a[1]), &err)) {
      ILOG(kTrap, "[%d] sigreturn(%#llx, %#llx) -> pc %#llx", tid, (unsigned long long)a[0],
           (unsigned long long)a[1], (unsigned long long)arch::pc(uc));
      return;
    }
    if (err) {
      arch::result(uc) = static_cast<uint64_t>(err);
      arch::flags(uc) |= arch::kCarry;
    } else {
      arch::result(uc) = 0;
      arch::result2(uc) = 0;
      arch::flags(uc) &= ~arch::kCarry;
    }
    return;
  }
  Sys r = bsd(c, n, a);
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", tid, bsd_name(n), (unsigned long long)a[0],
       (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  if (__builtin_expect(r.err != 0, 0)) {
    if (__builtin_expect(r.err == darwin::EINTR_ && c.th != nullptr, 0)) {
      switch (n) {
        case gen::B_read: case gen::B_read_nocancel:
        case gen::B_write: case gen::B_write_nocancel:
        case gen::B_pread: case gen::B_pread_nocancel:
        case gen::B_pwrite: case gen::B_pwrite_nocancel:
        case gen::B_readv: case gen::B_readv_nocancel:
        case gen::B_writev: case gen::B_writev_nocancel:
        case gen::B_wait4: case gen::B_wait4_nocancel:
        case gen::B_waitid: case gen::B_waitid_nocancel:
        case gen::B_accept: case gen::B_accept_nocancel:
        case gen::B_recvfrom: case gen::B_recvfrom_nocancel:
        case gen::B_recvmsg: case gen::B_recvmsg_nocancel:
        case gen::B_sendto: case gen::B_sendto_nocancel:
        case gen::B_sendmsg: case gen::B_sendmsg_nocancel:
        case gen::B_flock:
          // To run the call again: back to the `syscall`, with the number in rax again. The
          // arguments are still in their registers (the error path writes rax alone).
          // A call that came through the fast entry runs again from its trampoline: the
          // site itself is a jump now (loader.cpp, patch_shared_cache_fast_syscall).
          c.th->restart_pc = uc == &c.th->fast_uc ? tuxintosh_fast_restart : arch::pc(uc) - arch::kSyscallLen;
          c.th->restart_x0 = arch::reg(uc, REG_RDI);
          c.th->restart_x16 = orig_rax;
          c.th->restart_pstate = orig_flags;
          c.th->can_restart = 1;
          break;
        default:
          break;
      }
    }
    arch::result(uc) = static_cast<uint64_t>(r.err);
    arch::flags(uc) |= arch::kCarry;
  } else {
    arch::result(uc) = r.v0;
    arch::result2(uc) = r.v1;
    arch::flags(uc) &= ~arch::kCarry;
  }
}

// Every system call of the guest. A thread of a process that ends, by another one's doing, neither
// begins one nor gets back from it (iDroid c8d62df kernel/trap.cpp).
void dispatch(ucontext_t* uc) {
  proc::stay_if_ending();
  call(uc);
  proc::stay_if_ending();
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap

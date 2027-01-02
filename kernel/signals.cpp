// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(__x86_64__) && defined(__linux__)
#include "arch/x86_64/voice_cpu.h"
#endif

#include "signals.h"

#include <asm/sigcontext.h>
#include <climits>
#include <cstdio>
#include <cstdint>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <fcntl.h>
#include <time.h>
#include <cstdlib>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <linux/futex.h>

#include "commpage.h"
#include "darwin.h"
#include "isa_compat.h"
#include "kevent.h"
#include "ipc.h"
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "proc.h"
#include "shm.h"
#include "trap.h"
#include "vm.h"

#ifdef __x86_64__
#include <cpuid.h>
#include "regs.h"
#include "start.h"
#endif

extern "C" void idroid_signal_entry(int, siginfo_t*, void*);

// Tuxintosh: the registers of a host signal frame that the code below reads on both
// processors. x86_64 has no link register: UC_LR is 0 there.
#ifdef __x86_64__
#define UC_PC(uc) (idroid::arch::pc(uc))
#define UC_SP(uc) (idroid::arch::sp(uc))
#define UC_FP(uc) (idroid::arch::fp(uc))
#define UC_LR(uc) (uint64_t{0})
#else
#define UC_PC(uc) ((uc)->uc_mcontext.pc)
#define UC_SP(uc) ((uc)->uc_mcontext.sp)
#define UC_FP(uc) ((uc)->uc_mcontext.regs[29])
#define UC_LR(uc) ((uc)->uc_mcontext.regs[30])
#endif

namespace idroid {
namespace d = darwin;

namespace {
// Host-TLS mirror of this thread's ThreadHost so idroid_enter_guest_regs can load
// ThreadHost* into TPIDR_EL0 even when called from a regular host pthread stack.
thread_local ThreadHost* g_tls_th = nullptr;
#ifdef __x86_64__  // Tuxintosh: see signals.h
extern "C" {
__thread ThreadHost* tuxintosh_fast_th = nullptr;
__thread uint64_t tuxintosh_fast_restart = 0;
__thread uint64_t tuxintosh_fast_pc = 0;
}
#endif
}  // namespace

// Darwin POSIX signals that ikernel safely maps to Linux signals for guest delivery/masking.
// Fault signals (SIGILL/SIGTRAP/SIGFPE/SIGBUS/SIGSEGV/SIGSYS), uncatchable signals
// (SIGKILL/SIGSTOP), and ikernel internal signals (kDumpSignal/kSuspendSignal) are excluded.
static constexpr int kDeliverableDarwinSigs[] = {
    1 /*SIGHUP*/,  2 /*SIGINT*/,   3 /*SIGQUIT*/,  6 /*SIGABRT*/,  13 /*SIGPIPE*/,
    14 /*SIGALRM*/, 15 /*SIGTERM*/, 16 /*SIGURG*/,  18 /*SIGTSTP*/, 19 /*SIGCONT*/,
    20 /*SIGCHLD*/, 21 /*SIGTTIN*/, 22 /*SIGTTOU*/, 23 /*SIGIO*/,   24 /*SIGXCPU*/,
    25 /*SIGXFSZ*/, 26 /*SIGVTALRM*/, 27 /*SIGPROF*/, 28 /*SIGWINCH*/, 30 /*SIGUSR1*/,
    31 /*SIGUSR2*/,
};

static bool is_deliverable_darwin_sig(int dsig) {
  for (int s : kDeliverableDarwinSigs)
    if (s == dsig) return true;
  return false;
}

static int deliverable_linux_to_darwin(int lsig) {
  if (lsig == SIGSYS || lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL ||
      lsig == SIGTRAP || lsig == SIGFPE || lsig == kDumpSignal || lsig == kSuspendSignal || lsig == kExecSignal)
    return 0;
  int dsig = proc::linux_signal_to_darwin(lsig);
  return is_deliverable_darwin_sig(dsig) ? dsig : 0;
}

static constexpr uint32_t kUncatchableDarwinMask = (1u << (9 - 1)) | (1u << (17 - 1));

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kExecSignal);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&set, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &set, &old);
  int r = pthread_create(t, attr, main, arg);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  return r;
}

// kDumpSignal reaches guest threads only: the signal entry finds a thread's block from its
// alternate stack, which the kernel's own threads (timers, the panel's link) do not have.
// The process starts with it blocked, and a thread takes it while it can run guest code.
static void dump_signal_mask(int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  sigaddset(&set, kExecSignal);
  pthread_sigmask(how, &set, nullptr);
}
extern char g_exe_path[1024];

namespace {

// The blocks (a thread's ThreadHost and the stack its traps run on) of threads that have
// ended. A thread cannot unmap the stack it is ending on, so its block waits here until
// the thread is gone and the next new thread takes it over.
struct Retired {
  uint64_t base;
  int32_t tid;
};
constexpr int kMaxRetired = 256;
Retired g_retired[kMaxRetired];
int g_nretired = 0;
std::atomic<int> g_retired_lock{0};

struct RetiredHold {
  RetiredHold() { while (g_retired_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~RetiredHold() { g_retired_lock.store(0, std::memory_order_release); }
};

bool thread_gone(int32_t tid) { return syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH; }

// A retired block whose thread is gone (0: none).
uint64_t take_retired() {
  RetiredHold h;
  for (int i = 0; i < g_nretired; ++i)
    if (thread_gone(g_retired[i].tid)) {
      uint64_t base = g_retired[i].base;
      g_retired[i] = g_retired[--g_nretired];
      return base;
    }
  return 0;
}

// The threads that can run guest code, for thread_suspend_port to find by their ports.
constexpr int kMaxLive = 1024;
std::atomic<ThreadHost*> g_live[kMaxLive];

void live_add(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* none = nullptr;
    if (slot.compare_exchange_strong(none, th)) return;
  }
  logf("ikernel: more than %d threads: thread_suspend will not find thread %d", kMaxLive, th->host_tid);
}

void live_remove(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* was = th;
    if (slot.compare_exchange_strong(was, nullptr)) return;
  }
}

ThreadHost* live_find(uint32_t port) {
  if (!port) return nullptr;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE) == port) return th;
  }
  return nullptr;
}

long futex(int32_t* word, int op, int32_t val, const struct timespec* ts = nullptr) {
  return syscall(SYS_futex, word, op, val, ts, nullptr, 0);
}

int32_t load(const int32_t* w) { return __atomic_load_n(w, __ATOMIC_SEQ_CST); }

// Stands still with the guest registers `uc` while the thread is suspended.
void park(ThreadHost* th, ucontext_t* uc) {
  int saved = errno;
  for (;;) {
    th->stopped_uc = uc;
    __atomic_store_n(&th->stopped, 1, __ATOMIC_SEQ_CST);
    futex(&th->stopped, FUTEX_WAKE_PRIVATE, INT32_MAX);
    for (int32_t c; (c = load(&th->suspend_count)) > 0 && !retiring_on_exec();) futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
    __atomic_store_n(&th->stopped, 0, __ATOMIC_SEQ_CST);
    // A suspend between the count reaching 0 and `stopped` clearing saw the thread stopped:
    // it stays so.
    if (load(&th->suspend_count) == 0 || retiring_on_exec()) break;
  }
  errno = saved;
}

// Darwin arm64 signal ABI structures (public XNU/Darwin layouts for 64-bit arm64).
struct DarwinSigInfo {
  int32_t signo;
  int32_t err;
  int32_t code;
  int32_t pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr;
  uint64_t value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(DarwinSigInfo) == 104);

struct DarwinSigAltStack {
  uint64_t ss_sp;
  uint64_t ss_size;
  int32_t ss_flags;
  int32_t _pad;
};
static_assert(sizeof(DarwinSigAltStack) == 24);

struct DarwinUContext64 {
  int32_t uc_onstack;
  uint32_t uc_sigmask;
  DarwinSigAltStack uc_stack;
  uint64_t uc_link;
  uint64_t uc_mcsize;
  uint64_t uc_mcontext;
};
static_assert(sizeof(DarwinUContext64) == 56);

#ifdef __x86_64__
// Tuxintosh: the x86_64 machine context (XNU's mach/i386/_structs.h: x86_exception_state64,
// x86_thread_state64, x86_float_state64, and i386/_mcontext.h: mcontext64). The float state
// is an FXSAVE image between two reserved fields. The AVX flavors (mcontext_avx64) are not
// made: the guest sees the plain mcontext64. The upper halves of ymm0..15 are kept all the
// same, in a part of the signal frame after the machine context that is the kernel's own
// (DarwinSigFrame.ymmh), and sigreturn puts them back: code that a signal interrupted in
// the middle of AVX work goes on with its registers whole, whatever the handler did.
struct DarwinExceptionState64 {
  uint16_t trapno;
  uint16_t cpu;
  uint32_t err;
  uint64_t faultvaddr;
};
struct DarwinThreadState64 {
  uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
  uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
  uint64_t rip, rflags, cs, fs, gs;
};
static_assert(sizeof(DarwinThreadState64) == 168);
struct DarwinFloatState64 {
  int32_t fpu_reserved[2];
  uint8_t fxsave[512];
  int32_t fpu_reserved1;
};
static_assert(sizeof(DarwinFloatState64) == 524);
struct DarwinMContext64 {
  DarwinExceptionState64 es;
  DarwinThreadState64 ss;
  DarwinFloatState64 fs;
};
static_assert(sizeof(DarwinMContext64) == 712);
// The flags a guest may set through a signal frame: the arithmetic flags and DF.
constexpr uint64_t kUserFlags = 0xCD5;
constexpr uint64_t kFlagDF = 0x400, kFlagTF = 0x100, kFlagAC = 0x40000;

void thread_state_from_host(DarwinThreadState64* ss, ucontext_t* uc) {
  auto* g = uc->uc_mcontext.gregs;
  auto r = [&](int reg) { return static_cast<uint64_t>(g[reg]); };
  *ss = {r(REG_RAX), r(REG_RBX), r(REG_RCX), r(REG_RDX), r(REG_RDI), r(REG_RSI), r(REG_RBP), r(REG_RSP),
         r(REG_R8),  r(REG_R9),  r(REG_R10), r(REG_R11), r(REG_R12), r(REG_R13), r(REG_R14), r(REG_R15),
         r(REG_RIP), r(REG_EFL), r(REG_CSGSFS) & 0xFFFF, (r(REG_CSGSFS) >> 32) & 0xFFFF,
         (r(REG_CSGSFS) >> 16) & 0xFFFF};
}
#else
struct DarwinExceptionState64 {
  uint64_t far;
  uint32_t esr;
  uint32_t exception;
};

struct DarwinThreadState64 {
  uint64_t x[29];
  uint64_t fp;
  uint64_t lr;
  uint64_t sp;
  uint64_t pc;
  uint32_t cpsr;
  uint32_t pad;
};
static_assert(sizeof(DarwinThreadState64) == 272);

struct DarwinNeonState64 {
  uint64_t v[64];
  uint32_t fpsr;
  uint32_t fpcr;
  uint64_t pad;
};
static_assert(sizeof(DarwinNeonState64) == 528);

struct DarwinMContext64 {
  DarwinExceptionState64 es;
  DarwinThreadState64 ss;
  DarwinNeonState64 ns;
};
static_assert(sizeof(DarwinMContext64) == 816);
#endif

struct alignas(16) DarwinSigFrame {
  DarwinSigInfo si;
  uint8_t _pad0[8];
  DarwinUContext64 uc;
  uint8_t _pad1[8];
  DarwinMContext64 mc;
#ifdef __x86_64__
  // Tuxintosh: not the guest's (see the note at DarwinExceptionState64). The mark is kYmmhMark
  // xor the address of ymmh, so a context the guest made or moved itself has none.
  uint64_t ymmh_mark;
  uint8_t ymmh[256];
#endif
};
#ifdef __x86_64__
constexpr uint64_t kYmmhMark = 0x694c696e594d4d48ull;  // "iLinYMMH"

// The upper halves of ymm0..15 in the extended state the host kernel saves in a signal
// frame: an XSAVE image in the standard format, the FXSAVE image first (whose bytes 464..
// say what follows, with the magic FP_XSTATE_MAGIC1), a 64-byte header at 512 (its first
// word the bitmap of the states that are not in their initial form), and the AVX state at
// 576. Null where the context has none (the fast system call's frame, an old host).
uint8_t* host_ymmh(ucontext_t* uc, uint64_t** xstate_bv) {
  auto* fp = reinterpret_cast<uint8_t*>(uc->uc_mcontext.fpregs);
  if (!fp) return nullptr;
  uint32_t magic, xstate_size;
  uint64_t features;
  memcpy(&magic, fp + 464, 4);
  memcpy(&features, fp + 472, 8);
  memcpy(&xstate_size, fp + 480, 4);
  if (magic != 0x46505853u || !(features & 4) || xstate_size < 576 + 256) return nullptr;
  *xstate_bv = reinterpret_cast<uint64_t*>(fp + 512);
  return fp + 576;
}
#endif
static_assert(__builtin_offsetof(DarwinSigFrame, uc) == 112);
static_assert(__builtin_offsetof(DarwinSigFrame, mc) == 176);
static_assert((sizeof(DarwinSigFrame) & 15) == 0);

constexpr int kDarwinSaOnstack = 0x0001;
constexpr int kDarwinSaRestart = 0x0002;
constexpr int kDarwinSaResethand = 0x0004;
constexpr int kDarwinSaNocldstop = 0x0008;
constexpr int kDarwinSaNodefer = 0x0010;
constexpr int kDarwinSaNocldwait = 0x0020;
constexpr int kDarwinSaSiginfo = 0x0040;
constexpr int kDarwinSsOnstack = 0x0001;
constexpr int kDarwinSsDisable = 0x0004;
constexpr int kUcTrad = 1;
constexpr int kUcFlavor = 30;
constexpr uint32_t kUcSetAltStack = 0x40000000u;
constexpr uint32_t kUcResetAltStack = 0x80000000u;

struct GuestSigAction {
  uint64_t handler;  // 0 = SIG_DFL, 1 = SIG_IGN, else user handler
  uint64_t tramp;    // _sigtramp address from libsystem_platform
  uint32_t mask;     // Darwin 32-bit sa_mask
  int32_t flags;     // Darwin SA_* flags
};

GuestSigAction g_guest_actions[32];
std::atomic<int> g_sigact_lock{0};
std::atomic<uint32_t> g_pending_guest_sigs{0};
// Tuxintosh: a process signal can be queued by a host thread with no
// guest frame, or passed on by a thread which has begun exiting. The
// recipient of that signal need not be the thread in sigsuspend. Use a
// per-process wait sequence for both these cases and local deliveries.
alignas(4) int32_t g_sigwait_sequence = 0;
std::atomic<uint32_t> g_sigsuspend_waiters{0};
static_assert(std::atomic<uint32_t>::is_always_lock_free);
void signal_pending_changed() {
  // Publish after the pending bit. A waiter registers before loading
  // the sequence, so it sees the new value or is included in the wake.
  __atomic_add_fetch(&g_sigwait_sequence, 1, __ATOMIC_SEQ_CST);
  if (g_sigsuspend_waiters.load(std::memory_order_seq_cst)) {
    const int saved = errno;
    futex(&g_sigwait_sequence, FUTEX_WAKE_PRIVATE, INT32_MAX);
    errno = saved;
  }
}

std::atomic<bool> g_sigchld_autoreap{false};
std::atomic<bool> g_sigchld_caught{false};
std::atomic<bool> g_need_reap_children{false};
siginfo_t g_pending_siginfo[32];
int32_t g_pending_sender_pid[32];

int32_t translate_sender_pid(const siginfo_t* lsi) {
  if (!lsi) return 0;
  int32_t gpid = (lsi->si_pid > 0) ? proc::guest_pid_of_signal_safe(lsi->si_pid) : -1;
  return gpid > 0 ? gpid : lsi->si_pid;
}

struct SigActHold {
  SigActHold() { while (g_sigact_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~SigActHold() { g_sigact_lock.store(0, std::memory_order_release); }
};

// Tuxintosh: the signals that a knote of this process watches (bit dsig - 1), and how often each
// came (see watch_signal).
std::atomic<uint32_t> g_watched_sigs{0};
std::atomic<uint32_t> g_sig_counts[32];

// Tuxintosh: report each watched delivery once for async and synchronous waits.
bool note_watched_signal(int dsig) {
  if (dsig == 20 || !(g_watched_sigs.load(std::memory_order_acquire) & (1u << (dsig - 1)))) return false;
  g_sig_counts[dsig].fetch_add(1, std::memory_order_release);
  if (std::atomic<uint32_t>* w = proc::events_word()) shm::wake_all(w);
  return true;
}

// The host handler for an ignored signal that a knote watches. Called with the lock held.
void catch_watched_signal(int lsig) {
  struct sigaction sa{};
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;  // ignored: no call of the guest ends with EINTR
  sigaction(lsig, &sa, nullptr);
}

#ifndef __x86_64__  // Tuxintosh
fpsimd_context* find_fpsimd(mcontext_t& m) {
  auto* p = m.__reserved;
  auto* end = p + sizeof m.__reserved;
  while (static_cast<size_t>(end - p) >= sizeof(_aarch64_ctx)) {
    auto* hdr = reinterpret_cast<_aarch64_ctx*>(p);
    if (hdr->size < sizeof *hdr || (hdr->size & 15) || hdr->size > end - p) break;
    if (hdr->magic == FPSIMD_MAGIC && hdr->size == sizeof(fpsimd_context))
      return reinterpret_cast<fpsimd_context*>(p);
    p += hdr->size;
  }
  return nullptr;
}
#endif

// Tuxintosh: XNU excludes a thread marked UT_NO_SIGMASK from process signal
// selection. In particular, bsdthread_terminate keeps the host leader parked
// forever. Let Linux choose a surviving thread, without altering the Darwin
// mask pthread_sigmask reports or blocking any of the kernel's own signals.
bool exiting(const ThreadHost* th) {
  return th && __atomic_load_n(&th->exiting, __ATOMIC_ACQUIRE);
}

uint32_t host_mask(const ThreadHost* th, uint32_t dmask) {
  if (!exiting(th)) return dmask;
  uint32_t mask = UINT32_MAX;
  // A watched, ignored signal only posts a knote. It must remain observable
  // even if every other worker has the signal blocked.
  const uint32_t watched = g_watched_sigs.load(std::memory_order_acquire);
  for (int dsig : kDeliverableDarwinSigs) {
    const uint32_t bit = 1u << (dsig - 1);
    if ((watched & bit) && __atomic_load_n(&g_guest_actions[dsig].handler, __ATOMIC_RELAXED) == 1)
      mask &= ~bit;
  }
  return mask;
}

void sync_host_sigmask(uint32_t dmask) {
  sigset_t add{}, del{};
  sigemptyset(&add);
  sigemptyset(&del);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(&add, lsig);
    else sigaddset(&del, lsig);
  }
  pthread_sigmask(SIG_BLOCK, &add, nullptr);
  pthread_sigmask(SIG_UNBLOCK, &del, nullptr);
}

uint32_t read_host_sigmask_darwin() {
  sigset_t cur{};
  sigemptyset(&cur);
  pthread_sigmask(SIG_SETMASK, nullptr, &cur);
  uint32_t dmask = 0;
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0 && sigismember(&cur, lsig) == 1) dmask |= 1u << (dsig - 1);
  }
  return dmask;
}

void apply_darwin_mask_to_sigset(uint32_t dmask, sigset_t* set) {
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig <= 0) continue;
    if (dmask & (1u << (dsig - 1))) sigaddset(set, lsig);
    else sigdelset(set, lsig);
  }
}

bool deliver_guest_signal_frame(ThreadHost* th, ucontext_t* uc, int dsig, const GuestSigAction& act,
                                const siginfo_t* lsi, int32_t sender_pid, uint32_t saved_dmask,
                                bool from_host_signal, uint64_t fault_addr = 0) {
  if (act.handler <= 1 || !act.tramp || !vm::in_guest(act.tramp)) return false;
#ifndef __x86_64__  // Tuxintosh
  auto& m = uc->uc_mcontext;
#endif
  uint64_t frame_sp = 0;
  bool use_alt = false;
  if ((act.flags & kDarwinSaOnstack) && th && !(th->altstack_flags & kDarwinSsDisable) &&
      !th->on_altstack && th->altstack_sp && th->altstack_size >= sizeof(DarwinSigFrame) + 128) {
    frame_sp = (th->altstack_sp + th->altstack_size - sizeof(DarwinSigFrame)) & ~15ull;
    use_alt = true;
  } else {
    if (UC_SP(uc) < sizeof(DarwinSigFrame) + 128) return false;
    frame_sp = (UC_SP(uc) - 128 - sizeof(DarwinSigFrame)) & ~15ull;
  }
#ifdef __x86_64__
  // Tuxintosh: the handler starts as a called function does, with a return address (none: 0)
  // on the stack under the frame.
  if (!vm::range_in_guest(frame_sp - 8, sizeof(DarwinSigFrame) + 8)) return false;
#else
  if (!vm::range_in_guest(frame_sp, sizeof(DarwinSigFrame))) return false;
#endif

  DarwinSigFrame frame{};
  frame.si.signo = dsig;
  if (lsi) {
    frame.si.err = lsi->si_errno ? d::err(lsi->si_errno) : 0;
    frame.si.code = lsi->si_code;
    frame.si.pid = sender_pid;
    frame.si.uid = lsi->si_uid;
    frame.si.status = lsi->si_status;
    // Tuxintosh: a fault has an address in the place of a sender.
    if (fault_addr || dsig == 10 || dsig == 11) {
      frame.si.addr = fault_addr;
      frame.si.uid = 0;
      frame.si.status = 0;
    }
  }
  frame.uc.uc_onstack = (th && th->on_altstack) ? 1 : 0;
  frame.uc.uc_sigmask = saved_dmask;
  if (th) {
    frame.uc.uc_stack.ss_sp = th->altstack_sp;
    frame.uc.uc_stack.ss_size = th->altstack_size;
    frame.uc.uc_stack.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
  } else {
    frame.uc.uc_stack.ss_flags = kDarwinSsDisable;
  }
  frame.uc.uc_mcsize = sizeof(DarwinMContext64);
  frame.uc.uc_mcontext = frame_sp + offsetof(DarwinSigFrame, mc);

#ifdef __x86_64__
  frame.mc.es.trapno = static_cast<uint16_t>(uc->uc_mcontext.gregs[REG_TRAPNO]);
  frame.mc.es.err = static_cast<uint32_t>(uc->uc_mcontext.gregs[REG_ERR]);
  frame.mc.es.faultvaddr = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_CR2]);
  thread_state_from_host(&frame.mc.ss, uc);
  if (uc->uc_mcontext.fpregs) memcpy(frame.mc.fs.fxsave, uc->uc_mcontext.fpregs, sizeof frame.mc.fs.fxsave);
  {
    uint64_t* bv = nullptr;
    if (const uint8_t* ymmh = host_ymmh(uc, &bv)) {
      if (*bv & 4) memcpy(frame.ymmh, ymmh, sizeof frame.ymmh);  // else all zero: the initial form
      frame.ymmh_mark = kYmmhMark ^ (frame_sp + offsetof(DarwinSigFrame, ymmh));
    }
  }
#else
  for (int i = 0; i < 29; ++i) frame.mc.ss.x[i] = m.regs[i];
  frame.mc.ss.fp = m.regs[29];
  frame.mc.ss.lr = m.regs[30];
  frame.mc.ss.sp = m.sp;
  frame.mc.ss.pc = m.pc;
  frame.mc.ss.cpsr = static_cast<uint32_t>(m.pstate & 0xffffffffull);

  if (th && uc == &th->fast_uc) {
    memcpy(frame.mc.ns.v, th->fast_q, sizeof frame.mc.ns.v);
    uint64_t fpsr = 0, fpcr = 0;
    asm volatile("mrs %0, fpsr" : "=r"(fpsr));
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    frame.mc.ns.fpsr = static_cast<uint32_t>(fpsr);
    frame.mc.ns.fpcr = static_cast<uint32_t>(fpcr);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(frame.mc.ns.v, fp->vregs, sizeof frame.mc.ns.v);
    frame.mc.ns.fpsr = fp->fpsr;
    frame.mc.ns.fpcr = fp->fpcr;
  }
#endif

  memcpy(reinterpret_cast<void*>(frame_sp), &frame, sizeof frame);

  uint32_t new_dmask = saved_dmask | act.mask;
  if (!(act.flags & kDarwinSaNodefer)) new_dmask |= 1u << (dsig - 1);
  new_dmask &= ~kUncatchableDarwinMask;
  if (th) {
    th->guest_sigmask = new_dmask;
    if (use_alt) th->on_altstack = 1;
  }
  if (from_host_signal) {
    apply_darwin_mask_to_sigset(new_dmask, &uc->uc_sigmask);
  } else {
    sync_host_sigmask(new_dmask);
  }

#ifdef __x86_64__
  // Tuxintosh: _sigtramp(handler, style, signal, siginfo, ucontext, token), as XNU's sendsig
  // enters it on x86_64: arguments in rdi, rsi, rdx, rcx, r8, r9.
  {
    auto* g = uc->uc_mcontext.gregs;
    const uint64_t ret = 0;
    memcpy(reinterpret_cast<void*>(frame_sp - 8), &ret, 8);
    g[REG_RDI] = static_cast<greg_t>(act.handler);
    g[REG_RSI] = (act.flags & kDarwinSaSiginfo) ? kUcFlavor : kUcTrad;
    g[REG_RDX] = dsig;
    g[REG_RCX] = static_cast<greg_t>(frame_sp + offsetof(DarwinSigFrame, si));
    g[REG_R8] = static_cast<greg_t>(frame_sp + offsetof(DarwinSigFrame, uc));
    g[REG_R9] = 0;
    g[REG_RSP] = static_cast<greg_t>(frame_sp - 8);
    g[REG_RIP] = static_cast<greg_t>(act.tramp);
    g[REG_EFL] &= ~static_cast<greg_t>(kFlagDF | kFlagTF | kFlagAC);
  }
  return true;
#else
  const uint64_t orig_pc = m.pc;
  m.regs[0] = act.handler;
  m.regs[1] = (act.flags & kDarwinSaSiginfo) ? kUcFlavor : kUcTrad;
  m.regs[2] = static_cast<uint64_t>(dsig);
  m.regs[3] = frame_sp + offsetof(DarwinSigFrame, si);
  m.regs[4] = frame_sp + offsetof(DarwinSigFrame, uc);
  m.regs[5] = 0;
  m.regs[30] = orig_pc;
  m.sp = frame_sp;
  m.pc = act.tramp;
  m.pstate &= ~0xf0000000ull;
  return true;
#endif
}

// Tuxintosh: a deferred pthread_kill belongs to one thread even if that
// thread exits. A pending process signal may pass to another eligible thread.
inline uint32_t thread_pending(ThreadHost* th, int order = __ATOMIC_ACQUIRE) {
  return __atomic_load_n(&th->pending_sigs, order) | __atomic_load_n(&th->directed_sigs, order);
}

__attribute__((noinline)) void deliver_pending_guest_signal(ThreadHost* th, ucontext_t* uc) {
  if (g_need_reap_children.exchange(false, std::memory_order_acq_rel) ||
      (g_sigchld_autoreap.load(std::memory_order_acquire) &&
       !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
    proc::reap_auto_reaped_children();
  }
  if (!th || exiting(th)) return;  // Tuxintosh: leave shared pending signals to a live thread.
  const bool from_sigsuspend = th->has_sigsuspend_restore != 0;
  const uint32_t check_mask = from_sigsuspend ? th->sigsuspend_temp_mask : th->guest_sigmask;
  const uint32_t restore_mask = from_sigsuspend ? th->sigsuspend_restore_mask : th->guest_sigmask;
  const bool can_restart = th->can_restart != 0;
  th->can_restart = 0;

  uint32_t th_pend = thread_pending(th);
  uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
  uint32_t avail = (th_pend | gl_pend) & ~check_mask;
  if (!avail) {
    if (from_sigsuspend) th->has_sigsuspend_restore = 0;
    return;
  }

  for (int dsig = 1; dsig <= 31; ++dsig) {
    uint32_t bit = 1u << (dsig - 1);
    if (!(avail & bit)) continue;
    const bool directed = (th_pend & bit) &&
                          (__atomic_fetch_and(&th->directed_sigs, ~bit, __ATOMIC_ACQ_REL) & bit);
    bool claimed = directed;
    if (!claimed && (th_pend & bit)) {
      if (__atomic_fetch_and(&th->pending_sigs, ~bit, __ATOMIC_ACQ_REL) & bit) claimed = true;
    }
    if (!claimed && (gl_pend & bit)) {
      if (g_pending_guest_sigs.fetch_and(~bit, std::memory_order_acq_rel) & bit) claimed = true;
    }
    if (!claimed) continue;

    GuestSigAction act{};
    {
      SigActHold h;
      act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) signal(lsig, SIG_DFL);
      }
    }
    siginfo_t si_copy{};
    int32_t sender_pid;
    if (directed) {
      // Tuxintosh: pthread_kill originates in this guest process, independent
      // of any process-wide signal with the same number.
      si_copy.si_code = SI_TKILL;
      si_copy.si_uid = getuid();
      sender_pid = proc::self_pid();
    } else {
      si_copy = g_pending_siginfo[dsig];
      sender_pid = g_pending_sender_pid[dsig];
    }
    if (act.handler > 1 && act.tramp) {
      th->has_sigsuspend_restore = 0;
      if (can_restart && (act.flags & kDarwinSaRestart)) {
#ifdef __x86_64__
        // Tuxintosh: back to the `syscall`, with the call's number in rax again (arch/x86_64/trap.cpp).
        arch::pc(uc) = th->restart_pc;
        arch::result(uc) = th->restart_x16;
        arch::flags(uc) = th->restart_pstate;
#else
        uc->uc_mcontext.pc = th->restart_pc;
        uc->uc_mcontext.regs[0] = th->restart_x0;
        uc->uc_mcontext.regs[16] = th->restart_x16;
        uc->uc_mcontext.pstate = th->restart_pstate;
#endif
      }
      if (deliver_guest_signal_frame(th, uc, dsig, act, &si_copy, sender_pid, restore_mask, false)) return;
    }
  }
  if (from_sigsuspend) th->has_sigsuspend_restore = 0;
}

// The system call a thread is in: entered, and left (where it stops if suspended meanwhile).
// call_state is 1 in a call, 2 once a suspender has taken the call's registers as the
// thread's (the thread is then stopped without a signal, which would interrupt the call).
// Only leave a host thread at a guest boundary, outside the kernel's locks.
// A blocked syscall may first need to release waiters or other resources.
[[noreturn]] void leave_old_image(ThreadHost* th) {
  const uint32_t port = __atomic_exchange_n(&th->thread_port, 0, __ATOMIC_ACQ_REL);
  if (port && th->thread_port_key &&
      ipc::kobject_key(port, mig::Kobj::kThread) == th->thread_port_key) {
    ipc::kobject_destroy(port);
    ipc::port_deallocate(port);
  }
  thread_retire();
  if (gettid() == getpid()) for (;;) pause();
  pthread_exit(nullptr);
}

inline void call_enter(ThreadHost* th, ucontext_t* uc) {
  if (__builtin_expect(__atomic_load_n(&th->retiring_image, __ATOMIC_ACQUIRE), 0)) leave_old_image(th);
  th->in_call = uc;
  __atomic_store_n(&th->call_state, 1, __ATOMIC_SEQ_CST);
}

inline void call_leave(ThreadHost* th, ucontext_t* uc) {
  if (__builtin_expect(__atomic_load_n(&th->retiring_image, __ATOMIC_ACQUIRE), 0)) leave_old_image(th);
  int32_t was = __atomic_exchange_n(&th->call_state, 0, __ATOMIC_SEQ_CST);
  if (__builtin_expect(was == 2 || load(&th->suspend_count) > 0, 0)) {
    park(th, uc);
    check_exec_retirement();
  }
  th->in_call = nullptr;
  // Fast path after the SEQ_CST exchange above: skip atomic RMWs and signal delivery when
  // no pending signal, autoreap state, or syscall restart/sigsuspend restore is active.
  const uint32_t work =
      thread_pending(th, __ATOMIC_RELAXED) |
      g_pending_guest_sigs.load(std::memory_order_relaxed) |
      static_cast<uint32_t>(g_need_reap_children.load(std::memory_order_relaxed)) |
      static_cast<uint32_t>(g_sigchld_autoreap.load(std::memory_order_relaxed)) |
      th->can_restart | th->has_sigsuspend_restore;
  if (__builtin_expect(work != 0, 0)) deliver_pending_guest_signal(th, uc);
}

}  // namespace

void stop_if_suspended(ThreadHost* th, ucontext_t* uc) {
  if (load(&th->suspend_count) > 0) park(th, uc);
}

// Tuxintosh: XNU's __disable_threadsignal marks the current thread ineligible
// for signals and cancellation. There is no kernel cancellation engine here.
// The exit flag lasts until fork/exec or a fresh thread_prepare, even if a
// cleanup routine subsequently changes the ordinary POSIX signal mask.
void disable_thread_signal(ThreadHost* th) {
  if (!th || __atomic_exchange_n(&th->exiting, 1, __ATOMIC_ACQ_REL)) return;
  sync_host_sigmask(host_mask(th, th->guest_sigmask));
  // A process signal could have arrived between entry and the mask change.
  // Let an eligible guest thread claim it at its next syscall return.
  __atomic_store_n(&th->directed_sigs, 0, __ATOMIC_RELEASE);
  const uint32_t pending = __atomic_exchange_n(&th->pending_sigs, 0, __ATOMIC_ACQ_REL);
  if (pending) {
    g_pending_guest_sigs.fetch_or(pending, std::memory_order_release);
    signal_pending_changed();
  }
}

int guest_thread_kill(uint32_t port, int dsig) {
  // Tuxintosh: pin the block during the lookup. A concurrent thread_retire
  // removes the live slot before taking this lock to recycle or unmap it.
  RetiredHold h;
  ThreadHost* th = live_find(port);
  if (!th || exiting(th)) return d::ESRCH_;
  if (dsig < 0 || dsig > 31) return d::EINVAL_;
  if (!dsig) return 0;
  // Tuxintosh: only send guest signals with a reversible mapping, never
  // synchronous traps, uncatchable signals, or internal signals.
  if (!is_deliverable_darwin_sig(dsig)) return d::ENOTSUP_;
  const int sig = proc::darwin_signal_to_linux(dsig);
  if (sig <= 0 || deliverable_linux_to_darwin(sig) != dsig) return d::ENOTSUP_;
  return syscall(SYS_tgkill, getpid(), th->host_tid, sig) == 0 ? 0 : d::err(errno);
}

// Tuxintosh: see signals.h.
int live_thread_ports(uint32_t* out, int cap) {
  int n = 0;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th) continue;
    const uint32_t port = __atomic_load_n(&th->thread_port, __ATOMIC_ACQUIRE);
    if (port && n < cap) out[n++] = port;
  }
  return n;
}


int thread_suspend_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) {
    logf("ikernel: thread_suspend: no thread of port %#x", port);
    return 4;  // KERN_INVALID_ARGUMENT
  }
  if (__atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST) > 0) return 0;
  // Tuxintosh: for self-suspension, finish the Mach reply and release IPC locks first.
  // call_leave parks before guest code resumes, unless a peer already removed this hold.
  if (th == g_tls_th) return 0;
  for (int tries = 0; tries < 500; ++tries) {
    if (load(&th->stopped)) return 0;
    int32_t in = 1;
    if (__atomic_compare_exchange_n(&th->call_state, &in, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
        in == 2)
      return 0;
    if (syscall(SYS_tgkill, getpid(), th->host_tid, kSuspendSignal) != 0 && errno == ESRCH) return 0;
    struct timespec ts = {0, 2 * 1000 * 1000};
    futex(&th->stopped, FUTEX_WAIT_PRIVATE, 0, &ts);
  }
  logf("ikernel: thread_suspend: thread %d did not stop in a second", th->host_tid);
  __atomic_fetch_sub(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
  return 5;  // KERN_FAILURE
}

int thread_resume_port(uint32_t port) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
  for (int32_t c = load(&th->suspend_count);;) {
    if (c <= 0) return 5;  // KERN_FAILURE: not suspended
    if (__atomic_compare_exchange_n(&th->suspend_count, &c, c - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      if (c == 1) futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
      return 0;
    }
  }
}

int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count) {
  ThreadHost* th = live_find(port);
  if (!th) return 4;
#ifdef __x86_64__
  // Tuxintosh: x86_THREAD_STATE64 (flavor 4, 42 words) or x86_THREAD_STATE (7, unified: 44).
  constexpr uint32_t kWords = 42, kFlavor64 = 4, kFlavorUnified = 7;
#else
  constexpr uint32_t kWords = 68;  // ARM_THREAD_STATE64_COUNT
  constexpr uint32_t kFlavor64 = 6, kFlavorUnified = 1;
#endif
  uint32_t head = flavor == kFlavorUnified ? 2 : 0;
  if ((flavor != kFlavor64 && flavor != kFlavorUnified) || *count < head + kWords) {
    logf("ikernel: thread_get_state: flavor %u count %u", flavor, *count);
    return 4;
  }
  bool briefly = false;  // Tuxintosh: suspended only for this call
  ucontext_t* uc = nullptr;
  if (th == g_tls_th) {
    uc = th->in_call;
  } else {
    if (load(&th->suspend_count) <= 0) {
#ifdef __x86_64__
      // Tuxintosh: XNU gives the state of a thread that runs. A sampler of the iOS simulator
      // asks for it in a loop until it gets one. The thread stands still for the read.
      if (thread_suspend_port(port) != 0) return 5;
      briefly = true;
#else
      logf("ikernel: thread_get_state of thread %d, which is not suspended", th->host_tid);
      return 5;
#endif
    }
    uc = load(&th->stopped) ? th->stopped_uc : __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
  }
  if (!uc) {
    if (briefly) thread_resume_port(port);
    return 5;
  }
#ifdef __x86_64__
  DarwinThreadState64 st;
  thread_state_from_host(&st, uc);
  if (head) {
    out[0] = kFlavor64;
    out[1] = kWords;
  }
  memcpy(out + head, &st, sizeof st);
#else
  auto& m = uc->uc_mcontext;
  // arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr, flags (NO_PTRAUTH: plain pointers)
  uint64_t st[34];
  for (int i = 0; i < 29; ++i) st[i] = m.regs[i];
  st[29] = m.regs[29];
  st[30] = m.regs[30];
  st[31] = m.sp;
  st[32] = m.pc;
  uint32_t tail[2] = {static_cast<uint32_t>(m.pstate), 1};
  memcpy(&st[33], tail, 8);
  if (head) {
    out[0] = 6;  // ARM_THREAD_STATE64
    out[1] = kWords;
  }
  memcpy(out + head, st, sizeof st);
#endif
  *count = head + kWords;
  if (briefly) thread_resume_port(port);
  return 0;
}

namespace {

enum class ProcStat { kOk, kGone, kError };

ProcStat read_proc_thread_stat(int32_t host_tid, uint64_t* user_us, uint64_t* sys_us, char* state) {
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/stat", host_tid);
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return (errno == ENOENT || errno == ESRCH) ? ProcStat::kGone : ProcStat::kError;
  char buf[1024];
  size_t total = 0;
  int rerr = 0;
  while (total < sizeof buf - 1) {
    ssize_t n = read(fd, buf + total, sizeof buf - 1 - total);
    if (n > 0) {
      total += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) break;
    if (errno == EINTR) continue;
    rerr = errno;
    break;
  }
  close(fd);
  if (rerr != 0) return (rerr == ENOENT || rerr == ESRCH) ? ProcStat::kGone : ProcStat::kError;
  if (total == 0) return ProcStat::kError;
  buf[total] = 0;
  // comm in (...) may contain spaces or ')': locate the last ')' before field 3 (state).
  const char* rp = strrchr(buf, ')');
  if (!rp) return ProcStat::kError;
  char st = 0;
  unsigned long long ut = 0, kt = 0;
  if (sscanf(rp + 1, " %c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu", &st, &ut, &kt) != 3)
    return ProcStat::kError;
  long hz = sysconf(_SC_CLK_TCK);
  if (hz <= 0) hz = 100;
  const uint64_t h = static_cast<uint64_t>(hz);
  auto ticks_to_us = [h](unsigned long long ticks) -> uint64_t {
    return (ticks / h) * 1000000ull + ((ticks % h) * 1000000ull) / h;
  };
  *user_us = ticks_to_us(ut);
  *sys_us = ticks_to_us(kt);
  *state = st;
  return ProcStat::kOk;
}

void read_proc_thread_comm(int32_t host_tid, char out[64]) {
  memset(out, 0, 64);
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/comm", host_tid);
  int fd;
  do {
    fd = open(path, O_RDONLY | O_CLOEXEC);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return;
  ssize_t n;
  do {
    n = read(fd, out, 63);
  } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) {
    out[0] = 0;
    return;
  }
  out[n] = 0;
  while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
}

}  // namespace

int thread_info_port(uint32_t port, int32_t flavor, uint32_t* out, uint32_t* count) {
  if (!out || !count) return 4;
  ThreadHost* th = (port && g_tls_th &&
                    __atomic_load_n(&g_tls_th->thread_port, __ATOMIC_ACQUIRE) == port)
                       ? g_tls_th
                       : live_find(port);
  if (!th) return 4;  // KERN_INVALID_ARGUMENT

  const bool self = (th == g_tls_th);
  const int32_t host_tid = th->host_tid;
  const uint64_t tsd = __atomic_load_n(&th->tsd, __ATOMIC_RELAXED);
  const int32_t susp = load(&th->suspend_count);

  if (flavor == 4) {  // THREAD_IDENTIFIER_INFO (6 words)
    constexpr uint32_t kWords = 6;
    if (*count < kWords) return 4;
    if (!self && thread_gone(host_tid)) return 4;
    // Tuxintosh: the thread id of the guest, as thread_selfid gives it, and the queue
    // pointer of libdispatch, which is the thread data slot 20.
    const uint64_t id = th->guest_tid ? th->guest_tid : static_cast<uint64_t>(host_tid);
    uint64_t v[3] = {id, tsd, tsd ? tsd + 20 * 8 : 0};
    memcpy(out, v, sizeof v);
    // XNU's THREAD_IDENTIFIER_INFO does not overwrite *thread_info_outCnt on return.
    return 0;
  }

  // Tuxintosh: the obsolete scheduling queries remain in use on Intel.
  // mach/thread_info.h and mach/policy.h, as in iDroid 0318f3a. Report the
  // same timeshare priorities as THREAD_EXTENDED_INFO below.
  if (flavor == 10 || flavor == 11 || flavor == 12) {
    const uint32_t words = flavor == 12 ? 4u : 5u;
    if (*count < words || (!self && thread_gone(host_tid))) return 4;
    if (flavor != 10) return 28;  // KERN_INVALID_POLICY: neither round-robin nor FIFO
    const int32_t info[5] = {63, 31, 31, 0, -1};  // max, base, current, depressed, saved
    memcpy(out, info, sizeof info);
    *count = words;
    return 0;
  }

  if (flavor != 3 && flavor != 5) {
    ILOG(kMissing, "thread_info: flavor %d count %u", flavor, *count);
    return 4;
  }

  const uint32_t need = flavor == 3 ? 10u : 28u;
  if (*count < need) return 4;

  uint64_t user_us = 0, sys_us = 0;
  char st = 'R';
  if (self) {
    struct rusage ru{};
    if (getrusage(RUSAGE_THREAD, &ru) == 0) {
      auto tv_to_us = [](const struct timeval& tv) -> uint64_t {
        if (tv.tv_sec < 0) return 0;
        uint64_t u = tv.tv_usec > 0 ? static_cast<uint64_t>(tv.tv_usec) : 0;
        return static_cast<uint64_t>(tv.tv_sec) * 1000000ull + u;
      };
      user_us = tv_to_us(ru.ru_utime);
      sys_us = tv_to_us(ru.ru_stime);
    } else {
      struct timespec ts{};
      if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0 && ts.tv_sec >= 0) {
        uint64_t ns = ts.tv_nsec > 0 ? static_cast<uint64_t>(ts.tv_nsec) : 0;
        user_us = static_cast<uint64_t>(ts.tv_sec) * 1000000ull + ns / 1000ull;
      }
    }
  } else {
    ProcStat ps = read_proc_thread_stat(host_tid, &user_us, &sys_us, &st);
    if (ps == ProcStat::kGone) return 4;  // KERN_INVALID_ARGUMENT
    if (ps != ProcStat::kOk) return thread_gone(host_tid) ? 4 : 5;  // KERN_INVALID_ARGUMENT / KERN_FAILURE
  }

  int32_t run_state = 1;  // TH_STATE_RUNNING
  if (susp > 0 || st == 'T' || st == 't') run_state = 2;       // TH_STATE_STOPPED
  else if (!self && (st == 'S' || st == 'D')) run_state = 3;   // TH_STATE_WAITING

  if (flavor == 3) {  // THREAD_BASIC_INFO (10 words)
    auto split_tv = [](uint64_t us, int32_t* sec, int32_t* usec) {
      uint64_t s = us / 1000000ull;
      *sec = s > static_cast<uint64_t>(INT32_MAX) ? INT32_MAX : static_cast<int32_t>(s);
      *usec = static_cast<int32_t>(us % 1000000ull);
    };
    int32_t info[10] = {};
    split_tv(user_us, &info[0], &info[1]);
    split_tv(sys_us, &info[2], &info[3]);
    info[4] = 0;          // cpu_usage (placeholder)
    info[5] = 1;          // POLICY_TIMESHARE
    info[6] = run_state;  // run_state
    info[7] = 0;          // flags
    info[8] = susp;       // suspend_count
    info[9] = 0;          // sleep_time (placeholder)
    memcpy(out, info, sizeof info);
    *count = 10;
    return 0;
  }

  // THREAD_EXTENDED_INFO (28 words, 112 bytes): measured CPU times plus placeholder
  // cpu_usage/sleep_time (0) and default Mach timeshare priorities (31/31/63).
  uint8_t ext[112] = {};
  uint64_t times_ns[2] = {user_us * 1000ull, sys_us * 1000ull};
  int32_t meta[8] = {0, 1 /*POLICY_TIMESHARE*/, run_state, 0, 0, 31, 31, 63};
  memcpy(ext, times_ns, 16);
  memcpy(ext + 16, meta, 32);
  read_proc_thread_comm(host_tid, reinterpret_cast<char*>(ext + 48));
  memcpy(out, ext, sizeof ext);
  *count = 28;
  return 0;
}

void thread_retire() {
  ThreadHost* th = g_tls_th ? g_tls_th : current_thread();
  if (!th) return;
  g_tls_th = nullptr;
  dump_signal_mask(SIG_BLOCK);
  live_remove(th);
  RetiredHold h;
  if (g_nretired == kMaxRetired) {
    // Full: give back the ones whose threads are gone.
    for (int i = 0; i < g_nretired;) {
      if (thread_gone(g_retired[i].tid)) {
        munmap(reinterpret_cast<void*>(g_retired[i].base), ThreadHost::kStackSize);
        g_retired[i] = g_retired[--g_nretired];
      } else {
        ++i;
      }
    }
  }
  if (g_nretired < kMaxRetired) g_retired[g_nretired++] = {reinterpret_cast<uint64_t>(th), static_cast<int32_t>(gettid())};
}

void check_exec_retirement() {
  if (retiring_on_exec()) leave_old_image(g_tls_th);
}

bool retiring_on_exec() {
  return g_tls_th && __atomic_load_n(&g_tls_th->retiring_image, __ATOMIC_ACQUIRE);
}

// A Mach receive can be sleeping on an old stack at exec. Stop it *before*
// replacing mappings, even when the new image later reuses the same addresses.
// Only guest threads are in g_live. Internal timer and service threads survive.
void retire_exec_peers() {
  for (unsigned pass = 0; pass < 500; ++pass) {
    unsigned peers = 0;
    {
      RetiredHold h;
      for (auto& slot : g_live) {
        ThreadHost* th = slot.load(std::memory_order_acquire);
        if (!th || th == g_tls_th || th->host_tid == gettid()) continue;
        __atomic_store_n(&th->retiring_image, 1, __ATOMIC_RELEASE);
        ++peers;
        syscall(SYS_tgkill, getpid(), th->host_tid, kExecSignal);
      }
    }
    if (!peers) return;
    // Retry if the first interrupt landed just before a blocking wait.
    struct timespec nap{0, 1000000};
    nanosleep(&nap, nullptr);
  }
  // Exec is committed and some peers may already have exited. Never
  // replace memory underneath a kernel call still using the previous image.
  logf("ikernel: exec: guest thread failed to retire (%s)", g_exe_path);
  proc::on_exit(127 << 8);
  _exit(127);
}

void threads_retired_reset() {
  // Only the forking thread survives. Keep its alternate stack and the
  // reusable retired pool. A peer still in g_live has its own private
  // thread_prepare mapping, which would otherwise become unreachable here.
#ifdef __x86_64__
  constexpr uintptr_t size = ThreadHost::kStackSize;
  const uintptr_t frame = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  const int saved = errno;
  // Skip reclamation if fork interrupted a retirement, or if we cannot
  // confirm the caller's block from both host TLS and the active stack.
  const bool reclaim = g_tls_th && g_tls_th == tuxintosh_fast_th &&
                       frame - reinterpret_cast<uintptr_t>(g_tls_th) < size &&
                       !g_retired_lock.load(std::memory_order_acquire);
#endif
  g_retired_lock.store(0);  // The thread holding it may have vanished.
  for (auto& slot : g_live) {
    ThreadHost* peer = slot.load();
    if (!peer || peer == g_tls_th) continue;
    slot.store(nullptr);
#ifdef __x86_64__
    const uintptr_t base = reinterpret_cast<uintptr_t>(peer);
    if (!reclaim || (base & (size - 1)) || vm::in_guest(base) || vm::in_guest(base + size - 1)) continue;
    // The registry and pool can land on different copy-on-write pages.
    // Never invalidate a block that take_retired could still hand out.
    bool pooled = false;
    for (int i = 0; i < g_nretired; ++i)
      if (g_retired[i].base == base) pooled = true;
    if (!pooled) munmap(peer, size);
#endif
  }
#ifdef __x86_64__
  errno = saved;
#endif
}

#ifdef __x86_64__
// Whether the fast system call entry can save the guest's YMM upper halves with XSAVE: the
// host CPU and kernel enable OSXSAVE and AVX (XCR0 bits 1 and 2), on which the guest's AVX
// capability is based too (arch/x86_64/commpage.cpp).
static bool host_xsave_avx() {
  uint32_t a = 0, b = 0, c = 0, d = 0;
  if (!__get_cpuid(1, &a, &b, &c, &d)) return false;
  if ((c & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
  uint32_t xlo = 0, xhi = 0;
  asm volatile("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
  return (xlo & 6) == 6;
}
#endif

ThreadHost* thread_prepare() {
  // Aligned to its size so the handler finds the block from sp.
  constexpr uint64_t kSize = ThreadHost::kStackSize;
  uint64_t base = take_retired();
  if (!base) {
    auto* raw = static_cast<uint8_t*>(mmap(nullptr, 2 * kSize, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (raw == MAP_FAILED) fatal("alt stack");
    base = (reinterpret_cast<uint64_t>(raw) + kSize - 1) & ~(kSize - 1);
    if (base > reinterpret_cast<uint64_t>(raw)) munmap(raw, base - reinterpret_cast<uint64_t>(raw));
    uint64_t end = reinterpret_cast<uint64_t>(raw) + 2 * kSize;
    if (end > base + kSize) munmap(reinterpret_cast<void*>(base + kSize), end - base - kSize);
  }
  auto* th = reinterpret_cast<ThreadHost*>(base);
#ifdef __x86_64__
  memset(th, 0, offsetof(ThreadHost, fast_uc));
  th->fast_xsave = host_xsave_avx() ? 1 : 0;
  th->trim_exec_stack = 0;
  th->magic = ThreadHost::kMagic;  // Tuxintosh: no host register to keep (arch/x86_64/entry.S)
#else
  memset(th, 0, offsetof(ThreadHost, fast_q));
  th->fast_uc.uc_mcontext.fault_address = 0;
  th->magic = ThreadHost::kMagic;
  uint64_t x18;
  asm volatile("mov %0, x18" : "=r"(x18));
  th->host_x18 = x18;
  uint64_t tpidr;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
  th->host_tpidr = tpidr;
#endif
  th->retiring_image = 0;
  th->host_tid = static_cast<int32_t>(gettid());
  th->suspend_count = 0;
  th->stopped = 0;
  th->stopped_uc = nullptr;
  th->call_state = 0;
  th->exiting = 0;  // Tuxintosh: alternate stacks and their thread blocks are reused.
  th->pending_sigs = 0;
  th->directed_sigs = 0;
  th->sigsuspend_restore_mask = 0;
  th->sigsuspend_temp_mask = 0;
  th->has_sigsuspend_restore = 0;
  th->on_altstack = 0;
  th->altstack_sp = 0;
  th->altstack_size = 0;
  th->altstack_flags = kDarwinSsDisable;
  th->can_restart = 0;
  th->thread_port_key = 0;
  g_tls_th = th;
#ifdef __x86_64__
  // Tuxintosh: for the fast system call entry. Its register frame keeps the SSE state where
  // the signal frames look for it (fpregs), in the block's fast_q.
  tuxintosh_fast_th = th;
  memset(&th->fast_uc, 0, sizeof th->fast_uc);
  th->fast_uc.uc_mcontext.fpregs = reinterpret_cast<fpregset_t>(th->fast_q);
#endif
  live_add(th);
  stack_t ss{};
  ss.ss_sp = reinterpret_cast<void*>(base + ThreadHost::kAltStackOffset);
  ss.ss_size = kSize - ThreadHost::kAltStackOffset;
  if (sigaltstack(&ss, nullptr) != 0) fatal("sigaltstack");
  dump_signal_mask(SIG_UNBLOCK);
  if (th->host_tid == getpid()) {
    th->guest_sigmask = read_host_sigmask_darwin();
  } else {
    // Non-leader threads inherit the creator's mask in host_thread_main (threads.cpp).
    th->guest_sigmask = 0;
  }
#ifndef __x86_64__  // Tuxintosh: no pointer authentication
  // Apple's code signs pointers; with the address keys off every PAC* leaves the
  // pointer as it is and every AUT* passes, as the preprocessed cache expects.
  // A processor without PAuth has no keys (its PAC instructions trap: isa_compat.cpp); one
  // with them cannot run the cache with its keys on, which needs the key-control prctl
  // (Linux 5.13, or a backport such as Android 5.10 GKI) to turn off.
  if (prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 && (getauxval(AT_HWCAP) & HWCAP_PACA))
    fatal("the processor has pointer authentication, and its keys cannot be turned off "
          "(PR_PAC_SET_ENABLED_KEYS needs Linux 5.13 or later, or a kernel with the backport)");
#endif
  return th;
}

ThreadHost* current_thread() {
  uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
  auto* th = reinterpret_cast<ThreadHost*>(sp & ~(ThreadHost::kStackSize - 1));
  return th->magic == ThreadHost::kMagic ? th : nullptr;
}

void log_guest_frames(uint64_t fp) {
  // Frame-pointer walk through guest frames.
  for (int i = 0; i < 32 && vm::in_guest(fp) && (fp & 7) == 0; ++i) {
    uint64_t f[2];
    if (!trap::copy_in(f, fp, sizeof f)) break;
    uint64_t next = f[0], ret = f[1];
#ifdef __x86_64__
    logf("  frame %2d %#llx", i, (unsigned long long)ret);  // Tuxintosh: no signature bits to drop
#else
    logf("  frame %2d %#llx", i, (unsigned long long)(ret & 0x0000007FFFFFFFFFull));
#endif
    if (next <= fp) break;
    fp = next;
  }
}

namespace {

// Read a diagnostic frame or image without taking another fault in the signal handler.
bool read_for_log(uint64_t addr, void* out, size_t n) {
  iovec local = {out, n}, remote = {reinterpret_cast<void*>(addr), n};
  return process_vm_readv(static_cast<pid_t>(syscall(SYS_getpid)), &local, 1, &remote, 1, 0) ==
         static_cast<ssize_t>(n);
}

// A C string of the guest's, for the log: up to cap - 1 bytes, as far as it can be read.
void read_guest_string(uint64_t addr, char* out, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    // To the end of the page, so that a string that ends before unmapped memory is read.
    size_t want = std::min<size_t>(cap - 1 - n, vm::kPage - (addr + n) % vm::kPage);
    if (!read_for_log(addr + n, out + n, want)) break;
    if (void* nul = memchr(out + n, 0, want)) {
      n = static_cast<char*>(nul) - out;
      break;
    }
    n += want;
  }
  out[n] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n') *c = ' ';
}

}  // namespace

// What the process's libraries left for the crash reporter: each image of the shared cache
// may have a __crash_info section (crashreporter_annotations_t: a version, then pointers to
// a message, a signature, a backtrace and a second message), where abort(), assertions,
// the Swift runtime, libdispatch and others put the reason before they stop the process.
// On a phone the reason is in the crash log; here it is logged with the fault.
void log_crash_messages() {
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];  // imagesOffset, imagesCount
  if (!base || !read_for_log(base + 0x1c0, images, sizeof images) || images[1] > 20000) return;
  for (uint32_t i = 0; i < images[1]; ++i) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    if (!read_for_log(base + images[0] + i * sizeof info, &info, sizeof info)) return;
    uint32_t mh[8];  // mach_header_64: magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds
    if (!read_for_log(info.address, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20)) continue;
    static uint8_t cmds[1u << 16];
    const uint32_t size = std::min<uint32_t>(mh[5], sizeof cmds);
    if (!read_for_log(info.address + sizeof mh, cmds, size)) continue;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= size; ++k) {
      uint32_t cmd, len;
      memcpy(&cmd, cmds + at, 4);
      memcpy(&len, cmds + at + 4, 4);
      if (len < 8 || len > size - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64, its sections after 72 bytes, 80 each
        uint32_t nsects;
        memcpy(&nsects, cmds + at + 64, 4);
        for (uint32_t n = 0; n < nsects && 72 + (n + 1) * 80ull <= len; ++n) {
          const uint8_t* sect = cmds + at + 72 + n * 80;
          if (strncmp(reinterpret_cast<const char*>(sect), "__crash_info", 16) != 0) continue;
          uint64_t addr, fields[5];
          memcpy(&addr, sect + 32, 8);
          if (!read_for_log(addr, fields, sizeof fields)) continue;
          static const char* const kNames[] = {nullptr, "message", "signature", "backtrace", "message 2"};
          for (int f = 1; f < 5; ++f) {
            if (!fields[f]) continue;
            char text[1024], path[256];
            read_guest_string(fields[f], text, sizeof text);
            read_guest_string(base + info.path_offset, path, sizeof path);
            const char* name = strrchr(path, '/');
            if (text[0]) logf("  %s's %s: %s", name ? name + 1 : path, kNames[f], text);
          }
        }
      }
      at += len;
    }
  }
}

namespace {

// --probe: debugging breakpoints in guest code. A probe logs the registers when its
// address is reached, up to its hit limit. The instruction is put back to run; a second
// breakpoint on the next instruction re-arms the probe (not after a branch: one hit).
struct Probe {
  uint64_t addr;
  uint32_t orig, next_orig;
  int hits_left;
  bool armed, rearm_armed;
  int reg;         // -1, or: also log the 8 bytes at x[reg] + off
  int64_t off;
  int64_t off2;    // INT64_MIN, or: and the 8 bytes at that value + off2
};
Probe g_probes[64];
int g_nprobes = 0;
bool poke(uint64_t addr, uint32_t insn) { return vm::write_code(addr, &insn, 4); }

#ifdef __x86_64__
// Tuxintosh: a probe on x86_64 is an int3 (one byte) over the instruction's first byte. At a
// hit the byte is put back and the instruction runs as a single step (the trap flag); the
// step's trap plants the int3 again. --probe's REG is a register's number in the order
// rax rbx rcx rdx rdi rsi rbp rsp r8..r15.
constexpr uint8_t kInt3 = 0xCC;
constexpr int kProbeReg[16] = {REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RDI, REG_RSI, REG_RBP, REG_RSP,
                               REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
bool plant(uint64_t addr) { return vm::write_code(addr, &kInt3, 1); }

bool probe_hit(ucontext_t* uc) {
  auto* g = uc->uc_mcontext.gregs;
  auto r = [&](int reg) { return static_cast<unsigned long long>(g[reg]); };
  const uint64_t pc = arch::pc(uc);
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    if (p.armed && pc == p.addr + 1) {  // after the int3
      logf("probe %#llx tid %d: rdi %#llx rsi %#llx rdx %#llx rcx %#llx r8 %#llx r9 %#llx rax %#llx rbx %#llx rsp %#llx",
           (unsigned long long)p.addr, static_cast<int>(gettid()), r(REG_RDI), r(REG_RSI), r(REG_RDX), r(REG_RCX),
           r(REG_R8), r(REG_R9), r(REG_RAX), r(REG_RBX), r(REG_RSP));
      if (p.reg >= 0 && p.reg < 16) {
        uint64_t a = static_cast<uint64_t>(g[kProbeReg[p.reg]]) + p.off, v = 0, v2 = 0;
        if (vm::range_in_guest(a, 8)) memcpy(&v, reinterpret_cast<void*>(a), 8);
        if (p.off2 != INT64_MIN && vm::range_in_guest(v + p.off2, 8))
          memcpy(&v2, reinterpret_cast<void*>(v + p.off2), 8);
        logf("  [r%d+%#llx] = %#llx%s%#llx", p.reg, (unsigned long long)p.off, (unsigned long long)v,
             p.off2 != INT64_MIN ? " -> " : " ", (unsigned long long)v2);
      }
      log_guest_frames(arch::fp(uc));  // the callers (the frame of the probed function is not set up yet)
      vm::write_code(p.addr, &p.orig, 1);
      p.armed = false;
      arch::pc(uc) = p.addr;
      if (--p.hits_left > 0) {
        p.rearm_armed = true;
        arch::flags(uc) |= kFlagTF;
      }
      return true;
    }
    if (p.rearm_armed) {  // the single step after a hit
      p.rearm_armed = false;
      arch::flags(uc) &= ~kFlagTF;
      p.armed = plant(p.addr);
      return true;
    }
  }
  return false;
}
#else
constexpr uint32_t kProbeBrk = 0xD420FA00, kRearmBrk = 0xD420FA20;  // brk #0x7d0 / #0x7d1

bool is_branch(uint32_t i) {
  return (i & 0x7C000000) == 0x14000000 ||  // b, bl
         (i & 0xFF000010) == 0x54000000 ||  // b.cond
         (i & 0x7E000000) == 0x34000000 ||  // cbz, cbnz
         (i & 0x7E000000) == 0x36000000 ||  // tbz, tbnz
         (i & 0xFE000000) == 0xD6000000;    // br, blr, ret (and the authenticated forms)
}

bool probe_hit(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    if (m.pc == p.addr && p.armed) {
      logf("probe %#llx tid %d: x0 %#llx x1 %#llx x2 %#llx x3 %#llx x8 %#llx x9 %#llx x19 %#llx x20 %#llx lr %#llx",
           (unsigned long long)p.addr, static_cast<int>(gettid()), (unsigned long long)m.regs[0],
           (unsigned long long)m.regs[1], (unsigned long long)m.regs[2], (unsigned long long)m.regs[3],
           (unsigned long long)m.regs[8], (unsigned long long)m.regs[9], (unsigned long long)m.regs[19],
           (unsigned long long)m.regs[20], (unsigned long long)m.regs[30]);
      if (p.reg >= 0) {
        uint64_t a = m.regs[p.reg] + p.off, v = 0, v2 = 0;
        if (vm::range_in_guest(a, 8)) memcpy(&v, reinterpret_cast<void*>(a), 8);
        if (p.off2 != INT64_MIN && vm::range_in_guest(v + p.off2, 8))
          memcpy(&v2, reinterpret_cast<void*>(v + p.off2), 8);
        logf("  [x%d+%#llx] = %#llx%s%#llx", p.reg, (unsigned long long)p.off, (unsigned long long)v,
             p.off2 != INT64_MIN ? " -> " : " ", (unsigned long long)v2);
      }
      poke(p.addr, p.orig);
      p.armed = false;
      if (--p.hits_left > 0 && !is_branch(p.orig)) {
        memcpy(&p.next_orig, reinterpret_cast<void*>(p.addr + 4), 4);
        p.rearm_armed = poke(p.addr + 4, kRearmBrk);
      }
      return true;
    }
    if (m.pc == p.addr + 4 && p.rearm_armed) {
      poke(p.addr + 4, p.next_orig);
      p.rearm_armed = false;
      p.armed = poke(p.addr, kProbeBrk);
      return true;
    }
  }
  return false;
}
#endif

void crash_report(int sig, siginfo_t* si, ucontext_t* uc, const char* why) {
#ifdef __x86_64__
  // Tuxintosh
  auto* g = uc->uc_mcontext.gregs;
  auto r = [&](int reg) { return static_cast<unsigned long long>(g[reg]); };
  if (sig == SIGTRAP || sig == SIGSEGV) kevent::dump_recent();
  logf("ikernel: guest %s (%s pid %d): signal %d code %d pc %#llx sp %#llx fault %#llx", why, g_exe_path,
       proc::self_pid(), sig, si->si_code, r(REG_RIP), r(REG_RSP),
       (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  logf("  rax %016llx rbx %016llx rcx %016llx rdx %016llx", r(REG_RAX), r(REG_RBX), r(REG_RCX), r(REG_RDX));
  logf("  rdi %016llx rsi %016llx rbp %016llx rsp %016llx", r(REG_RDI), r(REG_RSI), r(REG_RBP), r(REG_RSP));
  logf("  r8  %016llx r9  %016llx r10 %016llx r11 %016llx", r(REG_R8), r(REG_R9), r(REG_R10), r(REG_R11));
  logf("  r12 %016llx r13 %016llx r14 %016llx r15 %016llx", r(REG_R12), r(REG_R13), r(REG_R14), r(REG_R15));
  logf("  rflags %016llx gs base %016llx", r(REG_EFL), (unsigned long long)arch::thread_pointer());
  log_guest_frames(arch::fp(uc));
  log_crash_messages();
#else
  auto& m = uc->uc_mcontext;
  if (sig == SIGTRAP || sig == SIGSEGV) kevent::dump_recent();
  logf("ikernel: guest %s (%s pid %d): signal %d code %d pc %#llx lr %#llx sp %#llx fault %#llx", why,
       g_exe_path, proc::self_pid(), sig, si->si_code, (unsigned long long)m.pc, (unsigned long long)m.regs[30],
       (unsigned long long)m.sp, (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  for (int i = 0; i < 30; i += 4)
    logf("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i,
         (unsigned long long)m.regs[i], i + 1, (unsigned long long)m.regs[i + 1], i + 2,
         (unsigned long long)(i + 2 < 31 ? m.regs[i + 2] : 0), i + 3,
         (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
  log_guest_frames(m.regs[29]);
  log_crash_messages();
#endif
}

#ifndef __x86_64__  // Tuxintosh
// Apple implementation-defined system registers some cache code touches; emulated
// here because the host CPU has none of them.
bool emulate_sysreg(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  uint32_t insn;
  memcpy(&insn, reinterpret_cast<void*>(m.pc), 4);
  if ((insn & 0xFFD00000) != 0xD5100000) return false;  // MSR/MRS (op0=2/3)
  bool read = insn & (1u << 21);
  uint32_t reg = (insn >> 5) & 0xFFFF;
  uint32_t rt = insn & 31;
  uint64_t value = 0;
  switch (reg) {
    case 0xF78D:  // S3_6_C15_C1_5: SPRR/TPRO permission (JIT write protect): no-op
    case 0xDE85:  // S3_3_C13_C0_5: TPIDR2_EL0 (SME) when the host lacks it
      break;
    case 0xE7D6:  // S3_4_C15_C10_6: ACNTPCT_EL0
    case 0xE7D5:  // S3_4_C15_C10_5
      value = commpage::absolute_time() - *reinterpret_cast<const uint64_t*>(vm::kCommpage + 0x88);
      break;
    default:
      return false;
  }
  if (read && rt != 31) m.regs[rt] = value;
  m.pc += 4;
  return true;
}
#endif

// kDumpSignal. The thread the process's signal reaches sends it on to each of the others,
// one at a time so that their lines do not mix, and then answers for itself.
void dump_guest_threads(siginfo_t* si, ucontext_t* uc) {
  int saved = errno;
  int self = static_cast<int>(gettid());
  if (si->si_code == SI_USER) {
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char buf[4096];
    for (long n; fd >= 0 && (n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0;) {
      for (long at = 0; at < n;) {
        // linux_dirent64: ino, off, reclen (u16 at 16), type, name (at 19)
        uint16_t len;
        memcpy(&len, buf + at + 16, 2);
        int tid = atoi(buf + at + 19);
        at += len;
        if (tid <= 0 || tid == self) continue;
        if (syscall(SYS_tgkill, syscall(SYS_getpid), tid, kDumpSignal) == 0) {
          struct timespec ts = {0, 20 * 1000 * 1000};
          nanosleep(&ts, nullptr);
        }
      }
    }
    if (fd >= 0) close(fd);
  }
  ThreadHost* th = current_thread();
  ucontext_t* g = vm::in_guest(UC_PC(uc)) ? uc : th ? th->in_call : nullptr;
  if (!g) {
    logf("ikernel: thread %d (%s pid %d): not in guest code", self, g_exe_path, proc::self_pid());
  } else {
#ifdef __x86_64__
    // Tuxintosh
    logf("ikernel: thread %d (%s pid %d): %s pc %#llx rax %#llx rdi %#llx rsi %#llx rdx %#llx", self,
         g_exe_path, proc::self_pid(), g == uc ? "running" : "in a call", (unsigned long long)arch::pc(g),
         (unsigned long long)arch::result(g), (unsigned long long)arch::reg(g, REG_RDI),
         (unsigned long long)arch::reg(g, REG_RSI), (unsigned long long)arch::reg(g, REG_RDX));
    log_guest_frames(arch::fp(g));
#else
    auto& m = g->uc_mcontext;
    logf("ikernel: thread %d (%s pid %d): %s pc %#llx lr %#llx x16 %lld x0 %#llx x1 %#llx x2 %#llx", self,
         g_exe_path, proc::self_pid(), g == uc ? "running" : "in a call", (unsigned long long)m.pc,
         (unsigned long long)m.regs[30], (long long)m.regs[16], (unsigned long long)m.regs[0],
         (unsigned long long)m.regs[1], (unsigned long long)m.regs[2]);
    log_guest_frames(m.regs[29]);
#endif
  }
  errno = saved;
}

}  // namespace

extern "C" ThreadHost* idroid_thread_host_for_enter() {
  // Always prefer host TLS (set in thread_prepare): calling current_thread() from a
  // regular bionic pthread stack could probe its guard page while looking up the block by alignment.
  if (g_tls_th) return g_tls_th;
  return current_thread();
}

#ifdef __x86_64__
// entry.S resets rsp to the top of this private block on every fast call.
// Only the first one after entering a new image trims the abandoned exec
// frames. Never do this from a signal handler or inside exec itself.
static __attribute__((noinline)) void trim_old_exec_stack(ThreadHost* th) {
  th->trim_exec_stack = 0;
  constexpr uintptr_t size = ThreadHost::kStackSize;
  constexpr uintptr_t keep = 4 * vm::kPage;  // Active frames and hot trap scratch.
  constexpr uintptr_t begin = ThreadHost::kAltStackOffset;
  static_assert(begin % vm::kPage == 0 && size > begin + keep);
  const uintptr_t base = reinterpret_cast<uintptr_t>(th);
  uintptr_t sp;
  asm volatile("movq %%rsp, %0" : "=r"(sp) : : "memory");
  if (th != g_tls_th || th != tuxintosh_fast_th || (base & (size - 1)) ||
      sp - base >= size || sp - base < size - keep / 2 ||
      vm::in_guest(base) || vm::in_guest(base + size - 1)) return;
  const int saved = errno;
  madvise(reinterpret_cast<void*>(base + begin), size - begin - keep, MADV_DONTNEED);
  errno = saved;
}
#endif

extern "C" void idroid_fast_svc_dispatch(ThreadHost* th, ucontext_t* uc) {
#ifdef __x86_64__
  if (__builtin_expect(th->trim_exec_stack != 0, 0)) trim_old_exec_stack(th);
#endif
  call_enter(th, uc);
  trap::dispatch(uc);
  call_leave(th, uc);
}

extern "C" void idroid_signal_dispatch(int sig, siginfo_t* si, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
  uint64_t pc = UC_PC(uc);
#if defined(__x86_64__) && defined(__linux__)
  if (sig == SIGSEGV && si && si->si_code == SI_KERNEL) {
    const int saved = errno;
    const bool handled = tuxintosh::voice_cpu::dispatch(uc, read_for_log);
    errno = saved;
    if (handled) return;
  }
#endif
#ifdef __x86_64__
  // Tuxintosh: one async-signal-safe warning per process if the host stack
  // is under pressure. Do not print registers, addresses or guest data.
  if ((sig == SIGSEGV || sig == SIGBUS) && g_tls_th) {
    static constinit std::atomic_flag warned = ATOMIC_FLAG_INIT;
    const uintptr_t offset = reinterpret_cast<uintptr_t>(&uc) - reinterpret_cast<uintptr_t>(g_tls_th);
    if (offset < ThreadHost::kStackSize / 2 && !warned.test_and_set(std::memory_order_relaxed)) {
      static const char msg[] = "ikernel: high host signal stack usage during memory handling\n";
      int saved = errno;
      const auto ignored = write(2, msg, sizeof(msg) - 1);
      (void)ignored;
      errno = saved;
    }
  }
#endif
  if (sig == kExecSignal) {
    if (retiring_on_exec()) {
      if (vm::in_guest(pc)) leave_old_image(g_tls_th);
      kevent::interrupt_wait();
    }
    return;
  }
  if (sig == kDumpSignal) {
    dump_guest_threads(si, uc);
    return;
  }
  if (sig == kSuspendSignal) {
    // thread_suspend_port: in guest code the thread stands here; in a call the suspender
    // takes the call's registers (call_state); elsewhere (on the way in or out of a call)
    // the suspender sends again.
    ThreadHost* th = current_thread();
    if (th && vm::in_guest(pc)) {
      stop_if_suspended(th, uc);
      check_exec_retirement();
    }
    return;
  }
  if (int dsig = deliverable_linux_to_darwin(sig)) {
    // Capture guest sender PID before signalling autoreap, so deferred delivery still sees
    // the child's guest PID even if automatic reaping retires its Proc slot first.
    const int32_t sender_pid = translate_sender_pid(si);
    // Tuxintosh: a signal that a knote watches is counted, and the guest ignores it still if it
    // ignores it (watch_signal).
    if (note_watched_signal(dsig) &&
        __atomic_load_n(&g_guest_actions[dsig].handler, __ATOMIC_RELAXED) == 1) return;
    if (dsig == 20 /*SIGCHLD*/ && g_sigchld_autoreap.load(std::memory_order_acquire)) {
      g_need_reap_children.store(true, std::memory_order_release);
      // An ignored SIGCHLD still drives autoreap. Wake an existing
      // suspender to collect the child, without posting a guest signal.
      if (!g_sigchld_caught.load(std::memory_order_acquire)) signal_pending_changed();
    }
    ThreadHost* th = current_thread();
    if (!th) th = g_tls_th;
    // Tuxintosh: never let a thread-directed signal escape to a different
    // recipient while the intended thread is retiring.
    const bool directed = si && si->si_code == SI_TKILL;
    if (exiting(th)) th = nullptr;
    if (directed && !th) return;
    if (vm::in_guest(pc) && th && g_sigact_lock.exchange(1, std::memory_order_acquire) == 0) {
      GuestSigAction act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        signal(sig, SIG_DFL);
      }
      g_sigact_lock.store(0, std::memory_order_release);
      if (act.handler > 1 && act.tramp) {
        uint32_t saved_mask = th->guest_sigmask;
        if (deliver_guest_signal_frame(th, uc, dsig, act, si, sender_pid, saved_mask, true)) return;
      }
      return;
    }
    if (dsig == 20 && g_sigchld_autoreap.load(std::memory_order_acquire) &&
        !g_sigchld_caught.load(std::memory_order_acquire)) {
      return;
    }
    uint32_t bit = 1u << (dsig - 1);
    if (directed) {
      __atomic_fetch_or(&th->directed_sigs, bit, __ATOMIC_RELEASE);
    } else {
      if (si) g_pending_siginfo[dsig] = *si;
      g_pending_sender_pid[dsig] = sender_pid;
      if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
      else g_pending_guest_sigs.fetch_or(bit, std::memory_order_release);
    }
    signal_pending_changed();
    kevent::interrupt_wait();  // Tuxintosh: invalidate this thread's pending sleep.
    return;
  }
  // A write into memory that is being made shareable: it waited, and goes again.
  if (sig == SIGSEGV && vm::write_held(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // Lazily realize a cross-task mach_vm_map / mach_vm_remap published into this task.
  if (sig == SIGSEGV && memobj::on_remote_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A write into a write-protected CoW snapshot range: restore writability and retry.
  if (sig == SIGSEGV && si->si_code == SEGV_ACCERR &&
      pc != reinterpret_cast<uint64_t>(si->si_addr) &&
      memobj::on_write_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A fault inside idroid_guest_cas32 (unmapped or read-only guest memory): return -1.
  if ((sig == SIGSEGV || sig == SIGBUS) &&
      pc >= reinterpret_cast<uint64_t>(idroid_guest_cas32_fault_lo) &&
      pc < reinterpret_cast<uint64_t>(idroid_guest_cas32_fault_hi)) {
    UC_PC(uc) = reinterpret_cast<uint64_t>(idroid_guest_cas32_recover);
    return;
  }
#ifdef __x86_64__
  // Tuxintosh: the same for idroid_guest_read3 (the stack arguments of a system call): return 0.
  if ((sig == SIGSEGV || sig == SIGBUS) &&
      pc >= reinterpret_cast<uint64_t>(idroid_guest_read3_fault_lo) &&
      pc < reinterpret_cast<uint64_t>(idroid_guest_read3_fault_hi)) {
    UC_PC(uc) = reinterpret_cast<uint64_t>(idroid_guest_read3_recover);
    return;
  }
#endif
  if (!vm::in_guest(pc)) {
    // A fault in the kernel itself: report and die with the default action.
    logf("ikernel: host fault signal %d pc %#llx lr %#llx addr %#llx (%s)", sig, (unsigned long long)pc,
         (unsigned long long)UC_LR(uc),
         (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr), g_exe_path);
    // Host frame chain (symbolize with llvm-addr2line -e build/android/ikernel).
    uint64_t fp = UC_FP(uc);
    for (int i = 0; i < 12 && fp && !(fp & 7); ++i) {
      uint64_t f[2];
      // Optimized code can use the frame register as a general-purpose register.
      // Stop the walk if it is not a readable host frame.
      if (!read_for_log(fp, f, sizeof f)) break;
      logf("  host frame %d %#llx", i, (unsigned long long)f[1]);
      if (f[0] <= fp) break;
      fp = f[0];
    }
    if (si->si_code <= 0) {
      // Sent by kill(1): dump guest stacks of threads waiting in syscalls and recent kevents.
      for (auto& slot : g_live) {
        ThreadHost* lt = slot.load(std::memory_order_acquire);
        if (!lt) continue;
        ucontext_t* guc = lt->in_call;
        if (guc && vm::in_guest(UC_PC(guc))) {
          logf("  guest tid %d pc %#llx lr %#llx", lt->host_tid,
               (unsigned long long)UC_PC(guc),
               (unsigned long long)UC_LR(guc));
          log_guest_frames(UC_FP(guc));
        }
      }
      kevent::dump_recent();
    }
    signal(sig, SIG_DFL);
    return;
  }
  proc::stay_if_ending();  // (nor does a fault of such a thread count)
#ifdef __x86_64__
  // Tuxintosh: a fault in guest code goes to the handler of the guest, if it has one. The
  // Java machine makes a fault on purpose at its start and continues from its handler.
  // macOS sends SIGSEGV for an address with no mapping and SIGBUS for a mapping that
  // refuses the access. The low range is reserved with no access, so the page map tells
  // the two cases apart there.
  if (sig == SIGSEGV || sig == SIGBUS || sig == SIGFPE) {
    const uint64_t addr = reinterpret_cast<uint64_t>(si->si_addr);
    int dsig = sig == SIGFPE ? 8 : 11;
    int code = si->si_code;
    if (sig == SIGBUS) {
      dsig = 10;
    } else if (sig == SIGSEGV && si->si_code == SEGV_ACCERR) {
      const bool unmapped = addr >= vm::kGuestLo && addr < vm::kGuestHi && vm::is_free(vm::round_down(addr), vm::kPage);
      if (unmapped) code = 1;  // SEGV_MAPERR
      else dsig = 10, code = 2;  // BUS_ADRERR: KERN_PROTECTION_FAILURE
    } else if (sig == SIGSEGV) {
      code = 1;
    }
    ThreadHost* th = current_thread();
    if (!th) th = g_tls_th;
    if (th && g_sigact_lock.exchange(1, std::memory_order_acquire) == 0) {
      const GuestSigAction act = g_guest_actions[dsig];
      if (act.handler > 1 && (act.flags & kDarwinSaResethand)) g_guest_actions[dsig] = {};
      g_sigact_lock.store(0, std::memory_order_release);
      if (act.handler > 1 && act.tramp && !(th->guest_sigmask & (1u << (dsig - 1)))) {
        siginfo_t info = *si;
        info.si_code = code;
        if (deliver_guest_signal_frame(th, uc, dsig, act, &info, 0, th->guest_sigmask, true, addr)) return;
      }
    }
  }
#endif
  switch (sig) {
    case SIGSYS: {
      ThreadHost* th = current_thread();
      if (th) call_enter(th, uc);
      trap::dispatch(uc);
      if (th) {
        call_leave(th, uc);
        // Linux rt_sigreturn restores uc_sigmask on return from SIGSYS; mirror the
        // thread's final Darwin mask so sigprocmask/sigreturn/signal delivery persist.
        apply_darwin_mask_to_sigset(host_mask(th, th->guest_sigmask), &uc->uc_sigmask);
      }
      return;
    }
    case SIGILL:
#ifndef __x86_64__  // Tuxintosh: nothing is emulated on x86_64
      if (si->si_code == ILL_ILLOPC && isa_compat::emulate(uc)) return;
      if (emulate_sysreg(uc)) return;
#endif
      crash_report(sig, si, uc, "illegal instruction");
      break;
    case SIGTRAP:
      if (probe_hit(uc)) return;
      crash_report(sig, si, uc, "breakpoint (brk)");
      break;
    default:
      crash_report(sig, si, uc, "fault");
      break;
  }
  trap::guest_crashed(sig);
}

void probe_add(uint64_t addr, int hits, int reg, int64_t off, int64_t off2) {
  if (g_nprobes < 64) g_probes[g_nprobes++] = {addr, 0, 0, hits, false, false, reg, off, off2};
}

bool g_probes_on = false;
std::atomic<uint32_t> g_probe_traps{0};
uint32_t g_probe_after = 2000;  // --probe-after N: arm at the program's Nth trap
extern int g_npokes;
void probes_arm();
void probes_enable(bool on) {
  g_probes_on = on;
  g_probe_traps = 0;  // counted from this program's start
}
void probe_tick() {
  if (g_probes_on && (g_nprobes || g_npokes) && g_probe_traps.fetch_add(1) == g_probe_after) probes_arm();
}

// --poke ADDR=INSN: an instruction written over guest code (experiments before a patch
// goes into tools/fwprep/cache.go); applied with the probes.
struct Poke { uint64_t addr; uint32_t insn; };
Poke g_pokes[16];
int g_npokes = 0;
void poke_add(uint64_t addr, uint32_t insn) {
  if (g_npokes < 16) g_pokes[g_npokes++] = {addr, insn};
}

void probes_arm() {
  for (int k = 0; k < g_npokes; ++k)
    logf("ikernel: poke %#llx = %#x: %s", (unsigned long long)g_pokes[k].addr, g_pokes[k].insn,
         poke(g_pokes[k].addr, g_pokes[k].insn) ? "done" : "cannot write");
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    memcpy(&p.orig, reinterpret_cast<void*>(p.addr), 4);
#ifdef __x86_64__
    p.armed = plant(p.addr);  // Tuxintosh
#else
    p.armed = poke(p.addr, kProbeBrk);
#endif
    logf("ikernel: probe %#llx (%#x): %s", (unsigned long long)p.addr, p.orig, p.armed ? "armed" : "cannot write");
  }
}

void install_signal_handlers() {
#ifndef __x86_64__  // Tuxintosh
  isa_compat::init();
#endif
  struct sigaction sa{};
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE})
    if (sigaction(s, &sa, nullptr) != 0) fatal("sigaction %d", s);
  sa.sa_flags &= ~SA_NODEFER;
  if (sigaction(kExecSignal, &sa, nullptr) != 0) fatal("sigaction %d", kExecSignal);
  sa.sa_flags |= SA_NODEFER;
  sa.sa_flags |= SA_RESTART;
  if (sigaction(kDumpSignal, &sa, nullptr) != 0) fatal("sigaction %d", kDumpSignal);
  if (sigaction(kSuspendSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSuspendSignal);
  dump_signal_mask(SIG_BLOCK);
}

int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr) {
  if (dsig < 1 || dsig > 31) return d::EINVAL_;
  if (nsa_addr && (dsig == 9 || dsig == 17)) return d::EINVAL_;
  if (osa_addr && !vm::range_in_guest(osa_addr, 16)) return d::EFAULT_;
  if (nsa_addr && !vm::range_in_guest(nsa_addr, 24)) return d::EFAULT_;

  GuestSigAction old_act{};
  GuestSigAction new_act{};
  if (nsa_addr) {
    const auto* src = reinterpret_cast<const uint8_t*>(nsa_addr);
    memcpy(&new_act.handler, src + 0, 8);
    memcpy(&new_act.tramp, src + 8, 8);
    memcpy(&new_act.mask, src + 16, 4);
    memcpy(&new_act.flags, src + 20, 4);
    new_act.mask &= ~kUncatchableDarwinMask;
  }

  {
    SigActHold h;
    old_act = g_guest_actions[dsig];
    if (old_act.handler == 0 && is_deliverable_darwin_sig(dsig)) {
      int lsig = proc::darwin_signal_to_linux(dsig);
      struct sigaction cur{};
      if (lsig > 0 && sigaction(lsig, nullptr, &cur) == 0 && cur.sa_handler == SIG_IGN)
        old_act.handler = 1;
    }
    if (nsa_addr) {
      g_guest_actions[dsig] = new_act;
      if (is_deliverable_darwin_sig(dsig)) {
        int lsig = proc::darwin_signal_to_linux(dsig);
        if (lsig > 0) {
          struct sigaction sa{};
          sigemptyset(&sa.sa_mask);
          if (dsig == 20 /*SIGCHLD*/) {
            bool autoreap = (new_act.handler == 1) || ((new_act.flags & kDarwinSaNocldwait) != 0);
            bool caught = (new_act.handler > 1 && new_act.tramp && vm::in_guest(new_act.tramp));
            g_sigchld_autoreap.store(autoreap, std::memory_order_release);
            g_sigchld_caught.store(caught, std::memory_order_release);
            if (autoreap) g_need_reap_children.store(true, std::memory_order_release);
            // Never forward SIG_IGN or SA_NOCLDWAIT on SIGCHLD to Linux: kernel auto-reaping
            // would bypass ikernel's waitpid cleanup and leak shared Proc table slots.
            // When SIGCHLD is not caught by the guest (SIG_DFL, SIG_IGN, or SIG_DFL|SA_NOCLDWAIT),
            // keep Linux SIG_DFL so exiting children never interrupt blocking syscalls (read,
            // poll, select, pselect, nanosleep, ...) with EINTR; ikernel reaps zombies internally.
            if (!caught) {
              sa.sa_handler = SIG_DFL;
              if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
              sigaction(lsig, &sa, nullptr);
            } else {
              sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
              sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
              if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
              if (new_act.flags & kDarwinSaNocldstop) sa.sa_flags |= SA_NOCLDSTOP;
              apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
              sigaction(lsig, &sa, nullptr);
            }
          } else if (new_act.handler == 1 &&
                     (g_watched_sigs.load(std::memory_order_relaxed) & (1u << (dsig - 1)))) {
            catch_watched_signal(lsig);  // Tuxintosh: a knote counts it (watch_signal)
          } else if (new_act.handler == 0 || new_act.handler == 1) {
            sa.sa_handler = (new_act.handler == 1) ? SIG_IGN : SIG_DFL;
            sigaction(lsig, &sa, nullptr);
          } else if (new_act.tramp && vm::in_guest(new_act.tramp)) {
            // Do not set Linux SA_RESTART: caught signals must interrupt blocking host
            // syscalls so call_leave delivers the guest handler immediately; eligible
            // syscalls with guest SA_RESTART are rewound in deliver_pending_guest_signal.
            sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
            sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
            if (new_act.flags & kDarwinSaNodefer) sa.sa_flags |= SA_NODEFER;
            apply_darwin_mask_to_sigset(new_act.mask, &sa.sa_mask);
            sigaction(lsig, &sa, nullptr);
          }
        }
      }
    }
  }

  if (osa_addr) {
    auto* dst = reinterpret_cast<uint8_t*>(osa_addr);
    memset(dst, 0, 16);
    memcpy(dst + 0, &old_act.handler, 8);
    memcpy(dst + 8, &old_act.mask, 4);
    memcpy(dst + 12, &old_act.flags, 4);
  }
  return 0;
}

// Tuxintosh: see signals.h.
void watch_signal(int dsig) {
  if (dsig < 1 || dsig > 31 || dsig == 20 || !is_deliverable_darwin_sig(dsig)) return;
  const int lsig = proc::darwin_signal_to_linux(dsig);
  if (lsig <= 0) return;
  SigActHold h;
  if (g_watched_sigs.fetch_or(1u << (dsig - 1), std::memory_order_acq_rel) & (1u << (dsig - 1))) return;
  struct sigaction cur{};
  if (sigaction(lsig, nullptr, &cur) != 0 || cur.sa_handler != SIG_IGN) return;
  // Ignored, by the guest or since its start (inherited): the guest sees SIG_IGN either way.
  if (g_guest_actions[dsig].handler == 0) g_guest_actions[dsig].handler = 1;
  catch_watched_signal(lsig);
}

uint32_t signal_count(int dsig) {
  return dsig >= 1 && dsig <= 31 ? g_sig_counts[dsig].load(std::memory_order_acquire) : 0;
}

int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr) {
  if (oset_addr && !vm::range_in_guest(oset_addr, 4)) return d::EFAULT_;
  if (set_addr && !vm::range_in_guest(set_addr, 4)) return d::EFAULT_;
  if (set_addr && how != 1 && how != 2 && how != 3) return d::EINVAL_;
  uint32_t old = th ? th->guest_sigmask : read_host_sigmask_darwin();
  if (oset_addr) memcpy(reinterpret_cast<void*>(oset_addr), &old, 4);
  if (set_addr) {
    uint32_t dmask = 0;
    memcpy(&dmask, reinterpret_cast<const void*>(set_addr), 4);
    dmask &= ~kUncatchableDarwinMask;
    uint32_t next = old;
    if (how == 1 /*SIG_BLOCK*/) next = old | dmask;
    else if (how == 2 /*SIG_UNBLOCK*/) next = old & ~dmask;
    else next = dmask;
    if (th) th->guest_sigmask = next;
    sync_host_sigmask(host_mask(th, next));
  }
  return 0;
}

// Tuxintosh: a signal received in a trap is queued for delivery at call_leave.
// Checking for it and then entering poll leaves a window in which a pending
// SIGCHLD can sleep forever. Block only the signals routed to the guest while
// checking, and atomically restore the wait mask in ppoll.
int guest_wait_fds(ThreadHost* th, pollfd* fds, size_t count, const timespec* timeout,
                   uint64_t mask_addr) {
  if (!mask_addr && timeout && !timeout->tv_sec && !timeout->tv_nsec)
    return poll(fds, count, 0);
  uint32_t dmask = th ? th->guest_sigmask : read_host_sigmask_darwin();
  if (mask_addr) {
    if (!vm::range_in_guest(mask_addr, sizeof dmask)) { errno = EFAULT; return -1; }
    memcpy(&dmask, reinterpret_cast<const void*>(mask_addr), sizeof dmask);
    dmask &= ~kUncatchableDarwinMask;
  }
  sigset_t blocked{}, saved{};
  sigemptyset(&blocked);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&blocked, lsig);
  }
  int error = pthread_sigmask(SIG_BLOCK, &blocked, &saved);
  if (error) { errno = error; return -1; }
  sigset_t waiting = saved;
  if (mask_addr) apply_darwin_mask_to_sigset(host_mask(th, dmask), &waiting);
  if (exiting(th)) dmask = UINT32_MAX;  // Tuxintosh: do not claim a process-wide pending signal.
  uint32_t pending = g_pending_guest_sigs.load(std::memory_order_acquire);
  if (th) pending |= thread_pending(th);
  int result = -1;
  error = EINTR;
  if (!(pending & ~dmask)) {
    result = ppoll(fds, count, timeout, &waiting);
    error = errno;
  }
  // The interrupted pselect can have unblocked a previously blocked signal.
  // Let call_leave deliver it and sigreturn restore the original mask.
  if (mask_addr && th && result < 0 && error == EINTR) {
    th->sigsuspend_restore_mask = th->guest_sigmask;
    th->sigsuspend_temp_mask = dmask;
    th->has_sigsuspend_restore = 1;
  }
  pthread_sigmask(SIG_SETMASK, &saved, nullptr);
  errno = error;
  return result;
}

int guest_sigsuspend(ThreadHost* th, uint32_t dmask) {
  // Tuxintosh: cleanup cannot receive a signal. Never sleep with an
  // impossible wake condition, or consume a surviving thread's signal.
  if (exiting(th)) return d::EINTR_;
  dmask &= ~kUncatchableDarwinMask;
  const uint32_t old_dmask = th ? th->guest_sigmask : read_host_sigmask_darwin();
  // Block while examining pending bits. The temporary unmask and futex
  // sleep are paired by g_sigwait_sequence, including a signal caught
  // during pthread_sigmask itself. No polling or synthetic host signal.
  sigset_t all_deliv{}, saved_lmask{}, lmask{};
  sigemptyset(&all_deliv);
  for (int dsig : kDeliverableDarwinSigs) {
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) sigaddset(&all_deliv, lsig);
  }
  if (const int error = pthread_sigmask(SIG_BLOCK, &all_deliv, &saved_lmask))
    return d::err(error);
  lmask = saved_lmask;
  apply_darwin_mask_to_sigset(dmask, &lmask);
  g_sigsuspend_waiters.fetch_add(1, std::memory_order_seq_cst);
  int result = d::EINTR_;
  while (!retiring_on_exec()) {
    const int32_t observed = load(&g_sigwait_sequence);
    if (g_need_reap_children.exchange(false, std::memory_order_acq_rel) ||
        (g_sigchld_autoreap.load(std::memory_order_acquire) &&
         !g_sigchld_caught.load(std::memory_order_acquire) && proc::take_child_exited())) {
      proc::reap_auto_reaped_children();
    }
    bool ready = th && (thread_pending(th) & ~dmask);
    // A concurrent sigwait or another eligible thread can consume a
    // process signal first. Reserve one for call_leave before returning
    // EINTR, without stealing a directed signal or reposting a knote.
    if (!ready) {
      uint32_t eligible = g_pending_guest_sigs.load(std::memory_order_acquire) & ~dmask;
      for (; eligible; eligible &= eligible - 1) {
        const uint32_t bit = eligible & -eligible;
        if (th && !(g_pending_guest_sigs.fetch_and(~bit, std::memory_order_acq_rel) & bit)) continue;
        if (th) __atomic_fetch_or(&th->pending_sigs, bit, __ATOMIC_RELEASE);
        ready = true;
        break;
      }
    }
    if (ready) {
      if (th) {
        th->sigsuspend_restore_mask = old_dmask;
        th->sigsuspend_temp_mask = dmask;
        th->has_sigsuspend_restore = 1;
      }
      break;
    }
    if (const int error = pthread_sigmask(SIG_SETMASK, &lmask, nullptr)) {
      result = d::err(error);
      break;
    }
    const long slept = futex(&g_sigwait_sequence, FUTEX_WAIT_PRIVATE, observed);
    const int failure = slept < 0 ? errno : 0;
    if (const int error = pthread_sigmask(SIG_BLOCK, &all_deliv, nullptr)) {
      result = d::err(error);
      break;
    }
    if (failure && failure != EAGAIN && failure != EINTR) {
      result = d::err(failure);
      break;
    }
  }
  g_sigsuspend_waiters.fetch_sub(1, std::memory_order_seq_cst);
  const int restored = pthread_sigmask(SIG_SETMASK, &saved_lmask, nullptr);
  return restored ? d::err(restored) : result;
}

int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr) {
  if (oss_addr && !vm::range_in_guest(oss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (nss_addr && !vm::range_in_guest(nss_addr, sizeof(DarwinSigAltStack))) return d::EFAULT_;
  if (oss_addr) {
    DarwinSigAltStack oss{};
    if (th) {
      oss.ss_sp = th->altstack_sp;
      oss.ss_size = th->altstack_size;
      oss.ss_flags = th->altstack_flags | (th->on_altstack ? kDarwinSsOnstack : 0);
    } else {
      oss.ss_flags = kDarwinSsDisable;
    }
    memcpy(reinterpret_cast<void*>(oss_addr), &oss, sizeof oss);
  }
  if (nss_addr && th) {
    if (th->on_altstack) return d::EPERM_;
    DarwinSigAltStack nss{};
    memcpy(&nss, reinterpret_cast<const void*>(nss_addr), sizeof nss);
    if (nss.ss_flags & ~kDarwinSsDisable) return d::EINVAL_;
    if (nss.ss_flags & kDarwinSsDisable) {
      th->altstack_sp = 0;
      th->altstack_size = 0;
      th->altstack_flags = kDarwinSsDisable;
    } else {
      if (nss.ss_size < 32768) return d::ENOMEM_;
      th->altstack_sp = nss.ss_sp;
      th->altstack_size = nss.ss_size;
      th->altstack_flags = 0;
    }
  }
  return 0;
}

bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out) {
  *err_out = 0;
  if (uctx_addr == 0) {
    uint32_t style = static_cast<uint32_t>(infostyle);
    if (th) {
      if (style == kUcSetAltStack) th->on_altstack = 1;
      else if (style == kUcResetAltStack) th->on_altstack = 0;
    }
    return false;
  }
  if (!vm::range_in_guest(uctx_addr, sizeof(DarwinUContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinUContext64 duc{};
  memcpy(&duc, reinterpret_cast<const void*>(uctx_addr), sizeof duc);
  if (!vm::range_in_guest(duc.uc_mcontext, sizeof(DarwinMContext64))) {
    *err_out = d::EFAULT_;
    return false;
  }
  DarwinMContext64 dmc{};
  memcpy(&dmc, reinterpret_cast<const void*>(duc.uc_mcontext), sizeof dmc);
#ifdef __x86_64__
  // Tuxintosh
  if (!vm::in_guest(dmc.ss.rip)) {
    *err_out = d::EINVAL_;
    return false;
  }
  {
    auto* g = uc->uc_mcontext.gregs;
    const uint64_t v[16] = {dmc.ss.rax, dmc.ss.rbx, dmc.ss.rcx, dmc.ss.rdx, dmc.ss.rdi, dmc.ss.rsi,
                            dmc.ss.rbp, dmc.ss.rsp, dmc.ss.r8,  dmc.ss.r9,  dmc.ss.r10, dmc.ss.r11,
                            dmc.ss.r12, dmc.ss.r13, dmc.ss.r14, dmc.ss.r15};
    static constexpr int kReg[16] = {REG_RAX, REG_RBX, REG_RCX, REG_RDX, REG_RDI, REG_RSI, REG_RBP, REG_RSP,
                                     REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    for (int i = 0; i < 16; ++i) g[kReg[i]] = static_cast<greg_t>(v[i]);
    g[REG_RIP] = static_cast<greg_t>(dmc.ss.rip);
    g[REG_EFL] = static_cast<greg_t>((static_cast<uint64_t>(g[REG_EFL]) & ~kUserFlags) | (dmc.ss.rflags & kUserFlags));
    if (uc->uc_mcontext.fpregs) {
      // Keep the host Linux signal frame's _fpx_sw_bytes (464..511), which describe its XSAVE
      // state: the guest's FXSAVE image holds the fast entry's description of a smaller area,
      // and overwriting the host's would drop the YMM upper halves on rt_sigreturn.
      memcpy(uc->uc_mcontext.fpregs, dmc.fs.fxsave, 464);
    }
    // The upper halves of the ymm registers, where the context is still in the frame the
    // kernel made for it (DarwinSigFrame.ymmh).
    const uint64_t mark_at = duc.uc_mcontext + sizeof(DarwinMContext64);
    uint64_t* bv = nullptr;
    if (uint8_t* ymmh = host_ymmh(uc, &bv); ymmh && vm::range_in_guest(mark_at, 8 + 256)) {
      uint64_t mark;
      memcpy(&mark, reinterpret_cast<const void*>(mark_at), 8);
      if (mark == (kYmmhMark ^ (mark_at + 8))) {
        memcpy(ymmh, reinterpret_cast<const void*>(mark_at + 8), 256);
        *bv |= 4;
      }
    }
  }
#else
  if (!vm::in_guest(dmc.ss.pc)) {
    *err_out = d::EINVAL_;
    return false;
  }

  auto& m = uc->uc_mcontext;
  for (int i = 0; i < 29; ++i) m.regs[i] = dmc.ss.x[i];
  m.regs[29] = dmc.ss.fp;
  m.regs[30] = dmc.ss.lr;
  m.sp = dmc.ss.sp;
  m.pc = dmc.ss.pc;
  m.pstate = (m.pstate & ~0xf0000000ull) | (static_cast<uint64_t>(dmc.ss.cpsr) & 0xf0000000ull);

  if (th && uc == &th->fast_uc) {
    memcpy(th->fast_q, dmc.ns.v, sizeof dmc.ns.v);
  } else if (fpsimd_context* fp = find_fpsimd(m)) {
    memcpy(fp->vregs, dmc.ns.v, sizeof dmc.ns.v);
    fp->fpsr = dmc.ns.fpsr;
    fp->fpcr = dmc.ns.fpcr;
  }
#endif

  uint32_t restored_mask = duc.uc_sigmask & ~kUncatchableDarwinMask;
  if (th) {
    th->on_altstack = (duc.uc_onstack != 0) ? 1 : 0;
    th->guest_sigmask = restored_mask;
  }
  sync_host_sigmask(host_mask(th, restored_mask));
  return true;
}

bool guest_signal_is_caught(int dsig) {
  if (dsig < 1 || dsig > 31 || !is_deliverable_darwin_sig(dsig)) return false;
  SigActHold h;
  return g_guest_actions[dsig].handler > 1 && g_guest_actions[dsig].tramp != 0;
}

// Tuxintosh: signal numbers are not interchangeable across Darwin and Linux.
// The host has blocked signals that have not entered the dispatcher yet.
// Signals interrupted inside a syscall can also be pending in the guest.
bool guest_signal_blocked(ThreadHost* th, int dsig) {
#ifdef __x86_64__
  return th && !exiting(th) && is_deliverable_darwin_sig(dsig) &&
         (th->guest_sigmask & (1u << (dsig - 1)));
#else
  return false;
#endif
}

int guest_sigpending(ThreadHost* th, uint32_t* result) {
  sigset_t host{};
  if (sigpending(&host) != 0) return d::err(errno);
  uint32_t bits = g_pending_guest_sigs.load(std::memory_order_acquire);
  if (th) bits |= thread_pending(th);
  for (int dsig : kDeliverableDarwinSigs) {
    int sig = proc::darwin_signal_to_linux(dsig);
    if (sig > 0 && sigismember(&host, sig) == 1) bits |= 1u << (dsig - 1);
  }
  *result = bits & (th ? th->guest_sigmask : read_host_sigmask_darwin());
  return 0;
}

int guest_sigwait(ThreadHost* th, uint32_t mask, int* result) {
  if (exiting(th)) return d::EINTR_;
  sigset_t wait{}, saved{};
  sigemptyset(&wait);
  uint32_t selected = 0;
  for (int dsig : kDeliverableDarwinSigs) {
    const uint32_t bit = 1u << (dsig - 1);
    if (!(mask & bit)) continue;
    int sig = proc::darwin_signal_to_linux(dsig);
    if (sig <= 0 || deliverable_linux_to_darwin(sig) != dsig) continue;
    sigaddset(&wait, sig);
    selected |= bit;
  }
  if (!selected) return d::EINVAL_;
  // Block across both the check and the sleep. A signal arriving at the host
  // wakes sigtimedwait immediately. A retiring guest can move an already
  // dispatched signal into the shared queue without a new host signal.
  // Limit sleep to 100 ms to avoid stranding it indefinitely.
  int error = pthread_sigmask(SIG_BLOCK, &wait, &saved);
  if (error) return d::err(error);
  const timespec recheck{0, 100000000};
  int found = 0;
  while (!retiring_on_exec()) {
    uint32_t pending = g_pending_guest_sigs.load(std::memory_order_acquire);
    if (th) pending |= thread_pending(th);
    for (uint32_t avail = pending & selected; avail; avail &= avail - 1) {
      const uint32_t bit = avail & -avail;
      if ((th && (__atomic_fetch_and(&th->directed_sigs, ~bit, __ATOMIC_ACQ_REL) & bit)) ||
          (th && (__atomic_fetch_and(&th->pending_sigs, ~bit, __ATOMIC_ACQ_REL) & bit)) ||
          (g_pending_guest_sigs.fetch_and(~bit, std::memory_order_acq_rel) & bit)) {
        found = __builtin_ctz(bit) + 1;
        break;
      }
    }
    if (found) break;
    int sig = sigtimedwait(&wait, nullptr, &recheck);
    if (sig < 0) {
      if (errno == EAGAIN) continue;
      if (errno == EINTR && !guest_signal_has_pending(th)) continue;
      error = d::err(errno);
      break;
    }
    found = deliverable_linux_to_darwin(sig);
    // Tuxintosh: only a host wait bypasses the async dispatcher's knote.
    // A bit taken from a guest queue above has already been counted.
    if (found) note_watched_signal(found);
    break;
  }
  const int restored = pthread_sigmask(SIG_SETMASK, &saved, nullptr);
  if (error) return error;
  if (restored) return d::err(restored);
  if (!found) return d::EINTR_;
  *result = found;
  return 0;
}

bool guest_signal_has_pending(ThreadHost* th) {
  if (th && __atomic_load_n(&th->retiring_image, __ATOMIC_ACQUIRE)) return true;
  if (exiting(th)) return false;  // Tuxintosh
  uint32_t mask = th ? th->guest_sigmask : 0;
  uint32_t th_pend = th ? thread_pending(th) : 0;
  uint32_t gl_pend = g_pending_guest_sigs.load(std::memory_order_acquire);
  return ((th_pend | gl_pend) & ~mask) != 0;
}

bool guest_sigchld_autoreap() {
  return g_sigchld_autoreap.load(std::memory_order_acquire);
}

void guest_signals_set_mask(ThreadHost* th, uint32_t dmask) {
  dmask &= ~kUncatchableDarwinMask;
  if (th) th->guest_sigmask = dmask;
  sync_host_sigmask(host_mask(th, dmask));
}

void guest_signals_reset_default(uint32_t dmask) {
  SigActHold h;
  for (int dsig : kDeliverableDarwinSigs) {
    if (!(dmask & (1u << (dsig - 1)))) continue;
    g_guest_actions[dsig] = {};
    if (dsig == 20) {
      g_sigchld_autoreap.store(false, std::memory_order_release);
      g_sigchld_caught.store(false, std::memory_order_release);
    }
    int lsig = proc::darwin_signal_to_linux(dsig);
    if (lsig > 0) signal(lsig, SIG_DFL);
  }
}

void guest_signals_on_fork(ThreadHost* th) {
  g_sigact_lock.store(0, std::memory_order_relaxed);
  g_pending_guest_sigs.store(0, std::memory_order_relaxed);
  g_sigsuspend_waiters.store(0, std::memory_order_relaxed);
  __atomic_store_n(&g_sigwait_sequence, 0, __ATOMIC_RELAXED);
  g_need_reap_children.store(false, std::memory_order_relaxed);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
    // A forked task has a new thread port. A suspension held by a
    // parent's peer cannot follow it here. The separate process-level
    // POSIX_SPAWN_START_SUSPENDED gate remains in effect.
    th->suspend_count = 0;
    th->stopped = 0;
    th->stopped_uc = nullptr;
    if (th->call_state == 2) th->call_state = 1;
    th->retiring_image = 0;
    // Tuxintosh: fork/exec preserve the ordinary mask, not a parent's exit state.
    if (__atomic_exchange_n(&th->exiting, 0, __ATOMIC_ACQ_REL)) sync_host_sigmask(th->guest_sigmask);
    th->pending_sigs = 0;
    th->directed_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->thread_port_key = 0;
  }
}

void guest_signals_on_exec(ThreadHost* th) {
  {
    SigActHold h;
    for (int dsig = 1; dsig <= 31; ++dsig) {
      if (g_guest_actions[dsig].handler > 1) {
        g_guest_actions[dsig] = {};
        if (dsig == 20) {
          g_sigchld_autoreap.store(false, std::memory_order_release);
          g_sigchld_caught.store(false, std::memory_order_release);
        }
        if (is_deliverable_darwin_sig(dsig)) {
          int lsig = proc::darwin_signal_to_linux(dsig);
          if (lsig > 0) signal(lsig, SIG_DFL);
        }
      }
    }
  }
  // Tuxintosh: the knotes end with the image. An ignored signal stays ignored, as on XNU.
  {
    SigActHold h;
    const uint32_t watched = g_watched_sigs.exchange(0, std::memory_order_acq_rel);
    for (int dsig = 1; dsig <= 31; ++dsig) {
      if (!(watched & (1u << (dsig - 1))) || g_guest_actions[dsig].handler != 1) continue;
      int lsig = proc::darwin_signal_to_linux(dsig);
      if (lsig > 0) signal(lsig, SIG_IGN);
    }
  }
  g_pending_guest_sigs.store(0, std::memory_order_relaxed);
  g_sigsuspend_waiters.store(0, std::memory_order_relaxed);
  __atomic_store_n(&g_sigwait_sequence, 0, __ATOMIC_RELAXED);
  g_need_reap_children.store(false, std::memory_order_relaxed);
  memset(g_pending_sender_pid, 0, sizeof g_pending_sender_pid);
  if (th) {
#ifdef __x86_64__
    th->trim_exec_stack = 1;
#endif
    // Tuxintosh: fork/exec preserve the ordinary mask, not a parent's exit state.
    if (__atomic_exchange_n(&th->exiting, 0, __ATOMIC_ACQ_REL)) sync_host_sigmask(th->guest_sigmask);
    th->pending_sigs = 0;
    th->directed_sigs = 0;
    th->has_sigsuspend_restore = 0;
    th->can_restart = 0;
    th->on_altstack = 0;
    th->altstack_sp = 0;
    th->altstack_size = 0;
    th->altstack_flags = kDarwinSsDisable;
    th->thread_port_key = 0;
  }
}

void install_seccomp() {
#ifdef __x86_64__
  // Trap guest system calls in the low range, sparse large arena and shared
  // region. All of these boundaries are multiples of 4 GiB. The static
  // kernel's own code is below 4 GiB.
  static_assert(vm::kGuestHi <= vm::kBigLo && vm::kBigHi <= vm::kHighLo);
  static_assert(!uint32_t(vm::kBigLo) && !uint32_t(vm::kBigHi));
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestLo >> 32), 0, 5),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestHi >> 32), 0, 3),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kBigLo >> 32), 0, 3),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kBigHi >> 32), 0, 1),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kHighLo >> 32), 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  static_assert(vm::kHighLo == TUXINTOSH_HIGH_LO);
#else
  // Trap every syscall whose pc is in [kGuestLo, kGuestHi): the guest's code.
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestLo >> 32), 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestHi >> 32), 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
#endif
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fatal("no_new_privs");
  // TSYNC: every thread of the process gets the filter.
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0)
    fatal("seccomp: %s", strerror(errno));
}

}  // namespace idroid

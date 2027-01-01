// SPDX-License-Identifier: GPL-3.0-or-later

#if defined(__x86_64__) && defined(__linux__)
#include "arch/x86_64/voice_cpu.h"
#include "exec_alias.h"
#endif

#include "arch/x86_64/memory_pressure.h"  // Tuxintosh
#include "script.h"  // Tuxintosh
#include "proc.h"
#include "audit_table.h"
#include "desktop_pressure.h"
#include "spawn_cwd.h"
#include "app_exit_scope.h"  // Tuxintosh: lab-only primary lifecycle diagnostics
#include "proc_activity.h"  // Tuxintosh
#ifdef __x86_64__
#include "halt_protocol.h"  // Tuxintosh
#endif
#include "arch/x86_64/host_pid.h"  // Tuxintosh

#include "battery.h"
#include "bsd_aio.h"
#include "sysv_sem.h"
#include "guest_tcp.h"
#include "netagent_tokens.h"  // Tuxintosh
#include "socket_owner.h"
#include "gpu.h"
#include "window_backdrop.h"
#include "hostlink.h"
#include "identity.h"
#include "iokit.h"
#include "iosurface.h"
#include "torch.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>

#include "commpage.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "image_signature.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#ifdef __x86_64__
#include "arch/x86_64/session_accounting.h"  // Tuxintosh
#endif
#include "snapshot_reclaim.h"  // Tuxintosh
#include "arch/x86_64/image_volume.h"  // Tuxintosh
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"
#include "cloexec.h"  // Tuxintosh
#include "intel_activation.h"  // Tuxintosh: kernel-private file transfer queues

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::proc {
const char* g_guest_env[16];
bool g_guest_env_all[16];
int g_nguest_env = 0;
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;

pid_t fork_guest(tuxintosh::host_pid::Identity& binding) {  // Tuxintosh
  trap::signatures_before_fork();
  battery::before_fork();
  hostlink::battery_before_fork();
  hostlink::volume_before_fork();
  torch::before_fork();
  hostlink::torch_before_fork();
  trap::necp_before_fork();
  // Tuxintosh: do not inherit a page map mid-update or a vanished thread's lock.
  memobj::snapshot::before_fork();  // Tuxintosh
  pid_t child;
  {
    tuxintosh::host_pid::Guard guard;  // Tuxintosh: no temporary pidfd crosses a fork
    child = vm::fork_with_map_lock();
    // Tuxintosh: pin the observed identity while even a second fork by
    // this same parent is excluded. Never resolve the number at publication.
    if (child >= 0)
      binding = tuxintosh::host_pid::bind(guard, child ? child : getpid(), child > 0);
  }
  const int saved_errno = errno;
  memobj::snapshot::after_fork(child == 0);  // Tuxintosh
  if (child == 0) {
    // Tuxintosh: GPU teardown calls vm::release and memobj::on_unmap before
    // exec, so the child's private region and memory-object locks must be ready.
    trap::reset_sync_after_fork();
    path::fork_child();
  }
  trap::necp_after_fork();
  hostlink::torch_after_fork(child == 0);
  torch::after_fork(child == 0);
  hostlink::volume_after_fork(child == 0);
  hostlink::battery_after_fork(child == 0);
  battery::after_fork(child == 0);
  trap::signatures_after_fork();
  errno = saved_errno;
  return child;
}

struct Proc {
  bool used;
  bool exited;
  int32_t pid;
  int32_t ppid;
  int32_t pgid;
  int32_t sid;
  int32_t host_pid;
  tuxintosh::host_pid::Identity host_identity;  // Tuxintosh: stable for this guest process
  int32_t host_pgid;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  std::atomic<uint32_t> suspend_seq;
  // Set only on image entry. A plain fork inherits no app classification.
  uint8_t app_role, service_role;
  bool app_on_exit, app_terminal;
  uint32_t app_image;
  Activity activity;              // Tuxintosh: per-process, reset on spawn/fork
  uint32_t execs;                 // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  uint64_t self_kill;             // Tuxintosh: outstanding self-KILL token, under table lock
  ImageSignature signature;
  char path[512];
  char comm[17];                  // the executable's name (p_comm, MAXCOMLEN), from its full path
  Cred cred;                      // inherited by spawned children
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  int32_t asid;                   // audit session id (default 100000, inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  uint32_t child_exited;          // nonzero when a child exited (for lock-free SIGCHLD autoreap)
  uint32_t child_exits;           // Tuxintosh: counts the children that ended (EVFILT_SIGNAL, SIGCHLD)
  char container[512];            // sandbox data container path, if containerized
  int32_t responsible;            // Tuxintosh: pid of its responsible process (inherited), 0: itself
  char pending_container[512];    // issued to this pid, not inherited on fork or spawn
  uint64_t start_abstime;         // mach_absolute_time when this process started
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
};

// Tuxintosh: use the first successful identity from this fork, whether
// captured by the parent or child. Never refresh a valid binding.
void publish_host(Proc& p, int32_t pid, pid_t host, const tuxintosh::host_pid::Identity& binding) {
  if (!p.used || p.pid != pid || p.exited) return;
  if (!p.host_pid || (p.host_pid == host && p.host_identity.error && !binding.error)) {
    p.host_identity = binding;
    p.host_pid = host;
  }
}

struct Table {
  Transfers transfers;
  shm::Lock lock;
  std::atomic<uint32_t> events;  // bumped on every exec, fork and exit (EVFILT_PROC)
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  std::atomic<int32_t> mem_level;  // host memory pressure for every guest process (in the arena,
                                   // so forks and other processes read pid 1's live value)
  // Tuxintosh: share one notification sample across all the guest's processes.
  std::atomic<uint64_t> next_pressure_ns;
  std::atomic<uint32_t> pressure_notice;
  shm::Lock pressure_lock;  // Tuxintosh: history and publication only
  pressure::SwapHistory pressure_history;
  std::atomic<int32_t> will_shutdown;  // Tuxintosh: the IOPM shutdown latch for this boot
  // Tuxintosh: pre-exit focus handoff so abrupt GUI exits (e.g. System Settings)
  // keep their menu bar alive while Finder or the next app takes ownership.
  std::atomic<int32_t> front_watch_pid;
  std::atomic<int32_t> front_exiting_pid;
  std::atomic<uint32_t> front_exit_seq;
  std::atomic<uint32_t> front_handoff_seq;
  bool subreaper;  // Tuxintosh: true only for a verified PID 1 host reaper.
  bool terminal_reboot;  // Tuxintosh: set only after an accepted reboot, under the table lock.
  // Tuxintosh: the reaper may beat another process's EVFILT_PROC
  // worker. Keep a bounded record for existing watches only. A miss is
  // an unknown outcome and cannot turn into a successful exit.
  struct Reaped { int32_t pid; uint32_t execs, forks; int32_t status; };
  uint32_t reap_count;
  Reaped reaped[kMaxProcs];
  bool app_trace, service_trace;
  uint32_t service_serial, join_serial;
  uint64_t kill_serial;  // Tuxintosh: independent of optional event tracing
  uint32_t app_serial, app_epoch, app_phase;
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
};

Table* g;
int g_self = 0;  // slot (== task) of this process

Proc& self() { return g->procs[g_self]; }

// Tuxintosh: private opt-in lab only. Keep the process table unlocked during every log write.
struct AppEvent {
  uint64_t born = 0, at = 0;
  int32_t pid = 0, source = 0, guest_status = -1;
  uint32_t image = 0, epoch = 0, phase = 0, serial = 0, activity = 0;
  uint8_t role = 0, sender_role = 0;
  bool service = false;
  bool will = false, called = false;
};
uint64_t app_now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000ull + uint64_t(t.tv_nsec);
}
// All non-atomic subject fields are captured under g->lock. Process slot reuse
// cannot redirect a send-completion record, or inherit the prior image's class.
AppEvent app_event(const Proc* p, bool service = false) {
  AppEvent e;
  if (!g->app_trace || (service ? (!g->service_trace || (p && p->app_role)) : (p && !p->app_role)))
    return e;
  e.service = service;
  if (service) e.sender_role = self().service_role;
  e.at = app_now();
  e.serial = service ? ++g->service_serial : ++g->app_serial;
  e.source = self().pid;
  e.epoch = g->app_epoch;
  e.phase = g->app_phase;
  e.will = g->will_shutdown.load(std::memory_order_relaxed) != 0;
  if (p) {
    e.pid = p->pid;
    e.born = p->start_abstime;
    e.image = p->app_image;
    e.role = service ? p->service_role : p->app_role;
    e.called = p->app_on_exit;
    if (e.called) e.guest_status = p->status;
    e.activity = (p->activity.options & Activity::Track ? 1u : 0u) |
                 (p->activity.local ? 2u : 0u) | (p->activity.external ? 4u : 0u) |
                 (p->activity.terminating ? 8u : 0u);
  }
  return e;
}
AppEvent app_terminal(Proc& p) {
  if (!g->app_trace || (!p.app_role && !g->service_trace) || p.app_terminal) return {};
  p.app_terminal = true;
  return app_event(&p, !p.app_role);
}

// Tuxintosh: only numeric categories leave the kernel, never image paths.
// Classify once on entry under the table lock. A fork with no exec stays 0.
uint8_t service_class(int32_t pid, std::string_view path) {
  if (pid == 1 && path == "/sbin/launchd") return 6;
  if (path.find(".xpc/") != path.npos) return 3;
  if (path.find(".appex/") != path.npos) return 4;
  if (path.find(".app/") != path.npos) return 2;
  if (path.starts_with("/usr/") || path.starts_with("/System/") ||
      path.starts_with("/sbin/")) return 1;
  return 5;
}

void service_log(const AppEvent& e, const char* event, int route, int sig, int rc,
                 int st, uint32_t attempt) {
  if (e.serial == 2049) {
    logf("ikernel: service_exit_v1 overflow");
    return;
  }
  logf("ikernel: service_exit_v1 event=%s seq=%u ns=%llu epoch=%u phase=%u will=%d source=%d "
       "sender=%u target=%d born=%llu image=%u class=%u activity=%u on_exit=%d "
       "route=%d signal=%d rc=%d attempt=%u host_signal=%d exitcode=%d",
       event, e.serial, (unsigned long long)e.at, e.epoch, e.phase, int(e.will), e.source,
       unsigned(e.sender_role), e.pid, (unsigned long long)e.born, e.image, unsigned(e.role),
       e.activity, int(e.called), route, sig, rc, attempt,
       st >= 0 && WIFSIGNALED(st) ? WTERMSIG(st) : 0,
       st >= 0 && WIFEXITED(st) ? WEXITSTATUS(st) : -1);
}
void app_log(const AppEvent& e, const char* event, int route = 0, int sig = 0, int rc = 0,
             int st = -1, uint32_t attempt = 0) {
  if (!e.serial || e.serial > 2049) return;
  const int saved = errno;
  if (e.service) {
    service_log(e, event, route, sig, rc, st, attempt);
  } else if (e.serial == 2049) {
    logf("ikernel: app_exit_v1 overflow");
  } else {
    const bool signaled = st >= 0 && WIFSIGNALED(st);
    const bool exited = st >= 0 && WIFEXITED(st);
    logf("ikernel: app_exit_v1 event=%s seq=%u ns=%llu epoch=%u phase=%u will=%d source=%d "
         "target=%d born=%llu image=%u role=%u activity=%u on_exit=%d guest_status=%d "
         "route=%d signal=%d rc=%d attempt=%u signaled=%d host_signal=%d exited=%d exitcode=%d",
         event, e.serial, (unsigned long long)e.at, e.epoch, e.phase, int(e.will), e.source,
         e.pid, (unsigned long long)e.born, e.image, unsigned(e.role), e.activity,
         int(e.called), e.guest_status, route, sig, rc, attempt, int(signaled),
         signaled ? WTERMSIG(st) : 0, int(exited), exited ? WEXITSTATUS(st) : -1);
  }
  errno = saved;
}
void service_boundary(const char* event) {
  if (!g->service_trace) return;
  AppEvent e;
  {
    shm::Hold h(g->lock);
    e = app_event(nullptr, true);
  }
  app_log(e, event);
}

AppEvent app_target(int32_t pid, pid_t host, int sig, bool service_only = false) {
  if (service_only && !g->service_trace) return {};
  if (!g->app_trace || (sig != SIGTERM && sig != SIGKILL)) return {};
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.pid == pid && p.host_pid == host)
      return app_event(&p, service_only || !p.app_role);
  return {};
}
void app_result(AppEvent e, int route, int sig, int rc) {
  if (!e.serial) return;
  const uint32_t attempt = e.serial;
  {
    shm::Hold h(g->lock);
    e.serial = e.service ? ++g->service_serial : ++g->app_serial;
    e.at = app_now();
    e.epoch = g->app_epoch;
    e.phase = g->app_phase;
    e.will = g->will_shutdown.load(std::memory_order_relaxed) != 0;
  }
  app_log(e, "result", route, sig, rc, -1, attempt);
}

// Tuxintosh: an on_exit notification precedes the actual Linux exit. Keep
// already announced app images observable until an eligible parent has a
// terminal status. Never notify the guest or release any resources here.
bool app_pending(const Proc& p) {
  return g->app_trace && p.used && p.exited && p.ppid == self().pid && p.app_role &&
         p.app_on_exit && !p.app_terminal && p.host_pid > 1 &&
         !p.host_identity.error && p.host_identity.inode;
}

// Only the verified Linux child may supply evidence. Both the transient
// handle and its fork guard go out of scope before reacquiring g->lock.
bool read_verified_child(pid_t host, const tuxintosh::host_pid::Identity& expected, siginfo_t& si,
                         bool retry_interrupts = true) {
  namespace hp = tuxintosh::host_pid;
  if (hp::mode != hp::Mode::Verified || expected.error || !expected.inode ||
      host <= 1 || host == getpid()) return false;
  hp::Guard guard;
  hp::Handle file(host);
  hp::Identity observed{};
  if (file.fd < 0 || file.inspect(observed, false) || observed.inode != expected.inode ||
      observed.device != expected.device) return false;
  long result;
  do {
    si = {};
    result = syscall(SYS_waitid, hp::pidfd_wait, file.fd, &si,
                     WEXITED | WNOHANG | WNOWAIT, nullptr);
  } while (retry_interrupts && result < 0 && errno == EINTR);
  return result == 0 && (!si.si_pid || (si.si_pid == host &&
      (si.si_code == CLD_EXITED || si.si_code == CLD_KILLED || si.si_code == CLD_DUMPED)));
}

// Return true only if a verified child is still running. A concurrent wait
// can collect it at any point and wins if it records its evidence first.
bool app_observe_ended(int slot, int32_t pid, pid_t host) {
  tuxintosh::host_pid::Identity expected{};
  uint64_t born;
  uint32_t image;
  uint8_t role;
  {
    shm::Hold h(g->lock);
    const Proc& p = g->procs[slot];
    if (!app_pending(p) || p.pid != pid || p.host_pid != host) return false;
    expected = p.host_identity;
    born = p.start_abstime;
    image = p.app_image;
    role = p.app_role;
  }
  siginfo_t si{};
  if (!read_verified_child(host, expected, si)) return false;
  AppEvent observed;
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[slot];
    if (!app_pending(p) || p.pid != pid || p.host_pid != host ||
        p.start_abstime != born || p.app_image != image || p.app_role != role ||
        p.host_identity.inode != expected.inode || p.host_identity.device != expected.device)
      return false;
    if (!si.si_pid) return true;
    observed = app_terminal(p);
  }
  const int status = si.si_code == CLD_EXITED ? (si.si_status & 255) << 8 :
                     (si.si_status & 127) | (si.si_code == CLD_DUMPED ? 128 : 0);
  app_log(observed, "poll", 0, 0, 0, status);
  return false;
}


// Tuxintosh: the first observation of an exit transfers direct children,
// including unreaped zombies, to launchd. Called under the table lock both
// on ordinary exits and on host signal / wait paths. Only waitpid owns
// reclamation. Linux delivers the actual SIGCHLD to the new parent.
void mark_exited(Proc& p) {
  if (p.exited) return;
  p.exited = true;
  sysv_sem::process_exit(p.pid);
  auto& init = g->procs[0];
  if (!g->subreaper || p.pid <= 1 || !init.used || init.exited) return;
  for (auto& child : g->procs) {
    if (!child.used || child.ppid != p.pid) continue;
    child.ppid = 1;
    if (child.exited) {
      __atomic_store_n(&init.child_exited, 1, __ATOMIC_RELEASE);
      __atomic_fetch_add(&init.child_exits, 1, __ATOMIC_RELEASE);
    }
  }
}

// Under the process lock, claim the task once. The IPC slot and the process
// table entry have independent lifetimes. Destroy the task after unlocking.
int take_task(Proc& p) {
  if (p.task_gone) return -1;
  p.task_gone = true;
  return p.task;
}

// A failed fork (host == 0), or a child reaped after a failed spawn. A watcher
// or a concurrent wait4 may already have retired the task or the process.
void discard_child(int pslot, int slot, int32_t pid, pid_t host) {
  int task;
  {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    if (!p.used || p.pid != pid || p.host_pid != host || p.task != slot) return;
    mark_exited(p);
    p.used = false;
    task = take_task(p);
  }
  if (task >= 0) ipc::task_destroy(task, pid);
}

// p_comm as XNU sets it at exec: the last component of the full path, before `path` may
// cut it off.
void set_comm(Proc& p, const char* full_path) {
  const char* base = strrchr(full_path, '/');
  snprintf(p.comm, sizeof p.comm, "%s", base ? base + 1 : full_path);
}

// An exec of a running process (not a spawned child's first image): NOTE_EXEC.
void note_exec() {
  {
    shm::Hold h(g->lock);
    self().execs++;
    self().self_kill = 0;  // Tuxintosh: a new image never joins its predecessor
  }
  shm::wake_all(&g->events);
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// One slot per environment option, one for the panel, one for the
// compositor. Keep both exec paths sized for the full option table.
using AddedEnvironment = const char*[sizeof(g_guest_env) / sizeof(g_guest_env[0]) + 2];
int guest_env(const char* gpath, AddedEnvironment& out) {
  int n = 0;
  const bool traced = only_matches(gpath);
  for (int i = 0; i < g_nguest_env; ++i) {
    if (!g_guest_env_all[i] && !traced) continue;
    // A later one of the same name that this program gets replaces this one (ikernel.args,
    // which follows the app's options, overrides them): a guest's getenv finds the first.
    const char* eq = strchr(g_guest_env[i], '=');
    size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
    bool replaced = false;
    for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
      replaced = (g_guest_env_all[j] || traced) && strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
    if (!replaced) out[n++] = g_guest_env[i];
  }
  if (g_panel_env) out[n++] = g_panel_env;
  if (const char* backdrop = tuxintosh::display::backdrop_default(
          gpath, gpu::glass(), getenv("TUX_REFRESH_BACKDROPS"), out, n))
    out[n++] = backdrop;
  return n;
}

// Each list owns all of its strings. A fork makes independent copies of the
// owner. Normal returns, including early spawn failures, release their copy.
struct FreeExecStrings {
  void operator()(char** list) const {
    for (char** s = list; *s; ++s) free(*s);
    free(list);
  }
};
using ExecStrings = std::unique_ptr<char*[], FreeExecStrings>;

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
ExecStrings copy_strings(const char* const* v, const char* const* extra = nullptr, int nextra = 0) {
  size_t n = 0;
  while (v && v[n]) ++n;
  ExecStrings r(static_cast<char**>(calloc(n + nextra + 1, sizeof(char*))));
  if (!r) return {};
  for (size_t i = 0; i < n; ++i)
    if (!(r[i] = strdup(v[i]))) return {};
  // A launched program may pass its complete environment on to exec or
  // spawn. Do not append the same defaults again at each level. Preserve
  // the first value, including an app's explicit setting, as getenv does.
  size_t end = n;
  for (int i = 0; i < nextra; ++i) {
    const char* eq = strchr(extra[i], '=');
    if (eq && eq != extra[i]) {
      const size_t key = static_cast<size_t>(eq - extra[i]) + 1;
      size_t j = 0;
      while (j < end && strncmp(r[j], extra[i], key) != 0) ++j;
      if (j != end) continue;
    }
    if (!(r[end++] = strdup(extra[i]))) return {};
  }
  return r;
}

ExecStrings copy_args(uint64_t guest, const tuxintosh::ScriptLine& line, const char* script) {
  auto args = copy_strings(reinterpret_cast<const char* const*>(guest));
  if (args && script) args.reset(tuxintosh::script_argv(args.release(), line, script));
  return args;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

// Tuxintosh: both wait paths call this under the process table lock.
// Preserve any guest status reported before host teardown. A host signal
// can instead be first observed by waitpid, before poll_children runs.
void record_reap(Proc& p, int st) {
  const bool first = !p.exited;
  if (first) p.status = wait_status_to_darwin(st);
  mark_exited(p);
  g->reaped[g->reap_count++ % kMaxProcs] = {p.pid, p.execs, p.forks, p.status};
  p.used = false;
  if (first) shm::wake_all(&g->events);
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "fileports", "audit"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

void init_first(int32_t pid) {
  g = shm::make<Table>();
  sysv_sem::init();
  guest_tcp::init();
  socket_owner::init();
  netagent::init();  // Tuxintosh
  g->next_pid = pid + 1;
  // Tuxintosh: keep detached descendants in the guest's wait hierarchy.
  // Linux otherwise adopts them into a host ancestor outside this table.
  g->subreaper = false;
  g->terminal_reboot = false;
  g->app_phase = g->app_epoch = g->app_serial = 0;
  const char* opt_in = getenv("TUXINTOSH_OSLAB_APP_EXIT");
  g->app_trace = pid == 1 && opt_in && !strcmp(opt_in, "1") &&
                 !strcmp(path::root(), "/mac") && !strcmp(path::shm_dir(), "/scratch/.ikernel-shm") &&
                 !access("/mac/Library/oslab-case", F_OK);
  const char* service_opt = getenv("TUXINTOSH_OSLAB_SERVICE_EXIT");
  g->service_serial = g->join_serial = 0;
  g->kill_serial = 0;
  g->service_trace = g->app_trace && service_opt && !strcmp(service_opt, "1");
#ifdef __x86_64__
  if (pid == 1) {
    g->subreaper = prctl(PR_SET_CHILD_SUBREAPER, 1L, 0L, 0L, 0L) == 0;
    if (!g->subreaper)
      logf("ikernel: cannot adopt orphaned children (errno %d)", errno);
  }
#endif
  g->next_pressure_ns = 0;  // Tuxintosh
  g->pressure_notice = pressure::kNormal;
  g->pressure_history.native = pressure::kNormal;  // Tuxintosh: separate native hysteresis
  g->will_shutdown = 0;  // Tuxintosh
  g->mem_level = 80;  // until the first pressure look, as this level always answered
  shared_slot("personas", 32 * 1024);
  shared_slot("fileports", 64 * 1024);
  static_cast<audit::Table*>(shared_slot("audit", sizeof(audit::Table)))->init();
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  p.pgid = pid;
  p.sid = pid;
  p.host_pid = getpid();
  p.host_identity = tuxintosh::host_pid::record(p.host_pid, false, true);  // Tuxintosh
  p.host_pgid = static_cast<int32_t>(getpgrp());
  p.task = 0;
  p.persona = kNoPersona;
  p.asid = 100000;
  p.start_abstime = commpage::absolute_time();
  g_self = 0;
  app_exit_phase(0);
  service_boundary("begin");
}

// Tuxintosh: an observed monitor transition is not a successful quit.
void app_exit_phase(int phase) {
  if (!g || !g->app_trace) return;
  AppEvent e;
  {
    shm::Hold h(g->lock);
    if (phase == 5 && g->app_phase == 5) return;
    if (phase == 2 || phase == 5) ++g->app_epoch;
    g->app_phase = phase;
    e = app_event(nullptr);
  }
  app_log(e, "phase");
}

// A sequence fence precedes the attempt, including failed Confirm calls.
// Do not change epoch or phase until the real transition succeeds.
void app_exit_fence() {
  if (!g || !g->app_trace) return;
  AppEvent fence;
  {
    shm::Hold h(g->lock);
    fence = app_event(nullptr);
  }
  app_log(fence, "preconfirm");
}

int32_t self_pid() { return self().pid; }
int self_slot() { return g_self; }
Transfers& transfers() { return g->transfers; }
std::atomic<int32_t>& will_shutdown() { return g->will_shutdown; }  // Tuxintosh

std::atomic<uint32_t>* events_word() { return g ? &g->events : nullptr; }

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status, bool registered) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) {
    // Tuxintosh: guest PIDs increase monotonically. Never match a slot,
    // host PID, or a new registration against a previous process.
    if (registered && pid > 0) {
      for (const auto& r : g->reaped) {
        if (r.pid != pid) continue;
        *execs = r.execs;
        *forks = r.forks;
        *exited = true;
        *status = r.status;
        return true;
      }
    }
    return false;
  }
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

int task_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

// Tuxintosh: resolve a host-managed executable alias for any compatibility app.
static bool exec_alias(const char* path, char* out, size_t capacity) {
  static constexpr char kAliases[] = "/Library/Application Support/Apfelkern/exec-aliases";
  char host[path::kMax];
  if (path::resolve(kAliases, true, host) || access(host, R_OK)) return false;
  int fd = open(host, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return false;
  char manifest[4096];
  ssize_t n;
  do {
    n = read(fd, manifest, sizeof manifest);
  } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) return false;
  return tuxintosh::exec_alias::match(
      manifest, size_t(n), path, out, capacity,
      [](const char* target, char* resolved_out, size_t size) {
        char resolved[path::kMax];
        if (path::resolve(target, true, resolved) || access(resolved, X_OK)) return false;
        const int w = snprintf(resolved_out, size, "%s", target);
        return w > 0 && size_t(w) < size;
      });
}

// Spawn and execve already copied their input before replacing the image.
// The caller transfers ownership, including any rewritten script arguments.
[[noreturn]] static void enter_image(const char* path_in, ExecStrings args, ExecStrings env) {
#ifdef __x86_64__
  tuxintosh::accounting::reset();  // Tuxintosh: an exec can never inherit this permission.
#endif
  char path_buf[1024];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  char* const* argv = args.get();
  char* const* envp = env.get();
  int argc = 0;
  while (argv[argc]) ++argc;

  // Tuxintosh: opt-in client for the image service, with its own executable
  // identity and no Apple entitlements. The original utility remains intact.
  if (tuxintosh::disk::handles(path_buf, argc, argv)) {
    char host[path::kMax];
    if (!path::resolve(tuxintosh::disk::helper, true, host) && !access(host, X_OK))
      snprintf(path_buf, sizeof path_buf, "%s", tuxintosh::disk::helper);
  } else {
    char alias[1024];
    if (exec_alias(path_buf, alias, sizeof alias))
      snprintf(path_buf, sizeof path_buf, "%s", alias);
  }
  snprintf(g_exe_path, 1024, "%s", path_buf);
#ifdef __x86_64__
  tuxintosh::halt::protocol.image(self_pid(), path_buf, argc, argv);  // Tuxintosh
#endif
  // The saved IDs of a new user image must reflect the effective IDs at
  // exec. Do not retain the launch helper's old privileges after a full
  // drop to an ordinary user. Never change a real or effective ID here.
  if (!assumed_identity()) {
    shm::Hold h(g->lock);
    auto& ids = self().cred;
    if (ids.ruid >= 501 && ids.ruid == ids.euid && ids.rgid == ids.egid && ids.egid != 0) {
      ids.svuid = ids.euid;
      ids.svgid = ids.egid;
    }
  }
  {
    shm::Hold h(g->lock);
    self().signature = {};
    snprintf(self().path, sizeof self().path, "%s", path_buf);
  }
  set_comm(self(), path_buf);
  if (g->app_trace) {
    AppEvent old, image;
    {
      shm::Hold h(g->lock);
      Proc& p = self();
      old = app_event(&p);
      p.app_role = exit_trace::classify(path_buf);
      if (g->service_trace) p.service_role = service_class(p.pid, path_buf);
      p.app_image = p.execs;
      p.app_on_exit = p.app_terminal = false;
      image = app_event(&p);
    }
    app_log(old, "replaced");
    app_log(image, "image");
  }
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(path_buf, '/');
    const char* name = base ? base + 1 : path_buf;
    prctl(PR_SET_NAME, name, 0, 0, 0);
    log_program(name);

    // Tiered Linux nice scheduling inside the guest so heavy macOS app launches
    // (e.g. Discord/Electron helpers) and background indexers never preempt
    // WindowServer, HID input, CoreAudio, or Linux SurfaceHost presentation.
    // Keep interactive ExtensionKit UI panes (e.g. System Settings .appex) at 0.
    const std::string_view base_sv(name);
    int target_nice = 0;
    if (base_sv == "WindowServer" || base_sv == "hidd" || base_sv == "coreaudiod" ||
        base_sv == "audiomxd" || base_sv == "SurfaceHost") {
      target_nice = -9;
    } else if (base_sv == "launchd" || base_sv == "Dock" || base_sv == "SystemUIServer" ||
               base_sv == "ControlCenter" || base_sv == "NotificationCenter" ||
               base_sv == "loginwindow" || base_sv == "pboard" || base_sv == "xpcproxy") {
      target_nice = -5;
    } else if (base_sv == "mds" || base_sv == "mds_stores" || base_sv == "mdworker" ||
               base_sv == "mdworker_shared" || base_sv == "corespotlightd" ||
               base_sv == "corespotlightservice" || base_sv == "iconservicesagent" ||
               base_sv == "iconservicesd" || base_sv == "backupd" ||
               base_sv == "photoanalysisd" || base_sv == "mediaanalysisd" ||
               base_sv == "WallpaperAerialsExtension") {
      target_nice = 8;
    }
    if (target_nice < 0) {
      struct rlimit rl{};
      if (getrlimit(RLIMIT_NICE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
        const int min_nice = 20 - static_cast<int>(rl.rlim_cur);
        if (target_nice < min_nice) target_nice = min_nice;
      }
    }
    (void)setpriority(PRIO_PROCESS, 0, target_nice);
  }

  // Tuxintosh: the load of a new program closes the descriptors that the guest marked
  // close-on-exec, as XNU does in exec (cloexec.h). No host execve does it here.
  {
    int marked[900];
    const int n = tuxintosh::cloexec::take(marked, 900);
    for (int i = 0; i < n; ++i) {
      if (tuxintosh::activation::internal(marked[i])) continue;  // Tuxintosh
      kevent::socket_gone(marked[i]);
      trap::net_fd_closed(marked[i]);
      close(marked[i]);
    }
  }
  ILOG(kLoad, "exec %s: fd0 %s", path_buf, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  bsd_aio::reset();
  iosurface::reset();
  gpu::reset();
  // Tuxintosh: a root with no shared cache can still run a static program (one with
  // LC_UNIXTHREAD and no dyld, as tests/guest/hello.S): XNU needs no cache for those.
  bool have_cache = false;
  {
    char cache[path::kMax], host[path::kMax];
    snprintf(cache, sizeof cache, "%s", loader::shared_cache_dir());
    have_cache = path::resolve(cache, true, host) == 0 && access(host, R_OK) == 0;
  }
  if (have_cache) loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  else vm::reset();
  commpage::install();
  loader::Image exe;
  if (int e = loader::map_executable(path_buf, &exe)) {
    logf("ikernel: cannot load %s: errno %d", path_buf, e);
    on_exit(127 << 8);
    _exit(127);
  }
#ifdef __x86_64__
  tuxintosh::accounting::enter(exe.accounting_login, self_pid(), envp);  // Tuxintosh
#endif
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(path_buf, "/var/containers/Bundle/Application/") != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(path_buf, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(path_buf, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
  if (profile) set_sandboxed();
  probes_enable(only_matches(path_buf));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  th->host_tid = static_cast<int32_t>(gettid());
  if (th->thread_port && ipc::kobject_of(th->thread_port) == mig::Kobj::kThread) {
    ipc::kobject_destroy(th->thread_port);
    ipc::port_deallocate(th->thread_port);
  }
  th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  th->reply_port = 0;
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;
  guest_signals_on_exec(th);
#if defined(__x86_64__) && defined(__linux__)
  tuxintosh::voice_cpu::exec(path_buf);
#endif
  th->thread_port_key = ipc::kobject_key(th->thread_port, mig::Kobj::kThread);

  uint64_t lo, hi;
  uint64_t sp = loader::build_stack(exe, path_buf, argc, argv, envp, &lo, &hi, th->thread_port);
  // build_stack copied every byte to the guest. This frame never unwinds,
  // even for a suspended child, so release the host snapshots explicitly.
  args.reset();
  env.reset();
  loader::Image dyld;
  // Tuxintosh: a static program starts at its own entry point, with argc at the stack pointer
  // (build_stack puts the program's header under it, for dyld).
  // Older dynamic programs also have an LC_UNIXTHREAD entry. Only dyld can
  // enter those after binding their imports and running their initializers.
  const bool is_static = exe.entry != 0 && !exe.loads_dyld;
  if (is_static) {
    dyld.entry = exe.entry;
    sp += 8;
  } else if (!have_cache) {
    fatal("no shared cache in the root (%s), and %s is not a static program", loader::shared_cache_dir(), path_buf);
  } else if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) fatal("cannot load dyld: errno %d", e);

  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0) break;
    shm::wait(&self().suspend_seq, seq, -1);
  }

  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", path_buf, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  threads::GuestRegs r{};
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

void exec_image(const char* path, const char* const* argv, const char* const* envp) {
  // Initial startup borrows its input vectors. Keep the public copy contract.
  auto args = copy_strings(argv);
  auto env = copy_strings(envp);
  if (!args || !env) fatal("cannot copy initial exec arguments");
  enter_image(path, std::move(args), std::move(env));
}

// The host thread that ends this process, 0 while it lives. What on_exit() takes apart, the other
// threads still use until the host has ended them: a wait of theirs would return that its semaphore
// is gone, and libdispatch ends on a breakpoint of its own then, so that the log showed that crash
// in place of the process's own end, or the parent was told of a signal for an exit. On XNU none
// of them gets back to its program once exit() has begun.
static std::atomic<int> g_ending{0};

void stay_if_ending() {
  const int by = g_ending.load(std::memory_order_acquire);
  if (by == 0 || by == gettid()) return;
  while (true) pause();  // (until the host ends the process)
}

int32_t front_exit_watch(int32_t watch_pid, int32_t timeout_ms) {
  if (!g) return 0;
  if (watch_pid < 0) {
    g->front_watch_pid.store(0, std::memory_order_release);
    g->front_exiting_pid.store(0, std::memory_order_release);
    shm::wake_all(&g->front_handoff_seq);
    return 0;
  }
  const uint32_t seq = g->front_exit_seq.load(std::memory_order_acquire);
  g->front_watch_pid.store(watch_pid, std::memory_order_release);
  if (watch_pid > 0 && g->front_exiting_pid.load(std::memory_order_acquire) == watch_pid) {
    return g->front_exiting_pid.exchange(0, std::memory_order_acq_rel);
  }
  if (timeout_ms > 0) {
    shm::wait(&g->front_exit_seq, seq, static_cast<int64_t>(timeout_ms) * 1000000ll);
  }
  return g->front_exiting_pid.exchange(0, std::memory_order_acq_rel);
}

void on_exit(int status) {
  int none = 0;
  if (!g_ending.compare_exchange_strong(none, gettid(), std::memory_order_acq_rel)) stay_if_ending();
  if (!g) return;
  // Notify tuxintosh-session BEFORE mark_exited() and ipc::task_destroy() so
  // WindowServer and LaunchServices keep the menu bar solid while the next
  // foreground app (Finder or another open window) takes ownership cleanly.
  if (g->will_shutdown.load(std::memory_order_relaxed) == 0 &&
      self().pid > 1 &&
      g->front_watch_pid.load(std::memory_order_acquire) == self().pid) {
    const uint32_t hseq = g->front_handoff_seq.load(std::memory_order_acquire);
    g->front_exiting_pid.store(self().pid, std::memory_order_release);
    shm::wake_all(&g->front_exit_seq);
    shm::wait(&g->front_handoff_seq, hseq, 140ll * 1000000ll);
  }
  if (self().pid == 1 || log_on(Log::kLoad))
    logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
  AppEvent announced;
  {
    shm::Hold h(g->lock);
    self().status = status;
    if (g->app_trace) self().app_on_exit = true;
    announced = app_event(&self());
    // Tuxintosh: an unobserved, abruptly terminated parent has already
    // lost its host children. Notify the process that can actually wait.
    if (g->subreaper && self().ppid > 1 && ::getppid() == g->procs[0].host_pid)
      self().ppid = 1;
    mark_exited(self());  // its task slot may be reused; the entry waits for the reaper
    if (Proc* parent = by_pid(self().ppid)) {
      __atomic_store_n(&parent->child_exited, 1, __ATOMIC_RELEASE);
      __atomic_fetch_add(&parent->child_exits, 1, __ATOMIC_RELEASE);  // Tuxintosh
    }
  }
  shm::wake_all(&g->events);
  app_log(announced, "on_exit");
  torch::on_process_exit();
  ipc::task_destroy(self().task, self().pid);
  shm::Hold h(g->lock);
  self().task_gone = true;
}

// Host memory pressure as the guest's memorystatus level (kern.memorystatus_level,
// memorystatus_get_level): XNU exposes available memory as a percentage of total memory
// (0..100, falling as pressure rises; the base answered a constant 80). iOS sheds processes
// itself when memory runs out, lowest priority first; ikernel has no memorystatus daemon,
// and until now the first thing to die under Android pressure was the panel app whole
// (LMK-killed, every guest process in it). On mobile only, pid 1 watches the host's
// MemAvailable and under pressure kills restartable guest processes: on-demand extensions
// (widget and poster .appex processes, which launchd starts again when asked) below 12%,
// and non-core system daemons below 6%. Core daemons (including iDroid's own installer and
// DNS daemons), active camera capture, and foreground apps are never shed.
int32_t memorystatus_level() { return g ? g->mem_level.load() : 80; }

// Tuxintosh: independent of memorystatus_level and the existing low-memory
// policy. Used by subscribers and pressure queries outside the kevent lock.
// At most one reader per second per boot. A terminated sampler cannot strand
// the other processes behind a lock.
uint32_t pressure_notice(uint64_t now_ns) {
  if (!g) return pressure::kNormal;
  uint64_t next = g->next_pressure_ns.load(std::memory_order_relaxed);
  if (now_ns >= next && g->next_pressure_ns.compare_exchange_strong(next, now_ns + 1000000000ull)) {
    // Tuxintosh: pressure edges are advisory. The existing timer remains
    // the sole sampler. A delayed read never overwrites a later decision.
    pressure::SwapSample input{};
    const auto headroom = pressure::observe(&input);
    input.roomy &= headroom.valid && headroom.recovering && !headroom.warning;
    shm::Hold h(g->pressure_lock);
    auto& history = g->pressure_history;
    if (now_ns <= history.stamp) return g->pressure_notice.load();
    history.native = headroom.observed_state(history, now_ns);
    const uint32_t current = pressure::effective(history.advance(now_ns, input), history.native);
    if (current != g->pressure_notice.load()) g->pressure_notice.store(current);
    return current;
  }
  return g->pressure_notice.load();
}

// Tuxintosh: a client may query the level immediately inside its callback,
// or poll it without installing a listener. Reuse the same per-boot sampler
// in either case and preserve the existing critical host signal.
int32_t dispatch_pressure_level() {
  return static_cast<int32_t>(pressure_notice(app_now()));
}

bool host_mem_available_bytes(uint64_t* out) {
  if (!out) return false;
  long avail_kb = 0, free_kb = 0;
  bool have_avail = false, have_free = false;
  if (FILE* f = fopen("/proc/meminfo", "re")) {
    char line[128];
    while (fgets(line, sizeof line, f)) {
      if (sscanf(line, "MemAvailable: %ld", &avail_kb) == 1) {
        have_avail = true;
        break;
      }
      if (sscanf(line, "MemFree: %ld", &free_kb) == 1) have_free = true;
    }
    fclose(f);
  }
  if (have_avail) {
    *out = avail_kb > 0 ? static_cast<uint64_t>(avail_kb) * 1024ull : 0;
    return true;
  }
  if (have_free) {
    *out = free_kb > 0 ? static_cast<uint64_t>(free_kb) * 1024ull : 0;
    return true;
  }
  struct sysinfo si{};
  if (sysinfo(&si) == 0) {
    *out = static_cast<uint64_t>(si.freeram) * si.mem_unit;
    return true;
  }
  return false;
}

bool is_protected_daemon(const char* path) {
  if (!path || !*path) return false;
  static constexpr std::string_view kProtectedPaths[] = {
      "/usr/libexec/idroid-installd",
      "/usr/libexec/idroid-dns",
      "/usr/libexec/cameracaptured",
  };
  const std::string_view p(path);
  for (std::string_view prot : kProtectedPaths)
    if (p == prot) return true;
  // Core system daemons matching fwprep's launchdCoreKeepLabels and macCoreDaemons sets,
  // matched by full executable basename rather than 16-byte truncated p.comm (which would
  // truncate containermanagerd, iconservicesagent, MobileFileIntegrity, etc.).
  const size_t slash = p.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? p : p.substr(slash + 1);
  static constexpr std::string_view kCore[] = {
      "launchd",              "SpringBoard",         "backboardd",       "runningboardd",
      "configd",              "logd",                "tccd",             "securityd",
      "notifyd",              "distnoted",           "fseventsd",        "containermanagerd",
      "cfprefsd",             "lsd",                 "trustd",           "timed",
      "powerd",               "powerexceptionsd",    "UserEventAgent",   "mDNSResponder",
      "audiomxd",             "iconservicesagent",   "pkd",              "fontservicesd",
      "keybagd",              "usermanagerd",        "MobileFileIntegrity", "apfs_iosd",
      "syslogd",              "bluetoothd",          "wifid",            "WirelessRadioManager",
      "PerfPowerServices",    "seld",                "aonsensed",        "dhcp6d",
      "sntpd",                "ClarityBoard",        "checkerboard",     "idroid-installd",
      "idroid-dns",           "cameracaptured",
      // macOS core session, input, display, directory, and sandbox daemons.
      "WindowServer",         "hidd",                "opendirectoryd",   "diskarbitrationd",
      "logind",               "loginwindow",         "coreaudiod",       "iconservicesd",
      "launchservicesd",      "coreservicesd",       "secinitd",         "coreauthd",
      "amfid",                "pboard",              "xpcproxy",
  };
  for (std::string_view k : kCore)
    if (base == k) return true;
  return false;
}

namespace {

void shed_under_pressure() {
  static std::atomic<int64_t> last_ns{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  // Claim this second's look only when actually taking it: poll_children runs on every
  // process event, and stamping the time on every call would push the next look out forever
  // exactly while events churn.
  int64_t last = last_ns.load();
  if (now - last < 1000000000LL) return;
  if (!last_ns.compare_exchange_strong(last, now)) return;

  long total_kb = 0, avail_kb = -1;
  if (FILE* f = fopen("/proc/meminfo", "r")) {
    char line[128];
    while (fgets(line, sizeof line, f)) {
      if (sscanf(line, "MemTotal: %ld", &total_kb) == 1) continue;
      if (sscanf(line, "MemAvailable: %ld", &avail_kb) == 1) break;
    }
    fclose(f);
  }
  if (total_kb <= 0 || avail_kb < 0) return;
  long pct = avail_kb * 100 / total_kb;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  g->mem_level = static_cast<int32_t>(pct);
  if (!pressure::shed_processes(loader::is_macos(), pct)) return;
  const bool severe = pct < 6;

  // Tuxintosh: only launchd uses this list. Keep one small process-local
  // snapshot instead of 134 KiB of path buffers in every thread's TLS.
  // Serialize the cooldown table too if two slow sweeps overlap.
  static std::atomic_flag sweeping = ATOMIC_FLAG_INIT;
  if (sweeping.test_and_set(std::memory_order_acquire)) return;
  struct ReleaseSweep {
    ~ReleaseSweep() { sweeping.clear(std::memory_order_release); }
  } release_sweep;
  struct Victim {
    uint64_t birth;
    uint32_t image;
    int32_t pid, host;
    int slot, tier;
  };
  static Victim victims[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs) {
      if (!p.used || p.exited || p.host_pid <= 0 || p.pid == 1) continue;
      const std::string_view gp(p.path);
      int tier;
      if (gp.find(".appex/") != std::string_view::npos)
        tier = 0;  // on-demand extension: shed first, restarted when asked again
      else if (severe && !is_protected_daemon(p.path) &&
               gp.find(".app/") == std::string_view::npos &&
               (gp.starts_with("/usr/libexec/") || gp.starts_with("/System/Library/")))
        tier = 1;  // a non-core system daemon binary, never an app or protected daemon
      else
        continue;
      victims[n++] = {p.start_abstime, p.execs, p.pid, p.host_pid,
                      static_cast<int>(&p - g->procs), tier};
    }
  }
  // A batch a tick, lowest tier first. Shed processes come back (chronod respawns a shed
  // widget extension), so not the same path twice in 20 s: re-killing it each second is churn,
  // not relief. Capacity 512 (> 20 s * 16 severe kills/s = 320), only expired slots reused,
  // and entries are recorded only after a successful kill.
  constexpr int kCooldownCap = 512;
  constexpr int64_t kCooldownNs = 20000000000LL;
  static struct {
    uint64_t hash;
    int64_t at_ns;
  } shed[kCooldownCap];
  const int budget = severe ? 16 : 8;
  int killed = 0;
  for (int tier = 0; tier <= 1 && killed < budget; ++tier) {
    for (int i = 0; i < n && killed < budget; ++i) {
      if (victims[i].tier != tier) continue;
      // Tuxintosh: the snapshot is advisory. A service can exit, exec
      // or be reaped between selection and delivery. Recheck its image
      // under the table lock and use the established host PID binding.
      const auto& selected = victims[i];
      tuxintosh::host_pid::Identity identity;
      char path[sizeof(Proc::path)];
      {
        shm::Hold h(g->lock);
        const Proc& p = g->procs[selected.slot];
        if (!p.used || p.exited || p.pid != selected.pid || p.host_pid != selected.host ||
            p.start_abstime != selected.birth || p.execs != selected.image)
          continue;
        identity = p.host_identity;
        memcpy(path, p.path, sizeof path);
        path[sizeof path - 1] = 0;
      }
      uint64_t vh = 1469598103934665603ull;
      for (const char* s = path; *s; ++s) {
        vh ^= static_cast<uint8_t>(*s);
        vh *= 1099511628211ull;
      }
      if (vh == 0) vh = 1;
      bool recent = false;
      int free_slot = -1;
      for (int j = 0; j < kCooldownCap; ++j) {
        if (shed[j].hash == vh && now - shed[j].at_ns < kCooldownNs) {
          recent = true;
          break;
        }
        if (free_slot < 0 && (shed[j].hash == 0 || now - shed[j].at_ns >= kCooldownNs))
          free_slot = j;
      }
      if (recent) continue;
      const AppEvent victim = app_target(victims[i].pid, victims[i].host, SIGKILL);
      app_log(victim, "send", 4, SIGKILL);
      const int sent_error = tuxintosh::host_pid::send(selected.host, identity, SIGKILL, false);
      app_result(victim, 4, SIGKILL, sent_error);
      if (sent_error) continue;
      ++killed;
      if (free_slot >= 0) {
        shed[free_slot].hash = vh;
        shed[free_slot].at_ns = now;
      }
      logf("ikernel: jetsam: pid %d (%s, host %d) shed at memory level %d (available %ld of %ld kB)",
           selected.pid, path, selected.host, g->mem_level.load(), avail_kb, total_kb);
    }
  }
}

}  // namespace

// A process that is killed (SIGKILL from another guest, from Android, a crash inside the
// kernel) never gets to say so. Its parent finds out here: called from time to time in
// every process that has children, it marks those that have died exited (EVFILT_PROC
// then tells the guest, which reaps them) and ends their tasks. Returns whether this
// process has children that run.
bool poll_children() {
  struct Child { int slot; pid_t host; int32_t pid; };
  static thread_local Child kids[kMaxProcs];
  // The two disjoint sets share the existing buffer, one entry per slot.
  int n = 0, app_begin = kMaxProcs;
  {
    shm::Hold h(g->lock);
    // Tuxintosh: a process can be killed externally before any observer
    // notices its own parent's death. A non-consuming wait identifies the
    // next adopted zombie even if neither process reached on_exit(). A
    // previously reported exit gains a new observer exactly once. Live
    // table entries flow through the regular status and NOTE_EXIT path.
    if (g->subreaper && self().pid == 1) {
      siginfo_t info{};
      if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid > 0) {
        Proc* orphan = by_host_pid(info.si_pid);
        if (orphan && orphan->ppid > 1) {
          orphan->ppid = 1;
          if (orphan->exited) {
            __atomic_store_n(&self().child_exited, 1, __ATOMIC_RELEASE);
            __atomic_fetch_add(&self().child_exits, 1, __ATOMIC_RELEASE);
            shm::wake_all(&g->events);
          }
        }
      }
    }
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (!p.used || p.ppid != self().pid || p.host_pid <= 0) continue;
      if (p.exited) {
        if (app_pending(p)) kids[--app_begin] = {k, p.host_pid, p.pid};
        continue;
      }
      kids[n++] = {k, p.host_pid, p.pid};
    }
  }
  bool running = false;
  for (int i = 0; i < n; ++i) {
    siginfo_t si{};
    // WNOWAIT: the guest's wait4 collects it.
    if (waitid(P_PID, static_cast<id_t>(kids[i].host), &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == 0) {
      running = true;
      continue;
    }
    int task = -1;
    AppEvent observed;
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[kids[i].slot];
      if (!p.used || p.exited || p.pid != kids[i].pid || p.host_pid != kids[i].host) continue;
      // It ended without saying so: by a signal of the host's (the guest's own faults and
      // exits are reported by the process itself).
      logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, kids[i].host,
           si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
      observed = app_terminal(p);
      p.status = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : linux_signal_to_darwin(si.si_status) & 0x7f;
      mark_exited(p);
      __atomic_store_n(&self().child_exited, 1, __ATOMIC_RELEASE);  // Tuxintosh
      __atomic_fetch_add(&self().child_exits, 1, __ATOMIC_RELEASE);  // Tuxintosh
      task = take_task(p);
    }
    const int host_status = si.si_code == CLD_EXITED ? (si.si_status & 255) << 8 :
                            (si.si_status & 127) | (si.si_code == CLD_DUMPED ? 128 : 0);
    app_log(observed, "poll", 0, 0, 0, host_status);
    if (task >= 0) ipc::task_destroy(task, kids[i].pid);
    torch::release_process(static_cast<int32_t>(kids[i].host));
    shm::wake_all(&g->events);
  }
  if (app_begin < kMaxProcs) {
    const int saved = errno;
    for (int i = app_begin; i < kMaxProcs; ++i)
      if (app_observe_ended(kids[i].slot, kids[i].pid, kids[i].host)) running = true;
    errno = saved;
  }
  if (self().pid == 1) shed_under_pressure();
  return running;
}

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  spawn_cwd::Plan files;
  if (a[2]) {
    const auto* desc = reinterpret_cast<const uint64_t*>(a[2]);
    if (int e = files.prepare(desc[3], desc[2])) return trap::Sys::fail(e);
  }
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[1]);
  if (int e = path::resolve(gpath, true, hpath, nullptr, files.base())) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  if (int e = loader::bad_arch(hpath)) return trap::Sys::fail(e);  // Tuxintosh
  // Tuxintosh: a script starts its interpreter (arch/x86_64/script.cpp). The interpreter is
  // a program: XNU does not start a script for a script.
  tuxintosh::ScriptLine script_line;
  const char* script_path = nullptr;
  if (int r = tuxintosh::read_script_line(hpath, &script_line)) {
    if (r != 1) return trap::Sys::fail(r);
    script_path = gpath;
    gpath = script_line.word[0];
    if (int e = path::resolve(gpath, true, hpath, nullptr, files.base())) return trap::Sys::fail(e);
    if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
    if (int e = loader::bad_arch(hpath)) return trap::Sys::fail(e);
    tuxintosh::ScriptLine nested;
    if (tuxintosh::read_script_line(hpath, &nested)) return trap::Sys::fail(8 /*ENOEXEC*/);
  }

  short flags = 0;
  uint64_t pa = 0;
  uint32_t sigdefault = 0;
  uint32_t sigmask = 0;
  int32_t spawn_pgroup = 0;
  uint32_t persona[4] = {};
  bool have_persona = false;
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    const uint64_t* desc = reinterpret_cast<const uint64_t*>(a[2]);
    uint64_t attr = desc[1];
    pa = desc[5];
    if (desc[6] >= 8 && desc[7] && !identity::mac()) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      // On macOS, Seatbelt profiles live as .sb files compiled in user space (secinitd /
      // libsandbox) rather than built-in kernel profiles applied at exec; skipping
      // sandbox_spawnattrs_t lets secinitd + user containermanagerd assign the user's
      // container and apply App Sandbox after exec.
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        const uint8_t* ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              if (cp[0] == '/') {
                uint64_t maxn = slen - 0x50;
                if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
    if (attr) {
      // Darwin _posix_spawnattr: psa_flags (+0), psa_sigdefault (+4), psa_sigmask (+8), psa_pgroup (+12).
      memcpy(&flags, reinterpret_cast<void*>(attr), 2);
      memcpy(&sigdefault, reinterpret_cast<uint8_t*>(attr) + 4, 4);
      memcpy(&sigmask, reinterpret_cast<uint8_t*>(attr) + 8, 4);
      memcpy(&spawn_pgroup, reinterpret_cast<uint8_t*>(attr) + 12, 4);
    }
  }
  bool setexec = flags & 0x40;
  const bool want_setpgroup = (flags & 0x02) && !(flags & 0x400);
  if (want_setpgroup) {
    if (spawn_pgroup < 0) return trap::Sys::fail(d::EINVAL_);
    if (setexec) {
      // XNU ends the process when SETEXEC cannot set the group (tests/abi/spawn_group.c).
      // Check before changing credentials, ports or files, and never enter the new image.
      if (proc::setpgid(0, spawn_pgroup).err) trap::guest_crashed(SIGKILL);
    } else if (spawn_pgroup > 0) {
      shm::Hold h(g->lock);
      int32_t self_sid = self().sid ? self().sid : kProcessGroup;
      bool found = false;
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == spawn_pgroup &&
            (p.sid ? p.sid : kProcessGroup) == self_sid && p.host_pgid > 0) {
          found = true;
          break;
        }
      }
      if (!found) {
        Proc* leader = by_pid(spawn_pgroup);
        if (leader && !leader->exited &&
            (leader->sid ? leader->sid : kProcessGroup) == self_sid && leader->host_pid > 0)
          found = true;
      }
      if (!found) return trap::Sys::fail(d::EPERM_);
    }
  }
  auto argv = copy_args(a[3], script_line, script_path);
  AddedEnvironment added;
  const int nadded = guest_env(gpath, added);
  auto envp = copy_strings(reinterpret_cast<const char* const*>(a[4]), added, nadded);
  if (!argv || !envp) return trap::Sys::fail(d::ENOMEM_);
  if (!spawn_container[0]) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp.get(); *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  if (setexec) {
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (have_persona) {
      shm::Hold h(g->lock);
      adopt_persona(self(), persona);
    }
    if (spawn_sandbox) self().sandboxed = true;
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
    }
  } else {
    if (guest_sigchld_autoreap()) reap_auto_reaped_children();
    shm::Hold h(g->lock);
    pslot = -1;
    // Tuxintosh: do not reserve another child after adoption has run.
    if (self().exited || g->terminal_reboot) return trap::Sys::fail(d::EAGAIN_);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) snprintf(p.container, sizeof p.container, "%s", spawn_container);
    else memcpy(p.container, self().container, sizeof p.container);
    p.responsible = self().responsible;
    // Zero represents the current process. Copying that sentinel directly
    // makes a command spawned by a GUI app look like its own initiator.
    // Preserve real app attribution for direct, same-user system tools.
    // An independent app, service or persona launch keeps its normal rules.
    if (!p.responsible && !have_persona && identity::mac() &&
        self().cred.euid >= 501 && self().cred.euid == self().cred.ruid &&
        strstr(self().path, ".app/Contents/MacOS/")) {
      const char* tool = !strncmp(gpath, "/usr/bin/", 9) ? gpath + 9 :
                         !strncmp(gpath, "/usr/sbin/", 10) ? gpath + 10 : nullptr;
      if (tool && tool[0] && tool[0] != '.' && !strchr(tool, '/'))
        p.responsible = self().pid;
    }
    if (have_persona) adopt_persona(p, persona);
    self().forks++;
    shm::wake_all(&g->events);
    p.task = slot;
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    snprintf(p.path, sizeof p.path, "%s", gpath);
    set_comm(p, gpath);
  }

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(pa) + 4, 4);
    for (int i = 0; i < count && i < 4096; ++i) {  // a job with many services has hundreds (watch ports)
      const uint8_t* act = reinterpret_cast<const uint8_t*>(pa) + 8 + i * 24;
      int type, which;
      uint32_t port;
      memcpy(&type, act, 4);
      memcpy(&port, act + 8, 4);
      memcpy(&which, act + 20, 4);
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 2) {                                             // PSPA_AU_SESSION
        uint64_t asid = 0;
        if (ipc::kobject_of(port, &asid) == mig::Kobj::kAuditSession && asid) {
          shm::Hold h(g->lock);
          g->procs[pslot].asid = static_cast<int32_t>(asid);
        }
      } else if (type == 4) ipc::registered_set(slot, which, port);     // PSPA_REGISTERED_PORTS
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  tuxintosh::host_pid::Identity binding{};  // Tuxintosh
  pid_t host = setexec ? 0 : fork_guest(binding);
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[pslot];
      publish_host(p, pid, host, binding);  // Tuxintosh
    }
    if (want_setpgroup) {
      trap::Sys pr = proc::setpgid(pid, spawn_pgroup);
      if (pr.err) {
        int32_t want_pgid = spawn_pgroup ? spawn_pgroup : pid;
        if (proc::pgid_of(pid) != want_pgid) {
          const AppEvent failed = app_target(pid, host, SIGKILL, true);
          app_log(failed, "send", 6, SIGKILL);
          const int rc = ::kill(host, SIGKILL);
          app_result(failed, 6, SIGKILL, rc == 0 ? 0 : errno);
          int st = 0;
          while (waitpid(host, &st, 0) < 0 && errno == EINTR) {}
          discard_child(pslot, slot, pid, host);
          return pr;
        }
      }
    }
    if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return trap::Sys::ok();
  }

  // Child (or exec in place).
  if (!setexec) {
    const int parent_slot = g_self;
    g_self = pslot;
#ifdef __x86_64__
    tuxintosh::accounting::reset();  // Tuxintosh: never transfer TTY access to the child.
#endif
    bool ended;  // Tuxintosh: raced the last guest reboot
    {
      shm::Hold h(g->lock);
      publish_host(g->procs[pslot], pid, getpid(), binding);  // Tuxintosh
      ended = g->terminal_reboot;
    }
    if (ended) _exit(0);
    ipc::become_task(slot);
    threads::reset_after_fork();
    g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
    kevent::reset_after_fork(true);
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
    guest_signals_on_fork(current_thread());
    trap::necp_reset(trap::NecpReset::Spawn);
    guest_tcp::after_fork(parent_slot);
  }
  if (setexec) {
    // POSIX_SPAWN_SETEXEC replaces this process's image. Stop peer threads before
    // touching descriptors and tear down the same per-image state as execve.
    stay_if_ending();
    threads::kill_others();
    threads::reset_after_fork(false);
  }
  // File actions.
  bool keep[1025] = {};
  if (files.count) {
    for (int i = 0; i < files.count; ++i) {
      const auto& action = files.actions[i];
      const int type = action.type, fd = action.fd;
      // Tuxintosh: a private queue is not a guest descriptor. Ignore such
      // actions before changing keep/close-on-exec state or opening any file.
      // Read a DUP2 destination only once, including for an exec in place.
      const int target = type == 2 ? action.argument() : fd;
      if (type >= 0 && type <= 3 && (tuxintosh::activation::internal(fd) ||
          (type == 2 && tuxintosh::activation::internal(target)))) continue;
      // CHDIR has no fd. FCHDIR consumes a descriptor, but does not inherit it.
      if (target >= 0 && target < 1024 && (type == 0 || type == 2 || type == 3)) keep[target] = true;
      // POSIX_SPAWN_SETEXEC keeps this process's kevent state (no reset_after_fork): the
      // descriptor an action closes or replaces is no longer the socket it held back.
      if (type == 1) {
        if (setexec) kevent::socket_gone(fd);
        trap::net_fd_closed(fd);
      }
      // Tuxintosh: an action replaces or keeps its descriptor, which is then not close-on-exec
      // (cloexec.h). An open of the number itself keeps the flag that it asked for (below).
      if (type >= 0 && type <= 3) tuxintosh::cloexec::note(target, false);
      switch (type) {
        case 0: {  // OPEN
          const int oflag = action.argument();
          uint16_t mode;
          memcpy(&mode, action.data + 4, 2);
          char hp[path::kMax];
          const char* gpth = action.path_arg();
          if (path::resolve(gpth, !(oflag & (d::O_NOFOLLOW_ | d::O_SYMLINK_)), hp) == 0) {
            int lflags = d::open_flags_to_linux(oflag, hp);
            if (path::has_nofollow_prefix(gpth)) lflags |= O_NOFOLLOW;
            int nfd = open(hp, lflags, mode);
            if (nfd == fd) tuxintosh::cloexec::note(fd, oflag & d::O_CLOEXEC_);  // Tuxintosh
            if (nfd >= 0 && nfd != fd) {
              if (dup2(nfd, fd) >= 0) {
                if (setexec) kevent::socket_gone(fd);
                trap::net_fd_closed(fd);
              }
              close(nfd);
            }
          }
          break;
        }
        case 1: close(fd); break;                                      // CLOSE
        case 2: {  // DUP2
          if (dup2(fd, target) >= 0 && fd != target) {
            if (setexec) {
              kevent::socket_gone(target);
              if (int err = kevent::queue_duplicated(fd, target)) {
                close(target);
                trap::net_fd_closed(target);
                return trap::Sys::fail(err);
              }
              kevent::socket_duplicated(fd, target);
            }
            trap::net_fd_closed(target);
            trap::necp_duplicated(fd, target);
          }
          break;
        }
        case 3: { int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC); break; }
        case 5: case 6: {  // CHDIR, FCHDIR
          char dir[path::kMax];
          int e = type == 6 ? spawn_cwd::from_fd(fd, dir) : 0;
          if (!e) e = path::chdir(type == 6 ? dir : action.path_arg());
          if (!e && setexec) path::thread_cwd_clear();
          const char* expected = files.changes.before(i + 1);
          if (!e && (!expected || strcmp(path::cwd(), expected) != 0)) e = d::ENOENT_;
          // An entry may have been removed after validation. Do not start
          // the requested helper in the wrong directory in that case.
          if (e) {
            if (setexec) return trap::Sys::fail(e);
            on_exit(127 << 8);
            _exit(127);
          }
          break;
        }
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  files.release();  // exec_image never unwinds this frame.
  if (flags & 0x4000) {  // CLOEXEC_DEFAULT: descriptors no action named are closed
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd && !tuxintosh::activation::internal(fd)) {  // Tuxintosh
        if (setexec) kevent::socket_gone(fd);
        trap::net_fd_closed(fd);
        close(fd);
      }
  }
  if (flags & 0x400) (void)proc::setsid();  // POSIX_SPAWN_SETSID
  else if (want_setpgroup && !setexec) (void)proc::setpgid(0, spawn_pgroup);  // also set by the parent
  if (flags & 0x04) {  // POSIX_SPAWN_SETSIGDEF: reset specified signals to SIG_DFL
    guest_signals_reset_default(sigdefault);
  }
  if (flags & 0x08) {  // POSIX_SPAWN_SETSIGMASK: apply signal mask
    guest_signals_set_mask(current_thread(), sigmask);
  }
  if (setexec) note_exec();
  // Tuxintosh: an exec in place forgets the work threads of the old image, as execve does.
  // Without this, a request of the new image wakes an idle work thread of the old image, and
  // that thread writes to its stack, which the exec unmapped. xpcproxy has such a thread
  // after it asks xpcroleaccountd for the place of a service with a role account.
  if (setexec) {
    kevent::reset_after_fork(false);
    gpu::reset_after_fork();
    iosurface::reset_after_fork(false);
    iokit::reset_after_fork();
    trap::reset_sync_after_fork();
  }
  trap::necp_reset(trap::NecpReset::Exec);
  enter_image(gpath, std::move(argv), std::move(envp));
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  if (guest_sigchld_autoreap()) reap_auto_reaped_children();
  int32_t pid;
  int slot, pslot = -1;
  {
    shm::Hold h(g->lock);
    // Tuxintosh: do not reserve another child after adoption has run.
    if (self().exited || g->terminal_reboot) return trap::Sys::fail(d::EAGAIN_);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.pgid = self().pgid ? self().pgid : kProcessGroup;
    p.sid = self().sid ? self().sid : kProcessGroup;
    p.host_pgid = self().host_pgid;
    p.cred = self().cred;
    p.persona = self().persona;
    p.asid = self().asid ? self().asid : 100000;
    p.start_abstime = commpage::absolute_time();
    p.sandboxed = self().sandboxed;
    memcpy(p.container, self().container, sizeof p.container);
    p.responsible = self().responsible;
    p.task = slot;
    p.signature = self().signature;  // A plain fork keeps the mapped executable.
    snprintf(p.path, sizeof p.path, "%s", self().path);
    memcpy(p.comm, self().comm, sizeof p.comm);
    self().forks++;
    shm::wake_all(&g->events);
  }
  tuxintosh::host_pid::Identity binding{};  // Tuxintosh
  pid_t host = fork_guest(binding);
  if (host < 0) {
    int e = errno;
    discard_child(pslot, slot, pid, 0);
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    shm::Hold h(g->lock);
    Proc& p = g->procs[pslot];
    publish_host(p, pid, host, binding);  // Tuxintosh
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  const int parent_slot = g_self;
  g_self = pslot;
#ifdef __x86_64__
  tuxintosh::accounting::reset();  // Tuxintosh: never transfer TTY access to the child.
#endif
  bool ended;  // Tuxintosh: raced the last guest reboot
  {
    shm::Hold h(g->lock);
    publish_host(g->procs[pslot], pid, getpid(), binding);  // Tuxintosh
    ended = g->terminal_reboot;
  }
  if (ended) _exit(0);
  ipc::become_task(slot);
  threads::reset_after_fork();
  g_ending.store(0, std::memory_order_relaxed);  // (another thread of the parent's may have begun to end it)
  kevent::reset_after_fork(true);
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
    th->reply_port = 0;
    guest_signals_on_fork(th);
    th->thread_port_key = ipc::kobject_key(th->thread_port, mig::Kobj::kThread);
  }
  trap::necp_reset(trap::NecpReset::Fork);
  guest_tcp::after_fork(parent_slot);
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
  if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
  if (int e = loader::bad_arch(hpath)) return trap::Sys::fail(e);  // Tuxintosh
  // Tuxintosh: a script starts its interpreter (arch/x86_64/script.cpp). The interpreter is
  // a program: XNU does not start a script for a script.
  tuxintosh::ScriptLine script_line;
  const char* script_path = nullptr;
  if (int r = tuxintosh::read_script_line(hpath, &script_line)) {
    if (r != 1) return trap::Sys::fail(r);
    script_path = gpath;
    gpath = script_line.word[0];
    if (int e = path::resolve(gpath, true, hpath)) return trap::Sys::fail(e);
    if (access(hpath, X_OK) != 0) return trap::Sys::fail(d::err(errno));
    if (int e = loader::bad_arch(hpath)) return trap::Sys::fail(e);
    tuxintosh::ScriptLine nested;
    if (tuxintosh::read_script_line(hpath, &nested)) return trap::Sys::fail(8 /*ENOEXEC*/);
  }
  char path_copy[1024];
  snprintf(path_copy, sizeof path_copy, "%s", gpath);
  auto argv = copy_args(a[1], script_line, script_path);
  AddedEnvironment added;
  const int nadded = guest_env(gpath, added);
  auto envp = copy_strings(reinterpret_cast<const char* const*>(a[2]), added, nadded);
  if (!argv || !envp) return trap::Sys::fail(d::ENOMEM_);
  // Other threads of the old image end with it (exec keeps only the calling thread).
  stay_if_ending();
  threads::kill_others();
  threads::reset_after_fork(false);
  kevent::reset_after_fork(false);  // Tuxintosh: exec in place
  gpu::reset_after_fork();
  iosurface::reset_after_fork(false);  // Tuxintosh: exec, unchanged process
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  note_exec();
  trap::necp_reset(trap::NecpReset::Exec);
  enter_image(path_copy, std::move(argv), std::move(envp));
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

bool assumed_identity() { return assumed(); }

int assume_identity(uint32_t uid, uint32_t gid) {
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_assumed_by = self().pid;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() { self().sandboxed = true; }

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->sandboxed;
}

void set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return;
  if (path && path[0]) snprintf(p->container, sizeof p->container, "%s", path);
  else p->container[0] = 0;
}

void issue_container(int32_t pid, const char* path) {
  if (pid <= 0 || path[0] != '/' || strlen(path) >= sizeof(Proc::pending_container)) return;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (p) snprintf(p->pending_container, sizeof p->pending_container, "%s", path);
}

void consume_container(const char* path) {
  shm::Hold h(g->lock);
  Proc& p = self();
  if (!p.pending_container[0] || strcmp(path, p.pending_container)) return;
  snprintf(p.container, sizeof p.container, "%s", p.pending_container);
  p.pending_container[0] = 0;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || !p->container[0]) return false;
  snprintf(out, cap, "%s", p->container);
  return true;
}

// Tuxintosh: the responsible process of a process is the one that the system holds
// accountable for it (an application, for its XPC services). A process is its own
// responsible process until one is set, and its children inherit it.
bool set_responsible(int32_t pid, int32_t responsible) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return false;
  if (responsible && responsible != p->pid && !by_pid(responsible)) return false;
  p->responsible = responsible == p->pid ? 0 : responsible;
  return true;
}

int32_t responsible_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return 0;
  Proc* r = p->responsible ? by_pid(p->responsible) : nullptr;
  return r && !r->exited ? r->pid : p->pid;
}

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return kNoPersona;
  if (p->persona == kNoPersona && identity::watch()) return kSystemPersona;
  return p->persona;
}

int32_t asid() {
  int32_t v = self().asid;
  return v ? v : 100000;
}

void set_asid(int32_t id) {
  shm::Hold h(g->lock);
  self().asid = id ? id : 100000;
}

int32_t asid_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && p->asid) ? p->asid : 100000;
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

// Tuxintosh: fork and posix_spawn reserve a monotonically increasing PID
// under this lock before the host fork. A newly born child may have the
// only remaining mapping of a backing file by the time its parent is read.
// Never wait for the child here or hold the process lock over /proc reads.
int map_scan_pids(int32_t (&out)[kMaxProcs], int32_t& next) {
  if (!g) return -1;
  shm::Hold h(g->lock);
  if (g->next_pid <= 0 || g->next_pid < next) return -1;
  int n = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited) continue;
    if (p.host_pid <= 0 || p.pid <= 0 || p.pid >= g->next_pid) return -1;
    if (p.pid < next) continue;
    out[n++] = p.host_pid;
  }
  next = g->next_pid;
  return n;
}

int guest_pids(int32_t (&out)[kMaxProcs]) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0) out[n++] = p.pid;
  return n;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->host_pid : -1;
}

void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets) {
  if (!g) return;
  auto& t = g->transfers;
  if (loopback) {
    (send ? t.lo_sent : t.lo_received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.lo_packets_out : t.lo_packets_in).fetch_add(packets, std::memory_order_relaxed);
  } else {
    (send ? t.sent : t.received).fetch_add(bytes, std::memory_order_relaxed);
    (send ? t.packets_out : t.packets_in).fetch_add(packets, std::memory_order_relaxed);
  }
  Proc& p = self();
  if (tcp) {
    __atomic_fetch_add(send ? &p.tcp_tx_bytes : &p.tcp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.tcp_tx_packets : &p.tcp_rx_packets, packets, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(send ? &p.udp_tx_bytes : &p.udp_rx_bytes, bytes, __ATOMIC_RELAXED);
    __atomic_fetch_add(send ? &p.udp_tx_packets : &p.udp_rx_packets, packets, __ATOMIC_RELAXED);
  }
}

int snapshot_net(NetSnapshot* out, int max_out) {
  if (!g || max_out <= 0) return 0;
  shm::Hold h(g->lock);
  int n = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.host_pid <= 0) continue;
    uint64_t trxb = __atomic_load_n(&p.tcp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t ttxb = __atomic_load_n(&p.tcp_tx_bytes, __ATOMIC_RELAXED);
    uint64_t urxb = __atomic_load_n(&p.udp_rx_bytes, __ATOMIC_RELAXED);
    uint64_t utxb = __atomic_load_n(&p.udp_tx_bytes, __ATOMIC_RELAXED);
    if (!(trxb | ttxb | urxb | utxb)) continue;
    if (n >= max_out) break;
    auto& s = out[n++];
    s.pid = p.pid;
    s.uid = p.cred.euid;
    memcpy(s.comm, p.comm, sizeof s.comm);
    s.tcp_rx_bytes = trxb;
    s.tcp_tx_bytes = ttxb;
    s.tcp_rx_packets = __atomic_load_n(&p.tcp_rx_packets, __ATOMIC_RELAXED);
    s.tcp_tx_packets = __atomic_load_n(&p.tcp_tx_packets, __ATOMIC_RELAXED);
    s.udp_rx_bytes = urxb;
    s.udp_tx_bytes = utxb;
    s.udp_rx_packets = __atomic_load_n(&p.udp_rx_packets, __ATOMIC_RELAXED);
    s.udp_tx_packets = __atomic_load_n(&p.udp_tx_packets, __ATOMIC_RELAXED);
  }
  return n;
}

uint64_t start_abstime_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return (p && !p->exited) ? p->start_abstime : 0;
}

trap::Sys setsid() {
  pid_t r = ::setsid();
  if (r < 0) {
    // Allow best-effort fallback only when the first guest process (pid 1) inherited host
    // process-group leadership from its launcher; real forked children get POSIX EPERM if
    // already a process group leader.
    shm::Hold h(g->lock);
    if (self().pid != 1 && self().pgid == self().pid) return trap::Sys::fail(d::EPERM_);
    self().sid = self().pid;
    self().pgid = self().pid;
    self().host_pgid = static_cast<int32_t>(::getpgrp());
    return trap::Sys::ok(static_cast<uint64_t>(self().pid));
  }
  shm::Hold h(g->lock);
  self().sid = self().pid;
  self().pgid = self().pid;
  self().host_pgid = static_cast<int32_t>(r);
  return trap::Sys::ok(static_cast<uint64_t>(self().pid));
}

trap::Sys getsid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->sid ? p->sid : kProcessGroup));
}

trap::Sys setpgid(int32_t gpid, int32_t gpgid) {
  if (gpid < 0 || gpgid < 0) return trap::Sys::fail(d::EINVAL_);
  int32_t target_gpid = gpid ? gpid : self().pid;
  int32_t target_gpgid = gpgid ? gpgid : target_gpid;
  pid_t target_hpid = -1;
  pid_t target_hpgid = -1;
  {
    shm::Hold h(g->lock);
    Proc* target = by_pid(target_gpid);
    if (!target || target->exited) return trap::Sys::fail(d::ESRCH_);
    // The first guest process can lead a session without leading its host's.
    if (target->sid == target->pid) return trap::Sys::fail(d::EPERM_);
    target_hpid = target->host_pid;
    if (target_gpgid == target_gpid) {
      target_hpgid = target->host_pid;
    } else {
      for (const auto& p : g->procs) {
        if (p.used && !p.exited && p.pgid == target_gpgid && p.sid == target->sid && p.host_pgid > 0) {
          target_hpgid = p.host_pgid;
          break;
        }
      }
      if (target_hpgid <= 0) {
        Proc* leader = by_pid(target_gpgid);
        if (leader && !leader->exited && leader->sid == target->sid && leader->host_pid > 0)
          target_hpgid = leader->host_pid;
      }
      if (target_hpgid <= 0) return trap::Sys::fail(d::EPERM_);
    }
  }
  if (::setpgid(target_hpid, target_hpgid) != 0) return trap::Sys::fail(d::err(errno));
  shm::Hold h(g->lock);
  if (Proc* target = by_pid(target_gpid)) {
    target->pgid = target_gpgid;
    target->host_pgid = static_cast<int32_t>(target_hpgid);
  }
  return trap::Sys::ok();
}

trap::Sys getpgid(int32_t gpid) {
  if (gpid < 0) return trap::Sys::fail(d::EINVAL_);
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  if (!p || p->exited) return trap::Sys::fail(d::ESRCH_);
  return trap::Sys::ok(static_cast<uint64_t>(p->pgid ? p->pgid : kProcessGroup));
}

int32_t pgid_of(int32_t gpid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(gpid ? gpid : self().pid);
  return (p && p->pgid) ? p->pgid : kProcessGroup;
}

int32_t host_pgid_of_guest(int32_t guest_pgid) {
  if (guest_pgid <= 0) return -1;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.pgid == guest_pgid && p.host_pgid > 0) return p.host_pgid;
  Proc* leader = by_pid(guest_pgid);
  if (leader && !leader->exited && leader->host_pid > 0) return leader->host_pid;
  return -1;
}

int32_t guest_pgid_of_host(int32_t host_pgid) {
  if (host_pgid <= 0) return kProcessGroup;
  shm::Hold h(g->lock);
  for (const auto& p : g->procs)
    if (p.used && !p.exited && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  for (const auto& p : g->procs)
    if (p.used && p.host_pgid == host_pgid && p.pgid > 0) return p.pgid;
  if (Proc* leader = by_host_pid(host_pgid)) return leader->pgid ? leader->pgid : leader->pid;
  return kProcessGroup;
}

int32_t guest_pid_of(int32_t host_pid) {
  shm::Hold h(g->lock);
  Proc* p = by_host_pid(host_pid);
  return p ? p->pid : -1;
}

// Tuxintosh: only a live process in this guest with the same pidfs
// identity as the socket peer may supply a local peer PID or credentials.
int32_t local_peer_pid(int32_t host_pid, uint64_t device, uint64_t inode, Cred* peer_cred) {
  if (host_pid <= 0 || !inode || tuxintosh::host_pid::mode != tuxintosh::host_pid::Mode::Verified)
    return -1;
  shm::Hold h(g->lock);
  Proc* p = by_host_pid(host_pid);
  if (!p || p->exited || p->host_identity.error || p->host_identity.device != device ||
      p->host_identity.inode != inode) return -1;
  if (peer_cred) *peer_cred = p->cred;
  return p->pid;
}

int32_t guest_pid_of_signal_safe(int32_t host_pid) {
  if (!g || host_pid <= 0) return -1;
  for (int i = 0; i < kMaxProcs; ++i) {
    if (!__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE)) continue;
    if (__atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid) {
      int32_t pid = __atomic_load_n(&g->procs[i].pid, __ATOMIC_RELAXED);
      if (__atomic_load_n(&g->procs[i].used, __ATOMIC_ACQUIRE) &&
          __atomic_load_n(&g->procs[i].host_pid, __ATOMIC_RELAXED) == host_pid)
        return pid;
    }
  }
  return -1;
}

// Tuxintosh: how many children of this process ended so far.
uint32_t child_exit_count() { return g ? __atomic_load_n(&self().child_exits, __ATOMIC_ACQUIRE) : 0; }

bool take_child_exited() {
  return g && __atomic_exchange_n(&self().child_exited, 0, __ATOMIC_ACQ_REL) != 0;
}

void reap_auto_reaped_children() {
  int st = 0;
  for (;;) {
    pid_t r = waitpid(-1, &st, WNOHANG);
    if (r <= 0) break;
    int32_t out_pid = 0;
    int reap_task = -1, surface_task = -1;  // Tuxintosh
    AppEvent observed;
    {
      shm::Hold h(g->lock);
      Proc* p = by_host_pid(r);
      if (p) {
        out_pid = p->pid;
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
          observed = app_terminal(*p);
          record_reap(*p, st);  // Tuxintosh: retain the result for existing watchers.
          surface_task = p->task;
          reap_task = take_task(*p);
        }
      }
    }
    app_log(observed, "autoreap", 0, 0, 0, st);
    if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);
    // Tuxintosh: ordinary exit already retired IPC. This is the first point
    // where no thread of the old image can still be initializing a surface.
    if (surface_task >= 0) iosurface::task_gone(surface_task, out_pid);
    if (WIFEXITED(st) || WIFSIGNALED(st)) {
      if (surface_task >= 0) iosurface::after_wait(out_pid);  // Tuxintosh
      torch::release_process(static_cast<int32_t>(r));
    }
  }
}

// Tuxintosh: PID 1 has already issued its terminal reboot syscall. This
// never runs for a window-close request, a pending save or an IOPM latch.
// No process group, raw host numeric signal, command or user input here.
void finish_reboot() {
  namespace hp = tuxintosh::host_pid;
  if (!g || !g->subreaper || g_self != 0 || self().pid != 1 ||
      self().host_pid != getpid() || self().cred.euid || self().cred.ruid ||
      strcmp(g_exe_path, "/sbin/launchd") || hp::mode != hp::Mode::Verified) return;
  {
    shm::Hold h(g->lock);
    if (g->terminal_reboot) return;
    g->terminal_reboot = true;
  }
  app_exit_phase(6);
  // Enumerate only this kernel's children, by the identity captured
  // at their creation. A descendant must first be adopted by PID 1.
  struct Target { int32_t pid; pid_t host; hp::Identity identity; };
  static thread_local Target candidates[kMaxProcs];
  static thread_local int32_t contacted[2][kMaxProcs];
  unsigned messages[2]{}, errors = 0, unresolved = 0;
  const auto start = std::chrono::steady_clock::now();
  bool drained = false;
  for (int pass = 0; pass < 151; ++pass) {
    const auto elapsed = std::chrono::steady_clock::now() - start;
    // Only after the terminal guest reboot has committed. Give outstanding
    // helpers two seconds before ending those that ignored termination.
    const int hard = elapsed >= std::chrono::seconds(2) ? 1 : 0;
    reap_auto_reaped_children();
    siginfo_t info{};
    if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD) {
      drained = true;
      break;
    }
    int count = 0;
    unresolved = 0;
    {
      shm::Hold h(g->lock);
      for (int i = 1; i < kMaxProcs; ++i) {
        const Proc& p = g->procs[i];
        if (!p.used || p.exited || p.pid <= 1 || contacted[hard][i] == p.pid) continue;
        if (p.host_pid <= 1 || p.host_pid == getpid() || p.host_identity.error ||
            !p.host_identity.inode) {
          ++unresolved;
          continue;
        }
        candidates[count++] = {p.pid, p.host_pid, p.host_identity};
      }
    }
    for (int i = 0; i < count; ++i) {
      const auto& t = candidates[i];
      const int sig = hard ? SIGKILL : SIGTERM;
      const AppEvent last = app_target(t.pid, t.host, sig);
      app_log(last, "send", 3, sig);
      const int rc = hp::end_child(t.host, t.identity, sig);
      app_result(last, 3, sig, rc);
      if (rc == ECHILD) continue;  // Still has another parent. Retry after adoption.
      if (!rc) ++messages[hard];
      else if (rc != ESRCH) ++errors;
      shm::Hold h(g->lock);
      if (Proc* p = by_pid(t.pid)) contacted[hard][p - g->procs] = t.pid;
    }
    if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(3)) break;
    usleep(20000);
  }
  logf("ikernel: terminal guest cleanup term=%u kill=%u errors=%u unresolved=%u drained=%d",
       messages[0], messages[1], errors, unresolved, drained);
  service_boundary("end");
}

// Resolve a guest child before either wait syscall. Never pass a guest PID
// directly to Linux. A group may have only an unreaped zombie remaining.
static bool child_host_pid(int32_t gpid, pid_t& hpid) {
  // Tuxintosh: SIGKILL can orphan this process before any observer
  // collects its old parent. Establish adoption without reaping either.
  bool check_adoption = false;
  tuxintosh::host_pid::Identity expected{};
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    // A reserved fork slot must never become Linux waitpid(0).
    if (!p || p->host_pid <= 0) return false;
    hpid = p->host_pid;
    if (p->ppid != self().pid) {
      if (self().pid != 1 || !g->subreaper || p->ppid <= 1)
        return false;
      check_adoption = true;
      expected = p->host_identity;
    }
  }
  if (check_adoption) {
    namespace hp = tuxintosh::host_pid;
    if (hp::mode != hp::Mode::Verified || expected.error || !expected.inode)
      return false;
    // record(..., true) checks WNOWAIT on the very same process handle.
    // No process-table lock spans the temporary pidfd or its fork guard.
    const auto observed = hp::record(hpid, true);
    if (observed.error || expected.inode != observed.inode || expected.device != observed.device)
      return false;
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || p->host_pid != hpid || p->host_identity.inode != observed.inode ||
        p->host_identity.device != observed.device) return false;
    p->ppid = 1;
  }
  return true;
}

// A terminal event collected by wait4 or waitid has the same resource
// lifetime. A WNOWAIT observation must never reach this function.
static int32_t collect_wait(pid_t r, int st, const char* source, uint32_t* uid = nullptr) {
  int32_t out_pid = 0;
  int reap_task = -1, surface_task = -1;  // Tuxintosh
  AppEvent observed;
  {
    shm::Hold h(g->lock);
    Proc* p = by_host_pid(r);
    if (p) {
      out_pid = p->pid;
      if (uid) *uid = p->cred.ruid;
      if (WIFEXITED(st) || WIFSIGNALED(st)) {
        observed = app_terminal(*p);
        record_reap(*p, st);  // Tuxintosh: retain the result for existing watchers.
        surface_task = p->task;
        reap_task = take_task(*p);
      }
    }
  }
  app_log(observed, source, 0, 0, 0, st);
  if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);
  // Tuxintosh: ordinary exit already retired IPC. This is the first point
  // where no thread of the old image can still be initializing a surface.
  if (surface_task >= 0) iosurface::task_gone(surface_task, out_pid);  // when the child could not (killed)
  if (WIFEXITED(st) || WIFSIGNALED(st)) {
    if (surface_task >= 0) iosurface::after_wait(out_pid);  // Tuxintosh
    torch::release_process(static_cast<int32_t>(r));
  }
  return out_pid;
}

// Darwin waitid(idtype, id, siginfo*, options). Forward only translated
// selectors and event flags. Linux siginfo_t has a different layout and
// contains a host PID and UID, neither of which belongs in the guest.
trap::Sys wait_for_event(trap::Ctx& c, const uint64_t* a) {
  using trap::Sys;
  constexpr int nohang = 1, exited = 4, stopped = 8, continued = 16, nowait = 32;
  constexpr int events = exited | stopped | continued;
  const int kind = static_cast<int>(a[0]), id = static_cast<int>(a[1]), flags = static_cast<int>(a[3]);
  if (!(flags & events) || (flags & ~(nohang | nowait | events))) return Sys::fail(d::EINVAL_);
  struct Info {
    int32_t signo, error, code, pid;
    uint32_t uid;
    int32_t status;
    uint64_t reserved[10];
  } result{};
  static_assert(sizeof(Info) == 104);
  if (!vm::range_in_guest(a[2], sizeof result)) return Sys::fail(d::EFAULT_);

  const bool autoreap = guest_sigchld_autoreap();
  if (autoreap) reap_auto_reaped_children();
  idtype_t type = P_ALL;
  pid_t target = 0;
  if (kind == 1) {  // P_PID
    if (id <= 0) return Sys::fail(d::EINVAL_);
    if (!child_host_pid(id, target)) return Sys::fail(d::ECHILD_);
    type = P_PID;
  } else if (kind == 2) {  // P_PGID
    if (id < 0) return Sys::fail(d::EINVAL_);
    shm::Hold h(g->lock);
    const int group = id ? id : self().pgid;
    for (const auto& p : g->procs) {
      if (p.used && p.ppid == self().pid && p.pgid == group && p.host_pgid > 0) {
        target = p.host_pgid;
        break;
      }
    }
    if (!target) return Sys::fail(d::ECHILD_);
    type = P_PGID;
  } else if (kind != 0) {
    return Sys::fail(d::EINVAL_);
  }

  const int options = ((flags & nohang) ? WNOHANG : 0) | ((flags & nowait) ? WNOWAIT : 0) |
                      ((flags & exited) ? WEXITED : 0) | ((flags & stopped) ? WSTOPPED : 0) |
                      ((flags & continued) ? WCONTINUED : 0);
  for (;;) {
    siginfo_t info{};
    if (::waitid(type, static_cast<id_t>(target), &info, options) < 0) {
      const int error = errno;
      if (error == EINTR && !retiring_on_exec() && !guest_signal_has_pending(c.th)) continue;
      return Sys::fail(d::err(error));
    }
    if (!info.si_pid) break;  // WNOHANG with live children. Return a zeroed record.
    int status = info.si_status;
    int st = 0;
    bool terminal = true;
    switch (info.si_code) {
      case CLD_EXITED: result.code = 1; st = (status & 255) << 8; break;
      case CLD_KILLED: result.code = 2; st = status & 127; break;
      case CLD_DUMPED: result.code = 3; st = (status & 127) | 128; break;
      case CLD_TRAPPED: result.code = 4; terminal = false; break;
      case CLD_STOPPED: result.code = 5; terminal = false; break;
      case CLD_CONTINUED: result.code = 6; terminal = false; break;
      default: return Sys::fail(d::EINVAL_);
    }
    if (terminal && !(flags & nowait)) {
      result.pid = collect_wait(info.si_pid, st, "waitid", &result.uid);
    } else {
      shm::Hold h(g->lock);
      Proc* child = by_host_pid(info.si_pid);
      if (!child) return Sys::fail(d::ECHILD_);
      result.pid = child->pid;
      result.uid = child->cred.ruid;
    }
    if (terminal && autoreap) {
      if (flags & nowait) reap_auto_reaped_children();
      result = {};
      continue;
    }
    if (!result.pid) return Sys::fail(d::ECHILD_);
    result.signo = 20;  // Darwin SIGCHLD
    result.status = info.si_code == CLD_EXITED ? status : linux_signal_to_darwin(status);
    break;
  }
  return trap::copy_out(a[2], &result, sizeof result) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  if (a[1] && !vm::range_in_guest(a[1], 4)) return trap::Sys::fail(d::EFAULT_);
  if (a[3] && !vm::range_in_guest(a[3], 144)) return trap::Sys::fail(d::EFAULT_);
  const bool autoreap = guest_sigchld_autoreap();
  if (autoreap) reap_auto_reaped_children();
  int32_t gpid = static_cast<int32_t>(a[0]);
  pid_t hpid = -1;
  if (gpid > 0) {
    if (!child_host_pid(gpid, hpid)) return trap::Sys::fail(d::ECHILD_);
  } else if (gpid == 0 || gpid < -1) {
    const int32_t group = gpid == 0 ? self().pgid : -gpid;
    bool found = false;
    shm::Hold h(g->lock);
    for (const auto& p : g->procs) {
      if (p.used && p.ppid == self().pid && p.pgid == group && p.host_pgid > 0) {
        hpid = -p.host_pgid;
        found = true;
        break;
      }
    }
    if (!found) return trap::Sys::fail(d::ECHILD_);
  }
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  for (;;) {
    int st = 0;
    pid_t r;
    do {
      r = waitpid(hpid, &st, options);
      if (r < 0 && errno == EINTR && (retiring_on_exec() || guest_signal_has_pending(c.th)))
        return trap::Sys::fail(d::EINTR_);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return trap::Sys::fail(d::err(errno));
    if (r == 0) return trap::Sys::ok(0);
    int32_t out_pid = collect_wait(r, st, "wait4");
    if (autoreap && (WIFEXITED(st) || WIFSIGNALED(st))) continue;
    int dst = wait_status_to_darwin(st);
    static const uint8_t zero_rusage[144] = {};
    if ((a[1] && !trap::copy_out(a[1], &dst, 4)) ||
        (a[3] && !trap::copy_out(a[3], zero_rusage, sizeof zero_rusage)))
      return trap::Sys::fail(d::EFAULT_);
    return trap::Sys::ok(static_cast<uint64_t>(out_pid));
  }
}

// Tuxintosh: keep activity and termination under the same lock. Deliver after
// unlocking, using the monotonic guest pid, never a cached slot or a process group.
trap::Sys process_activity(trap::Ctx& c, int32_t pid, int operation, uint32_t flags, bool terminate, int route) {
  if (pid <= 0) return trap::Sys::fail(terminate ? d::EINVAL_ : d::ESRCH_);
  Activity::Result decision{};
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(pid);
    if (!p || (p->exited && (terminate || operation != Activity::Get)))
      return trap::Sys::fail(d::ESRCH_);
    const bool own = self().pid == pid;
    const Cred caller = cred();
    const bool superuser = caller.euid == 0;
    const bool can_signal = own || superuser ||
        caller.ruid == p->cred.ruid || caller.euid == p->cred.ruid ||
        caller.ruid == p->cred.svuid || caller.euid == p->cred.svuid;
    if (terminate) {
      if (own || pid == 1 || !can_signal) return trap::Sys::fail(d::EPERM_);
      if (p->host_pid <= 0) return trap::Sys::fail(d::ESRCH_);
      // A spawn/task hold is not XNU memorystatus suspension. Until the
      // latter is supported, give a busy service a chance to finish its work.
      decision = p->activity.terminate(false);
    } else {
      if (operation == Activity::Enroll) {
        if (!own && !superuser && self().pid != p->ppid) return trap::Sys::fail(d::EPERM_);
      } else if (operation != Activity::Get && !can_signal) {
        return trap::Sys::fail(d::EPERM_);
      }
      if (pid == 1 && !own && operation != Activity::Get) return trap::Sys::fail(d::EPERM_);
      decision = p->activity.control(operation, flags, own);
    }
  }
  if (decision.error) return trap::Sys::fail(decision.error);
  if (decision.signal) {
    const uint64_t args[] = {static_cast<uint64_t>(pid), static_cast<uint64_t>(decision.signal), 0};
    const auto sent = kill(c, args, route);
    if (sent.err) return sent;
  }
  return trap::Sys::ok(decision.value);
}

// Tuxintosh: one observation budget for a direct KILL, including any
// overlap with a child's own request and the original post-send watcher.
constexpr uint64_t kKillBudgetNs = 100000000;
struct ChildKill {
  int32_t pid;
  pid_t host;
  uint64_t born;
  uint32_t image;
  uint64_t token;
  tuxintosh::host_pid::Identity identity;
};
enum class KillPlan { Send, Ended, Gone };

// A request marker authorizes a bounded wait, never an exit inference.
// Only a verified native terminal status or the original guest zombie
// rule can make a second send unnecessary. Never consume a child's status.
KillPlan join_child_kill(ChildKill child, uint64_t deadline, int route, AppEvent& send) {
  enum Reason { Terminal = 1, Announced, Unavailable, Returned, Interrupted, Timeout, Busy };
  unsigned waits = 0;
  bool kicked = false, interrupted = false, timeout = false;
  for (;;) {
    // Snapshot before observing the child. A concurrent notification then
    // either changes the observation or makes the wait return immediately.
    const uint32_t seq = g->events.load(std::memory_order_acquire);
    siginfo_t si{};
    const bool known = read_verified_child(child.host, child.identity, si, false);
    uint32_t index = 0, after = 0, epoch = 0, phase = 0;
    uint64_t at = 0;
    int32_t source = 0;
    int reason = 0;
    {
      shm::Hold h(g->lock);
      const Proc* p = by_pid(child.pid);
      if (!p || p->host_pid != child.host || p->start_abstime != child.born ||
          p->host_identity.error || p->host_identity.inode != child.identity.inode ||
          p->host_identity.device != child.identity.device) return KillPlan::Gone;
      const bool same = p->execs == child.image && p->ppid == self().pid;
      // A self request may have started during the first pidfd query.
      // Reserve any actual send in this same critical section. Never log
      // an attempt on behalf of a recycled entry or the previous image.
      if (same && !child.token) child.token = p->self_kill;
      if (same && known && si.si_pid == child.host && p->self_kill == child.token)
        reason = Terminal;
      else if (p->exited) reason = Announced;
      else if (!same || !child.token || p->self_kill != child.token) reason = Returned;
      else if (!known) reason = Unavailable;
      else if (interrupted) reason = Interrupted;
      else if (timeout || app_now() >= deadline) reason = Timeout;
      else if (waits >= 64) reason = Busy;  // bounded even in a process event storm
      if (reason) {
        if (same && g->service_trace && (child.token || reason == Terminal)) {
          index = ++g->join_serial;
          after = g->service_serial;
          epoch = g->app_epoch;
          phase = g->app_phase;
          at = app_now();
          source = self().pid;
        }
        if (reason != Terminal && reason != Announced) send = app_event(p, !p->app_role);
      }
    }
    if (reason) {
      if (index && index <= 2048) {
        const int saved = errno;
        logf("ikernel: kill_join_v1 index=%u after=%u ns=%llu epoch=%u phase=%u source=%d "
             "target=%d born=%llu image=%u route=%d token=%llu reason=%d waits=%u "
             "host_signal=%d exitcode=%d",
             index, after, (unsigned long long)at, epoch, phase, source, child.pid,
             (unsigned long long)child.born, child.image, route, (unsigned long long)child.token,
             reason, waits, reason == Terminal && si.si_code != CLD_EXITED ? si.si_status : 0,
             reason == Terminal && si.si_code == CLD_EXITED ? si.si_status : -1);
        errno = saved;
      } else if (index == 2049) logf("ikernel: kill_join_v1 overflow");
      return reason == Terminal || reason == Announced ? KillPlan::Ended : KillPlan::Send;
    }
    // Kick the existing process watcher once. Never sleep with a shared
    // lock, temporary pidfd or fork guard. Check once more after timeout.
    if (!kicked) {
      shm::wake_all(&g->events);
      kicked = true;
      continue;
    }
    const uint64_t now = app_now();
    if (now >= deadline) { timeout = true; continue; }
    ++waits;
    timeout = !shm::wait(&g->events, seq, static_cast<int64_t>(deadline - now), &interrupted);
  }
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a, int route) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  int sig = darwin_signal_to_linux(static_cast<int>(a[1]));
  if (gpid == -1) {
    ILOG(kMissing, "kill to all processes (-1)");
    return trap::Sys::ok();
  }
  if (gpid <= 0) {
    // Signal a guest process group: gpid == 0 targets self's group; gpid < -1 targets -gpid.
    // Deliver individually to live guest host_pids in the group so host processes are never hit.
    int32_t target_gpgid = (gpid == 0) ? self().pgid : -gpid;
    // Tuxintosh: retain the slot and guest PID. The Linux PID alone
    // can refer to an unrelated process by the time we send the signal.
    int slots[kMaxProcs];
    int32_t guest_targets[kMaxProcs];
    int ntargets = 0;
    int zombies = 0;  // Tuxintosh: see below
    {
      shm::Hold h(g->lock);
      for (auto& p : g->procs) {
        if (!p.used || p.pgid != target_gpgid || p.host_pid <= 0) continue;
        // Tuxintosh: a process that ended and that its parent has not collected yet is still in
        // its group, as on XNU: the signal reaches nobody, and the call succeeds. launchd_sim
        // asserts this when it ends a job at shutdown, and xcrun simctl shutdown did not return.
        if (p.exited) {
          ++zombies;
          continue;
        }
        if (sig == SIGCONT && p.suspend_count > 0) {
          __atomic_store_n(&p.suspend_count, 0, __ATOMIC_RELEASE);
          shm::wake_all(&p.suspend_seq);
        }
        guest_targets[ntargets] = p.pid;
        slots[ntargets++] = static_cast<int>(&p - g->procs);
      }
    }
    if (ntargets == 0) return zombies ? trap::Sys::ok() : trap::Sys::fail(d::ESRCH_);
    if (sig == 0) return trap::Sys::ok();
    int sent = 0;
    int last_err = 0;
    for (int i = 0; i < ntargets; ++i) {
      const int32_t pid = guest_targets[i];
      pid_t host;
      tuxintosh::host_pid::Identity identity;
      {
        shm::Hold h(g->lock);
        const Proc& p = g->procs[slots[i]];
        if (!p.used || p.pid != pid || p.host_pid <= 0) {
          if (!last_err) last_err = ESRCH;
          continue;
        }
        if (p.exited) {
          ++zombies;
          continue;
        }
        host = p.host_pid;
        identity = p.host_identity;
      }
      const AppEvent group = app_target(pid, host, sig);
      app_log(group, "send", 2, sig);
      const int failure = tuxintosh::host_pid::send(host, identity, sig, pid == self().pid);
      app_result(group, 2, sig, failure);
      if (!failure) ++sent;
      else if (!last_err || failure != ESRCH) last_err = failure;
    }
    // A zombie counted at the group lookup still satisfies the request
    // if all remaining members vanished. Preserve other delivery errors.
    if (!sent && last_err && !(zombies && last_err == ESRCH))
      return trap::Sys::fail(d::err(last_err));
    return trap::Sys::ok();
  }
  pid_t hpid;
  tuxintosh::host_pid::Identity identity{};  // Tuxintosh
  const uint64_t deadline = sig == SIGKILL ? app_now() + kKillBudgetNs : 0;
  ChildKill child{};
  uint64_t ticket = 0;
  AppEvent direct{};
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p) return trap::Sys::fail(d::ESRCH_);
    if (p->exited) return trap::Sys::ok();  // Tuxintosh: a zombie, as in the group case above
    hpid = p->host_pid;
    // Tuxintosh: zero belongs to a child whose host fork is still pending.
    // Passing zero to Linux kill would instead signal the caller's entire group.
    if (hpid <= 0) return trap::Sys::fail(d::ESRCH_);
    identity = p->host_identity;
    if (sig == SIGKILL && gpid > 1 && hpid > 1 && p->start_abstime &&
        tuxintosh::host_pid::mode == tuxintosh::host_pid::Mode::Verified &&
        !identity.error && identity.inode) {
      if (p == &self() && hpid == getpid()) {
        // Record the attempt and marker atomically, without depending on tracing.
        ticket = p->self_kill = ++g->kill_serial;
        direct = app_event(p, !p->app_role);
      } else if (p->ppid == self().pid && hpid != getpid()) {
        child = {gpid, hpid, p->start_abstime, p->execs, p->self_kill, identity};
      }
    }
  }
  // Tuxintosh: a numeric PID can be reused after the table lookup.
  if (child.pid) {
    const auto plan = join_child_kill(child, deadline, route, direct);
    if (plan == KillPlan::Gone) return trap::Sys::fail(d::ESRCH_);
    if (plan == KillPlan::Ended) {
      shm::wake_all(&g->events);
      return trap::Sys::ok();
    }
  } else if (!ticket) direct = app_target(gpid, hpid, sig);
  app_log(direct, "send", route, sig);
  const int sent_error = tuxintosh::host_pid::send(hpid, identity, sig, gpid == self().pid);
  if (ticket) {
    {
      shm::Hold h(g->lock);
      Proc* p = by_pid(gpid);
      if (p && p == &self() && p->self_kill == ticket) p->self_kill = 0;
    }
    shm::wake_all(&g->events);  // even an interrupted or failed request can return
  }
  app_result(direct, route, sig, sent_error);
  if (sent_error) return trap::Sys::fail(d::err(sent_error));
  if (sig == SIGCONT) {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (p && !p->exited && p->host_pid == hpid && p->suspend_count > 0) {
      __atomic_store_n(&p->suspend_count, 0, __ATOMIC_RELEASE);
      shm::wake_all(&p->suspend_seq);
    }
  }
  if (sig == SIGKILL) {
    // Its parent looks for dead children when the process events change: tell it once
    // the process is gone (a moment; not waited for longer).
    for (int i = 0; i < 50; ++i) {
      char path[40], buf[128];
      snprintf(path, sizeof path, "/proc/%d/stat", hpid);
      int fd = open(path, O_RDONLY | O_CLOEXEC);
      if (fd < 0) break;
      ssize_t n = read(fd, buf, sizeof buf - 1);
      close(fd);
      if (n <= 0) break;
      buf[n] = 0;
      const char* paren = strrchr(buf, ')');
      if (paren && (paren[2] == 'Z' || paren[2] == 'X')) break;
      // The event join and this existing watcher share one 100 ms budget.
      if (app_now() + 2000000 > deadline) break;
      usleep(2000);
    }
    shm::wake_all(&g->events);
  }
  return trap::Sys::ok();
}

void publish_signature(const ImageSignature& image) {
  shm::Hold h(g->lock);
  self().signature = image;
}

bool image_of(int32_t pid, char* out, size_t cap, ImageSignature& image) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  snprintf(out, cap, "%s", p->path);
  image = p->signature;
  return true;
}

bool path_of(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  return true;
}

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->ppid : -1;
}

bool info_of_pid(int32_t pid, Info* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  memcpy(out->comm, p->comm, sizeof out->comm);
  out->ppid = p->ppid;
  out->cred = p->cred;
  out->exited = p->exited;
  out->slot = static_cast<int>(p - g->procs);
  out->host = p->host_pid;
  return true;
}

trap::Sys getppid() {
  shm::Hold h(g->lock);  // Tuxintosh: parentage can now change during exit.
  // The former parent need not have been waited for after a fatal signal.
  if (g->subreaper && self().ppid > 1 && ::getppid() == g->procs[0].host_pid)
    self().ppid = 1;
  return trap::Sys::ok(static_cast<uint64_t>(self().ppid));
}

trap::Sys suspend_resume(int32_t pid, bool suspend) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return trap::Sys::fail(d::ESRCH_);
  if (suspend) {
    __atomic_add_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
  } else if (p->suspend_count > 0) {
    __atomic_sub_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
    shm::wake_all(&p->suspend_seq);
  }
  return trap::Sys::ok();
}

int task_suspend_resume(int task, bool suspend) {
  int32_t pid = -1;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && !p.exited && p.task == task) pid = p.pid;
    if (pid < 0) return 4;
  }
  trap::Sys r = suspend_resume(pid, suspend);
  return r.err ? 4 : 0;
}

}  // namespace idroid::proc

// SPDX-License-Identifier: GPL-3.0-or-later

// Guest processes: one host process each. The process table lives in the shared arena;
// guest pids are this kernel's own (launchd is 1), mapped to host pids.
#pragma once
#include <cstddef>
#include <cstdint>

#include <atomic>

#include "trap.h"

namespace idroid::proc {

// Sets up the process table with the first process (pid 1, task 0).
void init_first(int32_t pid);
void app_exit_fence();
void app_exit_phase(int phase);  // Tuxintosh: diagnostic lab marker only
int32_t self_pid();
int self_slot();
void finish_reboot();  // Tuxintosh: accepted launchd reboot only

// A kernel object shared by every process, created in the first one (names are fixed in
// proc.cpp: "personas").
void* shared_slot(const char* name, size_t size);

// EVFILT_PROC: a shared word bumped (and futex-woken) on every exec, fork and exit, and a
// process's counters. False if there is no such process.
std::atomic<uint32_t>* events_word();
// Tuxintosh: only an existing knote may consult recent exit records.
bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status,
                 bool registered = false);

// Replaces this process's guest image with `path` and enters it (dyld). The strings are
// copied before the old image goes. Used by the first process, posix_spawn's child and
// execve.
[[noreturn]] void exec_image(const char* path, const char* const* argv, const char* const* envp);

// The guest process is ending (exit or a fatal signal): release its kernel objects.
void on_exit(int status);
// Apfelkern: pre-exit focus handoff for abrupt foreground GUI exits.
int32_t front_exit_watch(int32_t watch_pid, int32_t timeout_ms);
// Does not return on a thread of a process that another of its threads is ending.
void stay_if_ending();

trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a);
trap::Sys execve(trap::Ctx& c, const uint64_t* a);
trap::Sys fork();
trap::Sys wait4(trap::Ctx& c, const uint64_t* a);
trap::Sys wait_for_event(trap::Ctx& c, const uint64_t* a);
trap::Sys kill(trap::Ctx& c, const uint64_t* a, int route = 1);
// Tuxintosh: record service activity and select the signal for a termination request.
trap::Sys process_activity(trap::Ctx& c, int32_t pid, int operation, uint32_t flags, bool terminate, int route = 7);
trap::Sys getppid();
// The guest path of a process's executable (false: no such process).
bool path_of(int32_t pid, char* out, size_t cap);
int32_t ppid_of(int32_t pid);
// Default process group for launchd (pid 1).
inline constexpr int32_t kProcessGroup = 1;
trap::Sys setsid();
trap::Sys getsid(int32_t pid);
trap::Sys setpgid(int32_t pid, int32_t pgid);
trap::Sys getpgid(int32_t pid);
int32_t pgid_of(int32_t pid);
int32_t host_pgid_of_guest(int32_t guest_pgid);
int32_t guest_pgid_of_host(int32_t host_pgid);
// The task index of a live process (-1: none or exited).
int task_of_pid(int32_t pid);  // -1: no such process
int32_t host_pid_of(int32_t pid);  // -1: no such process
int32_t guest_pid_of(int32_t host_pid);  // -1: not a guest process
int32_t guest_pid_of_signal_safe(int32_t host_pid);  // lock-free scan safe inside signal handlers
void reap_auto_reaped_children();  // reap zombies when guest sets SIGCHLD SIG_IGN/SA_NOCLDWAIT
uint32_t child_exit_count();       // Tuxintosh: the children of this process that ended so far
bool take_child_exited();          // lock-free check-and-clear of child-exited flag for self
// The guest's memorystatus level under host memory pressure (see proc.cpp: shed_under_pressure).
int32_t memorystatus_level();
// Tuxintosh: host warning or recovery for EVFILT_MEMORYSTATUS. No process shedding.
uint32_t pressure_notice(uint64_t now_ns);
// Tuxintosh: kern.memorystatus_vm_pressure_level uses the dispatch note ABI.
int32_t dispatch_pressure_level();
bool host_mem_available_bytes(uint64_t* out);
// True for core iOS/macOS system daemons that shed_under_pressure() must never kill.
bool is_protected_daemon(const char* path);
// Finds children of this process that died without saying so (see proc.cpp). Returns
// whether it has children that run.
bool poll_children();
// The host pids of the guest processes that run (up to cap). Returns how many.
int host_pids(int32_t* out, int cap);
inline constexpr int kMaxProcs = 512;
// Tuxintosh: the first call starts at next = 0. Later calls return only
// processes born since the last list. A negative count means the list is
// incomplete, including a reserved child whose host PID is not yet known.
int map_scan_pids(int32_t (&out)[kMaxProcs], int32_t& next);
// Snapshot the live guest PIDs for proc_listpids(PROC_ALL_PIDS).
int guest_pids(int32_t (&out)[kMaxProcs]);

struct Transfers {
  std::atomic<uint64_t> reads, writes, read_bytes, written_bytes;
  std::atomic<uint64_t> received, sent, packets_in, packets_out;
  std::atomic<uint64_t> lo_received, lo_sent, lo_packets_in, lo_packets_out;
};
Transfers& transfers();
// Tuxintosh: kern.willshutdown has one value across all processes until the next boot.
std::atomic<int32_t>& will_shutdown();

// Record a guest TCP/UDP socket transfer for interface counters (en0 vs lo0) and per-process stats.
void record_net(bool tcp, bool send, bool loopback, uint64_t bytes, uint64_t packets);

struct NetSnapshot {
  int32_t pid;
  uint32_t uid;
  char comm[17];
  uint64_t tcp_rx_bytes, tcp_tx_bytes, tcp_rx_packets, tcp_tx_packets;
  uint64_t udp_rx_bytes, udp_tx_bytes, udp_rx_packets, udp_tx_packets;
};
int snapshot_net(NetSnapshot* out, int max_out);
uint64_t start_abstime_of(int32_t pid);

// This process's credentials (XNU keeps them per process, across fork and exec).
struct Cred {
  uint32_t ruid, euid, svuid, rgid, egid, svgid;
};
// The calling thread's: the process's, unless the thread has assumed another identity
// (settid, pthread_setugid_np), which then is what it acts as.
Cred& cred();
// Verify the original socket peer. Optionally copy the same live guest process's
// effective IDs in this lookup, without a second PID-based lookup.
int32_t local_peer_pid(int32_t host_pid, uint64_t device, uint64_t inode, Cred* peer_cred);
inline constexpr uint32_t kAuthIdNone = UINT32_MAX - 100;  // Darwin KAUTH_UID_NONE / KAUTH_GID_NONE
// settid: the calling thread takes uid/gid as its identity, or goes back to the
// process's when uid is kAuthIdNone. Returns 0 or a Darwin errno.
int assume_identity(uint32_t uid, uint32_t gid);
// Whether the calling thread acts as an identity it assumed (settid), not as its process.
bool assumed_identity();
// --guest-env KEY=VALUE: added to the environment of every program spawned or exec'd that
// --only names (debugging: OS_ACTIVITY_DT_MODE=1 sends os_log to stderr, which the trap log
// shows); --system-env KEY=VALUE: added to every program's, whatever --only names (what the
// system needs to run, such as the GPU's settings). g_guest_env_all marks the second kind.
extern const char* g_guest_env[16];
extern bool g_guest_env_all[16];
extern int g_nguest_env;
// --refresh HZ, as the variable Core Animation reads its display's beat from (null: none):
// added to the environment of every program.
extern const char* g_panel_env;
// The persona a process runs in (kNoPersona: none, or no such process): the one it was
// spawned into, or its parent's. A process no spawn put into one is in none on the phone's
// root, as this kernel has always answered there, and in the system persona on any other
// (the watch's): its containermanagerd refuses a client that is in no persona. The one answer
// for every caller, persona(2) and the task's bank voucher alike.
inline constexpr uint32_t kNoPersona = 0xffffffffu;
inline constexpr uint32_t kSystemPersona = 99;  // PERSONA_SYSTEM_UID
uint32_t persona_of_pid(int32_t pid);
// Tuxintosh: the responsible process (see proc.cpp). responsible_of gives 0 for no such process.
bool set_responsible(int32_t pid, int32_t responsible);
int32_t responsible_of(int32_t pid);
// The audit session id (au_asid_t) of this process or another (default 100000).
int32_t asid();
void set_asid(int32_t id);
int32_t asid_of_pid(int32_t pid);
// Whether a sandbox profile has been applied to a process (at spawn, or by itself).
void set_sandboxed();
bool sandboxed(int32_t pid);
// The sandbox data container path of a process (empty if uncontainerized).
void set_container(int32_t pid, const char* path);
bool container_of_pid(int32_t pid, char* out, size_t cap);
// A targeted sandbox container extension takes effect only when the recipient consumes it.
void issue_container(int32_t pid, const char* path);
void consume_container(const char* path);
// Whether the calling process's sandbox allows opening a resolved guest path for reading
// or writing. A containerized App Sandbox process is confined to its own container
// beneath the user's home, plus the shared real-home resources that application.sb
// allows. Uncontainerized or unsandboxed processes and paths outside the container's
// home are unchanged.
bool sandbox_allows(const char* guest_path, bool write);
// Another process's credentials (false: no such process).
bool cred_of_pid(int32_t pid, Cred* out);
// What sysctl's KERN_PROC_PID reports of a process, read at once (false: no such process).
// An exited one stays in the table until its parent reaps it.
struct Info {
  char comm[17];  // the executable's name (p_comm)
  int32_t ppid;
  Cred cred;
  bool exited;
  int slot, host;  // Internal lookup only, never copied to guest memory.
};
bool info_of_pid(int32_t pid, Info* out);
trap::Sys suspend_resume(int32_t pid, bool suspend);
// task_suspend/task_resume on a task port (MIG), by task index.
int task_suspend_resume(int task, bool suspend);

int darwin_signal_to_linux(int sig);
int linux_signal_to_darwin(int sig);

}  // namespace idroid::proc

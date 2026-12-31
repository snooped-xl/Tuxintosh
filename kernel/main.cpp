// SPDX-License-Identifier: GPL-3.0-or-later

// ikernel: runs one iOS program from the firmware root with this process as its kernel.
//
//   ikernel --root DIR [--log trap,missing,load,vm,path] [-e KEY=VALUE]... /guest/path [args...]
#include <cstdint>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "battery.h"
#include "darwin.h"
#include "gpu.h"
#include "hostlink.h"
#include "identity.h"
#include "torch.h"
#include "commpage.h"
#include "loader.h"
#include "log.h"
#include "intel_activation.h"  // Tuxintosh: private launchd fileport queues.
#include "path.h"
#ifdef __x86_64__
#include "arch/x86_64/session_accounting.h"  // Tuxintosh
#endif
#include "arch/x86_64/image_volume.h"  // Tuxintosh
#include "signals.h"
#include "threads.h"
#include "ipc.h"
#include "iokit.h"
#include "shm.h"
#include "proc.h"
#include "iokit.h"
#include "iosurface.h"
#include "memobj.h"
#include "vm.h"
#if defined(__x86_64__) && defined(__linux__)
#include "arch/x86_64/nano_hint.h"  // Tuxintosh
#endif
#ifdef __x86_64__
#include "pc_hardware.h"  // Tuxintosh
#include "hostnet.h"  // Tuxintosh
#include "hosttime.h"  // Tuxintosh
#include "halt_protocol.h"  // Tuxintosh
#endif

namespace idroid::trap { void init_document_tracking(); }  // Tuxintosh
using namespace idroid;

namespace idroid {
char g_exe_path[1024];
}

namespace {

void usage() {
  fprintf(stderr,
          "usage: ikernel --root DIR [--log trap,missing,load,vm,path,audiovm] [-e KEY=VALUE]... "
          "[--phone-display WxH@SCALE] [--panel-port N] [--panel WxH[@PPI]] [--touch-rotate DEG] [--refresh HZ] [--gpu SOCKET | --gpu-record FILE] [--gpu-not PROGRAM]... [--gpu-glass] [--unpaced] "
          "[--scratch DIR] [--share HOSTDIR GUESTPATH] [--linux-volume MOUNT] [--speaker-socket PATH] [--battery-socket PATH] [--torch-socket PATH] "
          "/guest/program [args...]\n");
  exit(2);
}

uint32_t parse_log(const char* s) {
  uint32_t m = 0;
  struct { const char* n; Log l; } kNames[] = {
      {"trap", Log::kTrap}, {"missing", Log::kMissing}, {"load", Log::kLoad},
      {"vm", Log::kVm}, {"path", Log::kPath}, {"enter", Log::kEnter}, {"caller", Log::kCaller},
      {"frames", Log::kFrames}, {"audiovm", Log::kAudioVm}};  // Tuxintosh: bounded Core Audio diagnostics
  char buf[256];
  snprintf(buf, sizeof buf, "%s", s);
  for (char* tok = strtok(buf, ","); tok; tok = strtok(nullptr, ","))
    for (auto& n : kNames)
      if (strcmp(tok, n.n) == 0) m |= static_cast<uint32_t>(n.l);
  return m;
}

// Until the guest's handlers are in place: a system call the host's own seccomp filter
// rejects (an Android app's processes run under one) would end the process silently.
void host_rejects_syscall(int, siginfo_t* si, void*) {
  char line[96];
  int n = snprintf(line, sizeof line, "ikernel: the host's seccomp filter rejects system call %d\n", si->si_syscall);
  if (write(2, line, static_cast<size_t>(n)) < 0) {}
  _exit(126);
}

}  // namespace

int main(int argc, char** argv) {
#ifdef __x86_64__
  tuxintosh::pc::identify();  // Tuxintosh: once, before guest programs start
#endif
  {
    struct sigaction sa{};
    sa.sa_sigaction = host_rejects_syscall;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, nullptr);
  }
  const char* root = nullptr;
  const char* display = nullptr;
  const char* gpu_record = nullptr;
  const char* gpu_host = nullptr;
  bool gpu_glass = false;  // Tuxintosh: opt-in Intel display pipe.
  const char* scratch = nullptr;
  const char *linux_view = nullptr;
  const char *share_host = nullptr, *share_guest = nullptr;  // Tuxintosh
  const char* battery_socket = nullptr;
  const char* torch_socket = nullptr;
  int first_pid = -1;
  const char* envs[64];
  int nenv = 0;
  envs[nenv++] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin";
  envs[nenv++] = "HOME=/var/root";
  envs[nenv++] = "TMPDIR=/tmp/";
  int i = 1;
  for (; i < argc && argv[i][0] == '-'; ++i) {
    if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
    else if (!strcmp(argv[i], "--log") && i + 1 < argc) g_log_mask |= parse_log(argv[++i]);
    else if (!strcmp(argv[i], "-e") && i + 1 < argc && nenv < 62) envs[nenv++] = argv[++i];
    else if ((!strcmp(argv[i], "--guest-env") || !strcmp(argv[i], "--system-env")) && i + 1 < argc &&
             proc::g_nguest_env < 16) {
      proc::g_guest_env_all[proc::g_nguest_env] = argv[i][2] == 's';
      proc::g_guest_env[proc::g_nguest_env++] = argv[++i];
    }
    else if (!strcmp(argv[i], "--probe-after") && i + 1 < argc) g_probe_after = static_cast<uint32_t>(atoi(argv[++i]));
    else if (!strcmp(argv[i], "--poke") && i + 1 < argc) {
      char* end;
      uint64_t addr = strtoull(argv[++i], &end, 16);
      if (*end == '=') poke_add(addr, static_cast<uint32_t>(strtoul(end + 1, nullptr, 16)));
    }
    else if (!strcmp(argv[i], "--probe") && i + 1 < argc) {
      char* end;
      uint64_t addr = strtoull(argv[++i], &end, 16);
      int hits = 1, reg = -1;
      long long off = 0, off2 = INT64_MIN;
      if (*end == ':') hits = static_cast<int>(strtol(end + 1, &end, 10));
      if (*end == ':') reg = static_cast<int>(strtol(end + 1, &end, 10));
      if (*end == ':') off = strtoll(end + 1, &end, 16);
      if (*end == ':') off2 = strtoll(end + 1, &end, 16);
      probe_add(addr, hits, reg, off, off2);
    }
    else if (!strcmp(argv[i], "--pid") && i + 1 < argc) first_pid = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--phone-display") && i + 1 < argc) display = argv[++i];
#ifdef __x86_64__
    else if (!strcmp(argv[i], "--pc-vram") && i + 1 < argc) {
      if (!tuxintosh::pc::video_memory(argv[++i])) usage();
    }
    else if (!strcmp(argv[i], "--pc-monitor") && i + 1 < argc) {
      if (!tuxintosh::pc::monitor(argv[++i])) usage();
    }
    else if (!strcmp(argv[i], "--pc-hardware") && i + 1 < argc) {
      if (!tuxintosh::pc::configure(argv[++i])) usage();
    }
#endif
    else if (!strcmp(argv[i], "--panel-port") && i + 1 < argc) hostlink::g_port = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--speaker-socket") && i + 1 < argc) {
      // Tuxintosh: requesting a private socket must never enable TCP as a fallback.
      if (!hostlink::set_speaker_socket(argv[++i])) usage();
    }
    else if (!strcmp(argv[i], "--panel") && i + 1 < argc) {
      unsigned pw = 0, ph = 0, ppi = 0;
      const int n = sscanf(argv[++i], "%ux%u@%u", &pw, &ph, &ppi);
      if (n >= 2 && pw >= 320 && pw <= 4096 && ph >= 320 && ph <= 4096) {
        iokit::g_panel_width = pw;
        iokit::g_panel_height = ph;
        if (n == 3 && ppi >= 120 && ppi <= 1000) iokit::g_panel_ppi = ppi;
      }
    }
    else if (!strcmp(argv[i], "--battery-socket") && i + 1 < argc) {
      battery_socket = argv[++i];
      iokit::g_enable_battery = true;
    }
    else if (!strcmp(argv[i], "--touch-rotate") && i + 1 < argc) {
      const int deg = atoi(argv[++i]);
      if (deg == 0 || deg == 90 || deg == 180 || deg == 270) iokit::g_touch_rotate = deg;
    }
    else if (!strcmp(argv[i], "--torch-socket") && i + 1 < argc) torch_socket = argv[++i];
    else if (!strcmp(argv[i], "--refresh") && i + 1 < argc) {
      // The panel's refresh rate. The framebuffer here reports no timing, so Core Animation
      // takes its display's beat from its default (60 a second) or from this variable of its
      // render server's environment; its clients learn the rate from the server.
      const int hz = atoi(argv[++i]);
      static char beat[40];
      if (hz >= kPanelMinHz && hz <= kPanelMaxHz) {
        hostlink::g_refresh_hz = hz;
        snprintf(beat, sizeof beat, "CA_HEARTBEAT_RATE=%d", hz);
        proc::g_panel_env = beat;
      }
    }
    else if (!strcmp(argv[i], "--gpu-glass")) gpu_glass = true;
    else if (!strcmp(argv[i], "--unpaced")) hostlink::g_unpaced = true;
    else if (!strcmp(argv[i], "--prepare-scanout")) hostlink::g_prepare_scanout = true;
    else if (!strcmp(argv[i], "--early-readback")) hostlink::g_early_readback = true;
    else if (!strcmp(argv[i], "--gpu-record") && i + 1 < argc) gpu_record = argv[++i];
    else if (!strcmp(argv[i], "--gpu") && i + 1 < argc) gpu_host = argv[++i];
    else if (!strcmp(argv[i], "--image-volumes")) tuxintosh::disk::enabled = true;  // Tuxintosh
    else if (!strcmp(argv[i], "--gpu-not") && i + 1 < argc) gpu::keep_from(argv[++i]);
    else if (!strcmp(argv[i], "--scratch") && i + 1 < argc) scratch = argv[++i];
    else if (!strcmp(argv[i], "--linux-volume") && i + 1 < argc) linux_view = argv[++i];
    // Tuxintosh: --share HOSTDIR GUESTPATH, the shared folder (path.h).
    else if (!strcmp(argv[i], "--share") && i + 2 < argc) { share_host = argv[i + 1]; share_guest = argv[i + 2]; i += 2; }
    else if (!strcmp(argv[i], "--only") && i + 1 < argc) snprintf(g_log_only, sizeof g_log_only, "%s", argv[++i]);
    else usage();
  }
  if (!root || i >= argc) usage();
  envs[nenv] = nullptr;
  const char* program = argv[i];
  snprintf(g_exe_path, sizeof g_exe_path, "%s", program);

  log_init();
#ifdef __x86_64__
  // Tuxintosh: no core dumps. A guest program that crashes ends its host process with the same
  // signal, and on a Linux desktop that signal starts a core dump (systemd-coredump). The
  // process cannot be collected while the dump runs, 14 seconds for one program on the
  // development machine, and launchd waits for it in wait4 all that time. A limit of 1 byte
  // stops both kinds of dump: Linux skips a piped handler at exactly 1, and a core file
  // that small is not written. The guest processes inherit the limit.
  // TUXINTOSH_CORE_DUMPS=1 keeps the dumps, to find a crash of the kernel side with
  // coredumpctl. launchd then waits for each crashed program, as the comment above says.
  const struct rlimit no_core = {1, 1};
  if (!getenv("TUXINTOSH_CORE_DUMPS")) setrlimit(RLIMIT_CORE, &no_core);
  // Tuxintosh: the number of open files. The soft limit goes up to the hard limit. A program that the
  // desktop starts gets a soft limit of 1024 (systemd's default), and the kernel side keeps
  // its own descriptors at numbers from 900 and from 2000 (fileport_makeport). Below 2000 no
  // descriptor could pass in a message: launchd gave diagnosticd no socket, biomed threw an
  // exception for each message with a descriptor, and usbmuxd ended at its start. The guest
  // processes inherit the limit.
  struct rlimit files;
  if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < files.rlim_max) {
    files.rlim_cur = files.rlim_max;
    setrlimit(RLIMIT_NOFILE, &files);
  }
  if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < 4096)
    logf("ikernel: the limit of open files is %llu; descriptors cannot pass between processes below 4096",
         static_cast<unsigned long long>(files.rlim_cur));
#endif
  if (scratch) path::set_shm_parent(scratch);
  path::set_root(root);
  if (share_host) path::set_share(share_host, share_guest);  // Tuxintosh: without it the boot goes on
#ifdef __x86_64__
  if (linux_view && !path::set_linux_volume(linux_view))
    fprintf(stderr, "ikernel: Linux volume unavailable or mount point occupied\n");
  tuxintosh::halt::protocol.boot(scratch, path::root(), path::share_host());  // Tuxintosh
  tuxintosh::write_host_network(root);  // Tuxintosh: for the session program (arch/x86_64/hostnet.cpp)
  tuxintosh::set_host_time_zone(root);  // Tuxintosh: the zone links of the root (arch/x86_64/hosttime.cpp)
#endif
  if (display) {
    if (!identity::configure_display(display)) usage();
    // 和 --panel 共用显示时序更新，避免缩放后仍上报固件的原始尺寸。
    const auto& phone = identity::get();
    iokit::g_panel_width = phone.panel_width;
    iokit::g_panel_height = phone.panel_height;
    iokit::g_panel_ppi = phone.panel_ppi;
  }
  // Determine System-volume seal policy once from the host-selected guest root and preserve
  // it across all guest fork/exec calls (never derived from guest Mach-O metadata).
  darwin::g_macos_ssv = identity::mac();
#if defined(__x86_64__) && defined(TUX_DUAL_LOGIN)
  // The shell may withdraw the request if an output disappeared at startup.
  const char* dual = getenv("TUX_DUAL_DISPLAY");
  hostlink::g_dual_panel = gpu_glass && identity::mac() && dual && !strcmp(dual, "1");
#endif
#if defined(__x86_64__) && defined(__linux__)
  // Tuxintosh: one host page-size check for the entire macOS process tree.
  vm::nano_hint::configure(identity::mac());
#endif
  {
    // The volume link's socket, beside the root (the app's files directory): a filesystem
    // socket there is this app's alone, its directory being 0700.
    std::string d(root);
    size_t slash = d.find_last_of('/');
    if (slash != std::string::npos) d.resize(slash);
    hostlink::g_volume_socket = strdup((d + "/volume.sock").c_str());
  }
  {
    // A boot starts with no POSIX shared memory objects.
    const char* cmd = path::shm_dir();
    if (DIR* d = opendir(cmd)) {
      while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char f[path::kMax + 300];
        snprintf(f, sizeof f, "%s/%s", cmd, e->d_name);
        unlink(f);
      }
      closedir(d);
    }
  }
  shm::init();
  if (darwin::g_macos_ssv) trap::init_document_tracking();  // Tuxintosh
  iokit::init_panel_power();
  battery::init();  // before the first fork: every guest process reads the same report
  iokit::init();
  if (battery_socket && hostlink::serve_battery(battery_socket) && !battery::wait_for_report())
    logf("ikernel: battery link: no initial reading");
  torch::init();  // before the first fork: shared torch state and requests
  if (torch_socket) hostlink::serve_torch(torch_socket);
  // launchd is pid 1; other first programs (tests) get an ordinary pid, since pid 1
  // makes dyld point stdin/stdout/stderr at /dev/null.
  if (first_pid < 0) first_pid = strcmp(program, "/sbin/launchd") == 0 ? 1 : 100;
  ipc::init(first_pid);
  proc::init_first(first_pid);
  if (first_pid == 1) {  // Tuxintosh: before any guest fork.
    if (!strcmp(program, "/sbin/launchd")) tuxintosh::accounting::init();  // Tuxintosh
    tuxintosh::activation::init();
    tuxintosh::channels::init();
  }
  memobj::init();
  iosurface::init();
  iokit::init_input();
  // A GPU device recorded on a host: the accelerator Metal finds answers for it.
  if (gpu_host ? !gpu::use_host(gpu_host) : gpu_record && !gpu::use_record(gpu_record)) exit(2);
  // Tuxintosh: no display pipe with a recorded device or software composition.
  if (gpu_glass) {
    if (!gpu_host || gpu::kept_from("WindowServer")) {
      logf("ikernel: --gpu-glass requires a live --gpu and Metal access for WindowServer");
      exit(2);
    }
    gpu::enable_glass();
  }
  vm::reserve_all();
  install_signal_handlers();
  install_seccomp();
  char* gargv[64];
  int gargc = 0;
  for (int k = i; k < argc && gargc < 63; ++k) gargv[gargc++] = argv[k];
  gargv[gargc] = nullptr;
  proc::exec_image(program, gargv, envs);
}

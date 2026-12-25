// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern handles scanout through its own display link. This process serves
// the accelerator and shared IOSurfaces over a private, local sequenced socket.
static_assert(sizeof(void*) == 8 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
static_assert(sizeof(Record) == 48 && RGFX_VERSION == 3);
static_assert(sizeof(gpulink::Request) == 176 && offsetof(gpulink::Request, in) == 48);
static_assert(sizeof(gpulink::Reply) == 176 && offsetof(gpulink::Reply, out) == 48);
static_assert(gpulink::kHello == 1 && gpulink::kSurfaceGone == 14);
static_assert(RVG_GUEST_ARCH_X86_64 == 0 && kPage == 4096 && kRgfxSelectorMap == 1);

static int usage(int status) {
  fprintf(status ? stderr : stdout,
          "Usage: gpu-host [-v] [--trace] [--trace-draws] [--trace-pipelines]\n"
          "                [--no-batch] [--no-private-blocks] [--surface-ram MiB] SOCKET\n"
          "Use a private path or @name for a Linux abstract socket. Default RAM 1024 MiB.\n");
  return status;
}

int main(int argc, char** argv) {
  uint64_t surface_ram_mib = 1024;
  int arg = 1;
  for (; arg < argc && argv[arg][0] == '-'; ++arg) {
    const char* flag = argv[arg];
    if (!strcmp(flag, "--help")) return usage(0);
    if (!strcmp(flag, "-v")) g_verbose = true;
    else if (!strcmp(flag, "--trace")) g_trace = g_verbose = true;
    else if (!strcmp(flag, "--trace-draws")) g_trace_draws = g_trace = g_verbose = true;
    else if (!strcmp(flag, "--trace-pipelines")) g_trace_pipelines = true;
    else if (!strcmp(flag, "--no-batch")) g_batch = false;
    else if (!strcmp(flag, "--no-private-blocks")) g_private_blocks = false;
    else if (!strcmp(flag, "--surface-ram") && arg + 1 < argc) {
      char* end = nullptr;
      const char* value = argv[++arg];
      errno = 0;
      surface_ram_mib = strtoull(value, &end, 10);
      if (errno || !*value || *end || surface_ram_mib > 65536) return usage(2);
    } else return usage(2);
  }
  if (arg + 1 != argc) return usage(2);
  const char* path = argv[arg];
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = strlen(path);
  if (!len || len >= sizeof addr.sun_path || !strcmp(path, "@")) return usage(2);
  memcpy(addr.sun_path, path, len);
  if (path[0] == '@') addr.sun_path[0] = 0;
  const socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len);
  umask(0077);
  signal(SIGPIPE, SIG_IGN);
  exit_on_sigterm();
  const int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  // Never unlink a pre-existing pathname. A launcher can use a fresh abstract
  // socket, which the kernel releases when the last listener closes.
  if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0 ||
      listen(listener, 64) != 0) {
    say("cannot listen on %s: %s", path, strerror(errno));
    return 1;
  }
  threads::install();
  static Host host;
  if (!host.start(surface_ram_mib << 20)) return 1;
  started.store(true);
  sigset_t dump_set;
  sigemptyset(&dump_set);
  sigaddset(&dump_set, SIGUSR1);
  sigaddset(&dump_set, SIGUSR2);
  std::thread([dump_set] {
    for (int sig;;)
      if (sigwait(&dump_set, &sig) == 0) {
        if (sig == SIGUSR2) threads::dump_all();
        else host.dump();
      }
  }).detach();
  say("listening on %s", path);
  for (;;) {
    const int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      say("accept: %s", strerror(errno));
      _exit(1);
    }
    ucred cred{};
    socklen_t size = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &size) || size != sizeof cred ||
        cred.uid != geteuid()) {
      close(fd);
      continue;
    }
    std::thread([fd] {
      pthread_setname_np(pthread_self(), "gpu-client");
      host.serve(fd);
    }).detach();
  }
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Apfelkern: no guest or unrelated Linux task is targeted. To model PID reuse,
// deliberately present the second owned child with the first child's identity.
#include "../kernel/arch/x86_64/host_pid.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <thread>

namespace hp = apfelkern::host_pid;
static pid_t child() {
  int ready[2];
  assert(pipe2(ready, O_CLOEXEC) == 0);
  pid_t id;
  hp::Identity binding{};
  {
    hp::Guard g;
    id = fork();
    if (id >= 0) binding = hp::bind(g, id ? id : getpid(), id > 0);
  }
  assert(!binding.error && binding.inode);
  assert(id >= 0);
  if (!id) {
    alarm(20);
    signal(SIGTERM, SIG_DFL);
    sigset_t all;
    sigemptyset(&all);
    assert(sigprocmask(SIG_SETMASK, &all, nullptr) == 0);
    close(ready[0]);
    const hp::Identity cookie = binding;
    assert(write(ready[1], &cookie, sizeof cookie) == static_cast<ssize_t>(sizeof cookie));
    close(ready[1]);
    for (;;) pause();
  }
  close(ready[1]);
  hp::Identity actual{};
  assert(read(ready[0], &actual, sizeof actual) == static_cast<ssize_t>(sizeof actual));
  close(ready[0]);
  auto observed = binding;
  assert(!actual.error && !observed.error);
  assert(observed.device == actual.device && observed.inode == actual.inode);
  return id;
}
static int open_count() {
  auto* dir = opendir("/proc/self/fd");
  assert(dir);
  int count = 0;
  while (readdir(dir)) ++count;
  closedir(dir);
  return count;
}
static void finish(pid_t pid, hp::Identity cookie, int sig) {
  int status = 0;
  assert(!hp::send(pid, cookie, sig, false));
  assert(waitpid(pid, &status, 0) == pid && WIFSIGNALED(status) && WTERMSIG(status) == sig);
  assert(hp::send(pid, cookie, 0, false) == ESRCH);
}
int main() {
  alarm(60);
  const auto self = hp::record(getpid(), false, true);
  assert(!self.error);
  if (hp::mode != hp::Mode::Verified) {
    std::puts("SKIP pidfs unavailable");
    return 77;
  }
  assert(self.inode && !hp::send(getpid(), self, 0, true));
  assert(hp::record(getpid(), true).error == ESRCH);
  for (pid_t forbidden : {-1, 0, 1, getpid()})
    assert(hp::end_child(forbidden, self, SIGTERM) == ESRCH);
  for (auto unavailable : {hp::Mode::Legacy, hp::Mode::Anonymous}) {
    hp::mode = unavailable;
    assert(hp::end_child(getpid(), self, SIGTERM) == EINVAL);
  }
  hp::mode = hp::Mode::Verified;
  const pid_t helper = child();
  auto known = hp::record(helper, true);
  assert(!known.error && known.inode);
  assert(hp::end_child(helper, self, SIGKILL) == ESRCH);
  assert(hp::end_child(helper, {}, SIGTERM) == EINVAL);
  assert(hp::end_child(helper, known, SIGCONT) == EINVAL);
  assert(!hp::end_child(helper, known, SIGTERM));
  int result = 0;
  assert(waitpid(helper, &result, 0) == helper && WIFSIGNALED(result) && WTERMSIG(result) == SIGTERM);
  assert(hp::end_child(helper, known, SIGKILL) == ESRCH);
  const int before = open_count();
  const auto a = child(), b = child();
  auto first = hp::record(a, true), second = hp::record(b, true);
  assert(first.inode && second.inode && first.inode != second.inode);
  assert(hp::send(b, first, SIGTERM, false) == ESRCH);
  assert(hp::send(a, {}, SIGTERM, false) == ESRCH);
  assert(hp::send(0, first, SIGTERM, false) == ESRCH);
  assert(hp::send(-1, first, SIGTERM, false) == ESRCH);
  assert(hp::send(b, second, SIGKILL, true) == ESRCH);
  auto bad = first;
  ++bad.device;
  assert(hp::send(a, bad, SIGTERM, false) == ESRCH);
  assert(hp::send(a, {0,0,EPERM}, SIGTERM, false) == EPERM);
  assert(hp::send(a, first, -1, false) == EINVAL);
  assert(!hp::send(b, second, 0, false));
  rlimit old{};
  assert(!getrlimit(RLIMIT_NOFILE, &old));
  const rlimit low{0, old.rlim_max};
  assert(!setrlimit(RLIMIT_NOFILE, &low));
  assert(hp::record(a, true).error == EMFILE);
  assert(hp::send(a, first, SIGTERM, false) == EMFILE);
  assert(!hp::send(getpid(), self, 0, true));
  assert(!setrlimit(RLIMIT_NOFILE, &old));
  assert(hp::mode == hp::Mode::Verified);
  hp::Handle held(a);
  assert(held.fd >= 0);
  finish(a, first, SIGTERM);
  assert(syscall(SYS_pidfd_send_signal, held.fd, 0, nullptr, 0u) < 0 && errno == ESRCH);
  assert(hp::send(b, first, SIGKILL, false) == ESRCH);
  int status = 0;
  assert(!hp::send(b, second, SIGSTOP, false));
  assert(waitpid(b, &status, WUNTRACED) == b && WIFSTOPPED(status));
  assert(!hp::send(b, second, SIGCONT, false));
  assert(waitpid(b, &status, WCONTINUED) == b && WIFCONTINUED(status));
  std::atomic<bool> run{true};
  std::thread probe([&] {
    while (run.load()) {
      assert(!hp::send(b, second, 0, false));
      assert(hp::send(b, first, 0, false) == ESRCH);
    }
  });
  for (int i=0; i<100; ++i) {
    pid_t id;
    {
      hp::Guard guard;
      id = fork();
    }
    assert(id >= 0);
    if (!id) {
      // Check that a PIDFD acquired by the other thread did not leak across fork.
      if (open_count() != before + 1) _exit(2);  // plus the explicitly held handle above
      auto own = hp::record(getpid(), false);
      _exit(own.error || !own.inode || hp::send(getpid(), own, 0, true));
    }
    assert(waitpid(id, &status, 0) == id && WIFEXITED(status) && !WEXITSTATUS(status));
  }
  run.store(false);
  probe.join();
  finish(b, second, SIGKILL);
  assert(open_count() == before + 1);
  std::puts("PASS pidfs binding, stale target, resource failure, verified signals and 100 concurrent forks");
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Plain kevent interruption controls. The only signals are guest process-local.
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(e) do { if (!(e)) { dprintf(2, "ERROR line %d %s errno %d\n", \
      __LINE__, #e, errno); _exit(2); } } while (0)

static volatile sig_atomic_t caught;
static void term(int sig) { if (sig == SIGTERM) ++caught; }

enum mode { IGNORE, MASK, RESTART, WATCH };
static void check_wait(enum mode mode) {
  int q = kqueue();
  CHECK(q >= 0);
  caught = 0;
  struct sigaction sa = {.sa_handler = (mode == IGNORE || mode == WATCH) ? SIG_IGN : term,
                         .sa_flags = mode == RESTART ? SA_RESTART : 0};
  sigemptyset(&sa.sa_mask);
  CHECK(sigaction(SIGTERM, &sa, NULL) == 0);
  sigset_t block;
  sigemptyset(&block);
  sigaddset(&block, SIGTERM);
  if (mode == MASK) CHECK(sigprocmask(SIG_BLOCK, &block, NULL) == 0);
  struct kevent ev;
  if (mode == WATCH) {
    EV_SET(&ev, SIGTERM, EVFILT_SIGNAL, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(kevent(q, &ev, 1, NULL, 0, NULL) == 0);
  }
  pid_t self = getpid(), kid = fork();
  CHECK(kid >= 0);
  if (!kid) {
    usleep(35000);
    _exit(kill(self, SIGTERM) == 0 ? 0 : 1);
  }
  struct timespec limit = {0, 180000000};
  errno = 0;
  int n = kevent(q, NULL, 0, &ev, 1, &limit);
  int error = errno, status;
  CHECK(waitpid(kid, &status, 0) == kid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  if (mode == RESTART) CHECK(n == -1 && error == EINTR && caught == 1);
  else if (mode == WATCH) CHECK(n == 1 && ev.filter == EVFILT_SIGNAL && ev.ident == SIGTERM && ev.data == 1 && !caught);
  else CHECK(n == 0 && !caught);
  if (mode == MASK) {
    CHECK(sigprocmask(SIG_UNBLOCK, &block, NULL) == 0);
    CHECK(caught == 1);
  }
  CHECK(close(q) == 0);
}
int main(void) {
  check_wait(IGNORE);
  check_wait(MASK);
  check_wait(RESTART);
  check_wait(WATCH);
  dprintf(2, "PASS ignored and masked signals sleep, caught signal interrupts, watched signal reports once\n");
  return 0;
}

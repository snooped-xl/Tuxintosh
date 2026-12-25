// SPDX-License-Identifier: GPL-3.0-or-later
// Each case is a disposable guest process. Only this process or its child sends signals.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/event.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { dprintf(2,"FAIL at %d: %s errno=%d\n",__LINE__,#x,errno); _exit(2); } } while (0)

static _Atomic int ready, ending;
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"signal counter must be lock-free");
static _Atomic int on_leader, on_worker;
static _Thread_local volatile sig_atomic_t is_leader;
static int direct, parked;

static void caught(int sig) {
  if (sig == SIGUSR1) {
    if (is_leader) ++on_leader;
    else ++on_worker;
  }
}

static void unblock(void) {
  sigset_t empty;
  sigemptyset(&empty);
  CHECK(pthread_sigmask(SIG_SETMASK,&empty,NULL) == 0);
}

static void wait_until(_Atomic int *word) {
  for (int n=0; n < 3000 && !atomic_load(word); n++) usleep(1000);
  CHECK(atomic_load(word));
}

static void *worker(void *unused) {
  (void)unused;
  is_leader=0;
  unblock();
  atomic_store(&ready,1);
  wait_until(&ending);
  if (parked) {
    // A process-directed signal from another process should skip the dispatch_main
    // host leader, which is parked in the kernel after pthread_exit.
    usleep(70000);
    pid_t parent=getpid(), child=fork();
    CHECK(child>=0);
    if (!child) _exit(kill(parent,SIGUSR1)==0 ? 0 : 3);
    int status=0, result;
    do { result=waitpid(child,&status,0); } while (result<0 && errno==EINTR);
    CHECK(result==child && WIFEXITED(status) && !WEXITSTATUS(status));
    for (int n=0; n<500 && !on_worker; ++n) usleep(1000);
    dprintf(2,"parked: leader=%d worker=%d\n",on_leader,on_worker);
    CHECK(!on_leader && on_worker==1);
    write(1,"PASS\n",5);
    _exit(0);
  }
  for (int n=0;n<1500 && !on_worker && !on_leader;++n) usleep(1000);
  atomic_store(&ending,2);
  return NULL;
}

static void cleanup(void *unused) {
  (void)unused;
  sigset_t old;
  CHECK(pthread_sigmask(SIG_SETMASK,NULL,&old)==0);
  CHECK(sigismember(&old,SIGUSR1)==0);
  int pk=pthread_kill(pthread_self(),0);
  // Clearing the ordinary mask cannot re-enable an exiting thread.
  unblock();
  atomic_store(&ending,1);
  CHECK(kill(getpid(),SIGUSR1)==0);
  for (int n=0;n<1800 && atomic_load(&ending)!=2;++n) usleep(1000);
  dprintf(2,"cleanup: leader=%d worker=%d pthread_kill=%d\n",on_leader,on_worker,pk);
  CHECK(!on_leader && on_worker==1);
  CHECK(pk==ESRCH);
  write(1,"PASS\n",5);
  _exit(0);
}


static void *reuse_signal(void *arg) {
  is_leader=0;
  unblock();
  CHECK(pthread_kill(pthread_self(),0)==0);
  CHECK(kill(getpid(),SIGUSR1)==0);
  for (int n=0;n<400 && on_worker!=*(int*)arg;n++) usleep(1000);
  CHECK(on_worker==*(int*)arg);
  return NULL;
}

static void reuse(void) {
  sigset_t block;
  sigemptyset(&block);
  sigaddset(&block,SIGUSR1);
  CHECK(pthread_sigmask(SIG_BLOCK,&block,NULL)==0);
  for (int i=1;i<=32;++i) {
    pthread_t th;
    CHECK(pthread_create(&th,NULL,reuse_signal,&i)==0);
    CHECK(pthread_join(th,NULL)==0);
  }
  CHECK(on_worker==32 && !on_leader);
}

static void watch(void) {
  int q=kqueue();
  CHECK(q>=0);
  struct sigaction sa={.sa_handler=SIG_IGN};
  sigemptyset(&sa.sa_mask);
  CHECK(sigaction(SIGTERM,&sa,NULL)==0);
  struct kevent k;
  EV_SET(&k,SIGTERM,EVFILT_SIGNAL,EV_ADD | EV_CLEAR,0,0,NULL);
  CHECK(kevent(q,&k,1,NULL,0,NULL)==0);
  CHECK(syscall(SYS___disable_threadsignal,1)==0);
  pid_t parent=getpid(), child=fork();
  CHECK(child>=0);
  if (!child) _exit(kill(parent,SIGTERM)==0 ? 0 : 3);
  struct timespec limit={1,0};
  CHECK(kevent(q,NULL,0,&k,1,&limit)==1);
  CHECK(k.filter==EVFILT_SIGNAL && k.ident==SIGTERM && k.data==1);
  int status;
  CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
  CHECK(close(q)==0);
}

static void *receive_pending(void *unused) {
  (void)unused;
  is_leader=0;
  unblock();
  for (int n=0;n<400 && !on_worker;n++) usleep(1000);
  return NULL;
}

static void temporary_mask(void) {
  sigset_t block, empty;
  sigemptyset(&empty);
  sigemptyset(&block);
  sigaddset(&block,SIGUSR1);
  CHECK(pthread_sigmask(SIG_BLOCK,&block,NULL)==0);
  CHECK(syscall(SYS___disable_threadsignal,1)==0);
  pid_t parent=getpid(), child=fork();
  CHECK(child>=0);
  if (!child) {
    usleep(15000);
    _exit(kill(parent,SIGUSR1)==0 ? 0 : 3);
  }
  // The temporary mask cannot make a retired thread eligible. The signal
  // remains process-pending until a live thread unblocks it.
  struct timespec limit={0,90000000};
  CHECK(pselect(0,NULL,NULL,NULL,&limit,&empty)==0);
  CHECK(!on_leader);
  int status;
  CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
  pthread_t t;
  CHECK(pthread_create(&t,NULL,receive_pending,NULL)==0);
  CHECK(pthread_join(t,NULL)==0);
  CHECK(!on_leader && on_worker==1);
}

static void child_signal(void) {
  CHECK(syscall(SYS___disable_threadsignal,1)==0);
  pid_t pid=fork();
  CHECK(pid>=0);
  if (!pid) {
    CHECK(kill(getpid(),SIGUSR1)==0);
    _exit(on_leader==1 ? 0 : 4);
  }
  int status;
  CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
  CHECK(pthread_kill(pthread_self(),0)==ESRCH);
}

int main(int argc, char **argv) {
  CHECK(argc==2);
  direct=!strcmp(argv[1],"syscall");
  parked=!strcmp(argv[1],"parked");
  is_leader=1;
  struct sigaction action={.sa_handler=caught};
  sigemptyset(&action.sa_mask);
  CHECK(sigaction(SIGUSR1,&action,NULL)==0);
  unblock();
  CHECK(pthread_kill(pthread_self(),0)==0);
  if (!strcmp(argv[1],"exec")) {
    CHECK(syscall(SYS___disable_threadsignal,1)==0);
    execl(argv[0],argv[0],"normal",NULL);
    CHECK(0);
  }
  if (!strcmp(argv[1],"watch") || !strcmp(argv[1],"fork") || !strcmp(argv[1],"reuse") || !strcmp(argv[1],"pselect")) {
    if (!strcmp(argv[1],"watch")) watch();
    if (!strcmp(argv[1],"pselect")) temporary_mask();
    if (!strcmp(argv[1],"fork")) child_signal();
    if (!strcmp(argv[1],"reuse")) reuse();
    write(1,"PASS\n",5);
    return 0;
  }
  if (!strcmp(argv[1],"normal")) {
    CHECK(kill(getpid(),SIGUSR1)==0);
    CHECK(on_leader==1 && !on_worker);
    write(1,"PASS\n",5);
    return 0;
  }
  CHECK(direct || parked || !strcmp(argv[1],"cleanup"));
  pthread_t th;
  CHECK(pthread_create(&th,NULL,worker,NULL)==0);
  wait_until(&ready);
  if (parked) {
    atomic_store(&ending,1);
    pthread_exit(NULL);
  }
  if (direct) {
    CHECK(syscall(SYS___disable_threadsignal,1)==0);
    CHECK(syscall(SYS___disable_threadsignal,0)==0);
    cleanup(NULL);
  }
  pthread_cleanup_push(cleanup,NULL);
  pthread_exit(NULL);
  pthread_cleanup_pop(0);
  return 1;
}

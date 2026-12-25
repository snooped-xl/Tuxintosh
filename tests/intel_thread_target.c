// SPDX-License-Identifier: GPL-3.0-or-later
// Isolated process only. Both threads may receive SIGUSR1. A process-wide
// sender or accidentally signalling the caller must not pass this test.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal counters must be lock free");
static atomic_int ready, stop, caller_count, worker_count;
static _Thread_local volatile sig_atomic_t target;

#define CHECK(x) do { if (!(x)) { dprintf(2,"FAIL line %d: %s errno=%d\n",__LINE__,#x,errno); _exit(2); } } while (0)

static void caught(int signo) {
  if (signo == SIGUSR1)
    atomic_fetch_add_explicit(target ? &worker_count : &caller_count, 1, memory_order_relaxed);
}

static void mask(int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set,SIGUSR1);
  CHECK(pthread_sigmask(how,&set,NULL) == 0);
}

static void *worker(void *arg) {
  (void)arg;
  target = 1;
  // First hold the signal in the target thread's pending set. Sending to the
  // process instead would hit the unmasked caller during this first phase.
  mask(SIG_BLOCK);
  atomic_store(&ready,1);
  for (int n=0; n<3000 && atomic_load(&ready)==1; ++n) usleep(1000);
  CHECK(atomic_load(&ready)==2);
  mask(SIG_UNBLOCK);
  for (int n=0; n<3000 && !atomic_load(&stop); ++n) usleep(1000);
  CHECK(atomic_load(&stop));
  return NULL;
}

int main(void) {
  pthread_t th;
  struct sigaction sa={.sa_handler=caught};
  sigemptyset(&sa.sa_mask);
  CHECK(sigaction(SIGUSR1,&sa,NULL)==0);
  mask(SIG_UNBLOCK);
  CHECK(pthread_create(&th,NULL,worker,NULL)==0);
  for (int n=0; n<3000 && !atomic_load(&ready); ++n) usleep(1000);
  CHECK(atomic_load(&ready)==1);
  CHECK(pthread_kill(th,0)==0);
  int rc=pthread_kill(th,SIGUSR1);
  CHECK(rc==0);
  usleep(50000);
  CHECK(!atomic_load(&caller_count) && !atomic_load(&worker_count));
  atomic_store(&ready,2);
  for (int n=0; n<1200 && !atomic_load(&worker_count); ++n) usleep(1000);
  if (atomic_load(&worker_count)==1) {
    CHECK(pthread_kill(th,SIGUSR1)==0);
    for (int n=0; n<1200 && atomic_load(&worker_count)<2; ++n) usleep(1000);
  }
  atomic_store(&stop,1);
  CHECK(pthread_join(th,NULL)==0);
  dprintf(2,"pthread_kill=%d worker=%d caller=%d\n",rc,atomic_load(&worker_count),atomic_load(&caller_count));
  CHECK(atomic_load(&worker_count)==2 && !atomic_load(&caller_count));
  CHECK(write(1,"PASS\n",5)==5);
  return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Ordinary Darwin signal APIs, per Apple's sigwait(2) and sigpending(2).
// Two synthetic signals remain blocked. The host driver bounds each run.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/event.h>
#include <unistd.h>
#define CHECK(x) do {if (!(x)) {dprintf(2,"FAIL line %d: %s errno=%d\n",__LINE__,#x,errno);_exit(2);}}while(0)
static pthread_t main_thread;
static atomic_int sent;
static sigset_t one,two;
static int has(int sig) {
    sigset_t pending;
    sigemptyset(&pending);
    CHECK(!sigpending(&pending));
    return sigismember(&pending,sig) != 0;
}
static void take(sigset_t *s,int wanted) {
    int actual=-1;
    int rc=sigwait(s,&actual);
    dprintf(2,"wait rc=%d actual=%d expected=%d\n",rc,actual,wanted);
    CHECK(!rc && actual==wanted);
}
static void *sender(void *unused) {
    usleep(85000);
    atomic_store(&sent,1);
    if (unused) CHECK(!kill(getpid(),SIGUSR2));
    else CHECK(!pthread_kill(main_thread,SIGUSR2));
    return NULL;
}
static void *observe(void *unused) {
    (void)unused;
    CHECK(has(SIGUSR1) && !has(SIGUSR2));
    return NULL;
}
int main(int argc,char **argv) {
    CHECK(argc==2);
    main_thread=pthread_self();
    sigemptyset(&one);sigaddset(&one,SIGUSR1);
    sigemptyset(&two);sigaddset(&two,SIGUSR2);
    CHECK(!pthread_sigmask(SIG_BLOCK,&one,NULL));
    CHECK(!pthread_sigmask(SIG_BLOCK,&two,NULL));
    CHECK(!has(SIGUSR1) && !has(SIGUSR2));
    if (!strcmp(argv[1],"group")) {
        if (getpgrp()!=getpid()) CHECK(!setpgid(0,0));
        CHECK(getpgrp()==getpid());
        CHECK(!kill(0,SIGUSR1));
        CHECK(has(SIGUSR1));
        take(&one,SIGUSR1);
    } else if (!strcmp(argv[1],"watch")) {
        int q=kqueue();
        CHECK(q>=0);
        struct kevent k;
        EV_SET(&k,SIGUSR2,EVFILT_SIGNAL,EV_ADD|EV_CLEAR,0,0,NULL);
        CHECK(kevent(q,&k,1,NULL,0,NULL)==0);
        CHECK(!pthread_kill(main_thread,SIGUSR2));
        take(&two,SIGUSR2);
        struct timespec timeout={0,150000000};
        CHECK(kevent(q,NULL,0,&k,1,&timeout)==1);
        CHECK(k.ident==SIGUSR2 && k.filter==EVFILT_SIGNAL && k.data==1);
        CHECK(kevent(q,NULL,0,&k,1,&timeout)==0);
        CHECK(!close(q));
    } else if (!strcmp(argv[1],"isolation")) {
        pthread_t th;
        CHECK(!kill(getpid(),SIGUSR1));
        CHECK(!pthread_kill(main_thread,SIGUSR2));
        CHECK(!pthread_create(&th,NULL,observe,NULL));
        CHECK(!pthread_join(th,NULL));
        CHECK(has(SIGUSR1) && has(SIGUSR2));
        take(&one,SIGUSR1);
        take(&two,SIGUSR2);
    } else if (!strcmp(argv[1],"fork")) {
        CHECK(!kill(getpid(),SIGUSR1));
        CHECK(!pthread_kill(main_thread,SIGUSR2));
        pid_t pid=fork();
        CHECK(pid>=0);
        if (!pid) _exit(has(SIGUSR1) || has(SIGUSR2));
        int status;
        CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
        CHECK(has(SIGUSR1) && has(SIGUSR2));
        take(&one,SIGUSR1);
        take(&two,SIGUSR2);
    } else if (!strcmp(argv[1],"delay") || !strcmp(argv[1],"delay-process")) {
        pthread_t th;
        CHECK(!pthread_create(&th,NULL,sender,!strcmp(argv[1],"delay") ? NULL : &th));
        take(&two,SIGUSR2);
        CHECK(atomic_load(&sent));
        CHECK(!pthread_join(th,NULL));
    } else if (!strcmp(argv[1],"nocancel")) {
        CHECK(!pthread_kill(main_thread,SIGUSR2));
        int actual=-1;
        CHECK(syscall(SYS___sigwait_nocancel,&two,&actual)==0 && actual==SIGUSR2);
    } else {
        CHECK(!kill(getpid(),SIGUSR1));
        if (!strcmp(argv[1],"pending"))CHECK(has(SIGUSR1) && !has(SIGUSR2));
        if (!strcmp(argv[1],"pair")) {
            CHECK(!pthread_kill(main_thread,SIGUSR2));
            CHECK(has(SIGUSR2) && has(SIGUSR1));
            take(&two,SIGUSR2);
            CHECK(has(SIGUSR1) && !has(SIGUSR2));
        }
        take(&one,SIGUSR1);
    }
    CHECK(!has(SIGUSR1) && !has(SIGUSR2));
    sigset_t mask;
    CHECK(!pthread_sigmask(SIG_BLOCK,NULL,&mask));
    CHECK(sigismember(&mask,SIGUSR1) && sigismember(&mask,SIGUSR2));
    CHECK(write(1,"PASS\n",5)==5);
    return 0;
}

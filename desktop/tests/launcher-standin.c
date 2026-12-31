// SPDX-License-Identifier: GPL-3.0-or-later
// Disposable lifecycle test only. No Qt, GPU, real Mac or personal profile.
#include <assert.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
static volatile sig_atomic_t quit;
static void close_window(int n) { quit=1; }
static void mark(const char* name) {
    int fd=open(name,O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0);
    dprintf(fd, "%d\n",getpid());
    close(fd);
}
int main(int argc,char**argv) {
    assert(chdir(getenv("FIXTURE"))==0);
    alarm(10);
    if (argc==2 || strstr(argv[0],"/ikernel")) {
        assert(prctl(PR_SET_NAME, "launchd",0,0,0)==0);
        assert(!mkdir("state/tuxintosh-metal/boot/.ikernel-shm",0700));
        mark("guest");
        while(access("state/tuxintosh-metal/boot/host-halt",F_OK)!=0) usleep(10000);
        usleep(120000);
        mark("halted");
        return 'H';
    }
    assert(argc>3 && !strcmp(argv[1],"--scratch") && strstr(argv[2],getenv("FIXTURE"))==argv[2]);
    signal(SIGTERM,close_window);
    assert(!rmdir(argv[2]));
    assert(!mkdir(argv[2],0755));
    int pid=fork();
    assert(pid>=0);
    if (!pid) {
        assert(setpgid(0,0)==0);
        execl("build/runtime/kernel/ikernel","ikernel","guest",NULL);
        abort();
    }
    mark("qt");
    while(!quit) usleep(10000);
    mark("close-window");
    if(getenv("PRE_MARKER")) {
        int fd=open("state/tuxintosh-metal/boot/host-halt",O_CREAT|O_EXCL|O_WRONLY,0600);assert(fd>=0);close(fd);
        return 9;
    }
    mark("state/tuxintosh-metal/boot/host-halt");
    int s=0;
    assert(waitpid(pid,&s,0)==pid && WEXITSTATUS(s)=='H');
    mark("normal");
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// One worker per application, including when only its tray item remains.
// Include Playback.inc first. No audio service or portal IO on the UI thread.
#include <stdlib.h>
static _Atomic bool txAppPlaying,txAppStopping;

static int txAudioFolder(const char *path){
    int flags=O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC;
    int rootfd=open(path,flags);
    if(rootfd<0)return -1;
    int box=openat(rootfd,"audio",flags);
    close(rootfd);
    return box;
}
static bool txPrivateMarker(const struct stat *st,int length){
    return S_ISREG(st->st_mode) && (st->st_mode&07777)==0600 && st->st_nlink==1 &&
        st->st_uid==geteuid() && st->st_size==length;
}
static bool txAppOwns(int box,const char *path){
    // Reopen from the named portal. A previous instance can still have
    // descriptors to a retired directory with a valid-looking active file.
    struct stat dir,live,before,after;
    int named=txAudioFolder(path);
    if(named<0)return false;
    bool same=!fstat(box,&dir) && !fstat(named,&live) &&
        dir.st_dev==live.st_dev && dir.st_ino==live.st_ino &&
        dir.st_uid==geteuid() && (dir.st_mode&07777)==0700;
    close(named);
    char want[32],got[32];
    int n=snprintf(want,sizeof want,"%d\n",(int)getpid());
    if(!same || n<=0 || (size_t)n>=sizeof want ||
       fstatat(box,"active",&before,AT_SYMLINK_NOFOLLOW) || !txPrivateMarker(&before,n))return false;
    int fd=openat(box,"active",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return false;
    bool valid=!fstat(fd,&after) && before.st_ino==after.st_ino && txPrivateMarker(&after,n) &&
        read(fd,got,sizeof got)==n && !memcmp(want,got,(size_t)n) &&
        !fstatat(box,"active",&before,AT_SYMLINK_NOFOLLOW) && before.st_ino==after.st_ino &&
        txPrivateMarker(&before,n);
    close(fd);
    return valid;
}
static void *txAppAudioWorker(void *arg){
    char *path=arg;
    TXPlaybackScope scope={txAppOwns,path,&txAppStopping};
    // The launcher prepares its private endpoint after reading .start.
    // Bound initial retries, then let ordinary portal scans notice late setup.
    for(unsigned n=0;n<50 && !atomic_load(&txAppStopping);n++){
        int box=txAudioFolder(path);
        if(box>=0){
            bool mine=txAppOwns(box,path);
            if(mine && !txPlaybackRun(box,&scope)){
                // Do not reuse a ring if the old IOProc might still own it.
                atomic_store(&txAppStopping,true);
            }
            close(box);
            if(mine)break;
        }
        usleep(20000);
    }
    free(path);
    atomic_store(&txAppPlaying,false);
    return NULL;
}
// Called only from the application delegate. One worker owns the ring.
static void txAppStartPlayback(const char *path){
    if(!path || atomic_load(&txAppStopping) || atomic_exchange(&txAppPlaying,true))return;
    pthread_t worker;
    char *copy=strdup(path);
    if(!copy || pthread_create(&worker,NULL,txAppAudioWorker,copy)){
        free(copy);
        atomic_store(&txAppPlaying,false);
        return;
    }
    pthread_detach(worker);
}
static void txAppStopPlayback(void){
    atomic_store(&txAppStopping,true);
}

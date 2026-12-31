// SPDX-License-Identifier: GPL-3.0-or-later
// Linux-only mock HAL for the exact guest worker. It never uses an audio server.
// cc -std=gnu11 -pthread -Wall -Wextra -Werror tests/playback.c -o /tmp/tx-playback
#define _GNU_SOURCE
#include <assert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
typedef unsigned AudioDeviceID,AudioStreamID,AudioTimeStamp;
typedef int OSStatus;
typedef struct {unsigned mSelector,mScope,mElement;} AudioObjectPropertyAddress;
typedef struct {unsigned mSampleRate,mFormatID,mFormatFlags,mBitsPerChannel,mChannelsPerFrame,mBytesPerFrame;} AudioStreamBasicDescription;
typedef struct {
    unsigned mNumberBuffers;
    struct {unsigned mNumberChannels,mDataByteSize;void *mData;} mBuffers[1];
} AudioBufferList;
typedef OSStatus (*AudioDeviceIOProcID)(AudioDeviceID,const AudioTimeStamp*,const AudioBufferList*,
    const AudioTimeStamp *,AudioBufferList *,const AudioTimeStamp *,void *);
typedef const char *CFStringRef;
#define CFSTR(x) (x)
#define CFEqual(x,y) (!strcmp((x),(y)))
#define CFRelease(x) ((void)(x))
enum { noErr=0, kAudioFormatFlagIsFloat=1, kAudioFormatFlagIsBigEndian=2,
       kAudioFormatFlagIsNonInterleaved=4, kAudioDevicePropertyModelUID=10,
       kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeOutput,
       kAudioObjectSystemObject, kAudioDevicePropertyStreams, kAudioStreamPropertyVirtualFormat,
       kAudioFormatLinearPCM, kAudioDeviceUnsupportedFormatError };
static const AudioObjectPropertyAddress txDefaultOut={0};
static _Atomic unsigned device=42;
static unsigned rate=48000;
static CFStringRef model="ApfelkernAudio";
static bool txGetControl(unsigned which,const AudioObjectPropertyAddress *addr,void *out,unsigned bytes) {
    (void)which;(void)bytes;
    switch(addr->mSelector){
    case 0:*(unsigned *)out=atomic_load(&device);return true;
    case kAudioDevicePropertyModelUID:*(CFStringRef *)out=model;return true;
    case kAudioDevicePropertyStreams:assert(addr->mScope==kAudioObjectPropertyScopeOutput);
        *(unsigned *)out=72;return true;
    case kAudioStreamPropertyVirtualFormat:
        *(AudioStreamBasicDescription *)out=(AudioStreamBasicDescription){rate,kAudioFormatLinearPCM,1,32,2,8};
        return true;
    default:return false;
    }
}
static _Atomic unsigned starts, stops, destroy, running, freeze;
static _Atomic unsigned left, right;
static AudioDeviceIOProcID callback;
static void *context;
static pthread_t thread;
static OSStatus AudioDeviceCreateIOProcID(AudioDeviceID dev,AudioDeviceIOProcID io,void *ctx,AudioDeviceIOProcID *proc) {
    assert(dev==42 && !running && !callback);
    callback=*proc=io;context=ctx;return 0;
}
static void *render(void *unused){
    (void)unused;
    while(atomic_load(&running)){
        if(!atomic_load(&freeze)){
            float f[128][2];
            AudioBufferList dst={1,{{2,sizeof f,f}}};
            memset(f,0x7f,sizeof f);
            assert(!callback(42,NULL,NULL,NULL,&dst,NULL,context));
            for(unsigned i=0;i<128;i++){
                assert((f[i][0]==0.f && f[i][1]==0.f) || (f[i][0]==.25f && f[i][1]==-.5f));
                if(f[i][0])++left;
                if(f[i][1])++right;
            }
        }
        usleep(1400);
    }
    return NULL;
}
static OSStatus AudioDeviceStart(unsigned dev,AudioDeviceIOProcID proc) {
    assert(dev==42 && callback==proc && !running);++starts;atomic_store(&running,1);
    assert(!pthread_create(&thread,NULL,render,NULL));return 0;
}
static OSStatus AudioDeviceStop(unsigned dev,AudioDeviceIOProcID proc) {
    assert(dev==42 && callback==proc && running);atomic_store(&running,0);
    assert(!pthread_join(thread,NULL));++stops;return 0;
}
static OSStatus AudioDeviceDestroyIOProcID(unsigned dev,AudioDeviceIOProcID proc) {
    assert(dev==42 && callback==proc && !running);callback=NULL;++destroy;return 0;
}
#include "../guest/Playback.inc"
static void buffers(void){
    TXPlayback p={0};
    p.writeAt=p.readAt=UINT_MAX-5;
    float data[TXBlock][2],output[TXBlock][2];
    for(unsigned i=0;i<TXBlock;i++){data[i][0]=i/512.f;data[i][1]=-(i/512.f);}
    for(unsigned n=1;n<TXBlock;n++){
        memcpy(p.bytes,data,n);
        txAcceptPCM(&p,n);
        memcpy(p.bytes+p.partial,(unsigned char*)data+n,sizeof data-n);
        txAcceptPCM(&p,sizeof data-n);
        assert(txPendingPCM(&p)==TXBlock);
        txRenderPCM(&p,output,TXBlock);
        assert(!memcmp(data,output,sizeof data));
        assert(!txPendingPCM(&p));
    }
    puts("PASS partial FIFO reads, stereo ordering, ring and unsigned counter wrap");
    float damaged[2][2]={{INFINITY,NAN},{-1000.f,1000.f}};
    memcpy(p.bytes,damaged,sizeof damaged);
    txAcceptPCM(&p,sizeof damaged);txRenderPCM(&p,output,TXBlock);
    assert(!output[0][0] && !output[0][1] && output[1][0]==-1.f && output[1][1]==1.f);
    for(unsigned i=2;i<TXBlock;i++)assert(!output[i][0]&&!output[i][1]);
    for(unsigned i=0;i<50;i++){
        memcpy(p.bytes,data,sizeof data);txAcceptPCM(&p,sizeof data);
    }
    assert(txPendingPCM(&p)==TXCapacity);
    txRenderPCM(&p,output,TXBlock);
    assert(txPendingPCM(&p)==2*TXBlock && !memcmp(data,output,sizeof data));
    AudioBufferList mono={1,{{1,4,output}}};
    assert(txRenderSpeaker(0,NULL,NULL,NULL,&mono,NULL,&p)==kAudioDeviceUnsupportedFormatError && p.failed);
    puts("PASS underrun zeros, bounded backlog, nonfinite samples and unsupported layout");
}
#define wait_until(expr) do {for(unsigned attempt=0;attempt<1200 && !(expr);++attempt)usleep(3000);assert(expr);}while(0)
#include "../portal/mac/AppPlayback.h"

static void marker(int box,int pid){
    int fd=openat(box,".marker",O_CREAT|O_EXCL|O_WRONLY,0600);
    assert(fd>=0 && dprintf(fd,"%d\n",pid)>0 && !close(fd));
    assert(!renameat(box,".marker",box,"active"));
}
static void appOwner(void){
    device=42;
    char path[]="/tmp/tx-window-XXXXXX";
    assert(mkdtemp(path));
    int portal=open(path,O_RDONLY|O_DIRECTORY);
    assert(portal>=0 && txAudioFolder(path)<0);
    assert(!symlinkat(".",portal,"audio") && txAudioFolder(path)<0);
    assert(!unlinkat(portal,"audio",0));
    assert(!mkdirat(portal,"audio",0700));
    int box=txAudioFolder(path);
    assert(box>=0 && !mkfifoat(box,"playback",0600));
    assert(!symlinkat("playback",box,"active") && !txAppOwns(box,path));
    marker(box,getpid());
    assert(txAppOwns(box,path));
    assert(!fchmod(box,0755) && !txAppOwns(box,path) && !fchmod(box,0700));
    assert(!fchmodat(box,"active",0644,0) && !txAppOwns(box,path) && !fchmodat(box,"active",0600,0));
    assert(!linkat(box,"active",box,"active2",0) && !txAppOwns(box,path));
    assert(!unlinkat(box,"active2",0) && txAppOwns(box,path));
    marker(box,getpid()+1);
    assert(!txAppOwns(box,path));
    unsigned prev=destroy,samples=left;
    txAppStartPlayback(path);
    usleep(50000);
    assert(txAppPlaying && faccessat(box,"playback-ready",F_OK,0));
    marker(box,getpid());
    wait_until(!faccessat(box,"playback-ready",F_OK,0));
    txAppStartPlayback(path); // repeated scans and tray reopens keep a single reader
    assert(!running);
    int fd=openat(box,"playback",O_WRONLY|O_NONBLOCK);
    float data[TXBlock][2];
    for(int i=0;i<TXBlock;i++){data[i][0]=.25;data[i][1]=-.5;}
    assert(fd>=0 && write(fd,data,sizeof data)==(ssize_t)sizeof data && !close(fd));
    wait_until(left==samples+TXBlock && right==left);
    puts("PASS private marker ownership, late registration, one idle and active app reader");
    marker(box,getpid()+1);
    wait_until(!txAppPlaying);
    assert(!running && destroy==prev+1);
    // The publisher owns cleanup of a withdrawn or superseded marker.
    assert(!faccessat(box,"playback-ready",F_OK,0) && !unlinkat(box,"playback-ready",0));
    assert(openat(box,"playback",O_NONBLOCK|O_WRONLY)<0 && errno==ENXIO);
    marker(box,getpid());
    txAppStartPlayback(path);
    wait_until(!faccessat(box,"playback-ready",F_OK,0));
    assert(!renameat(portal,"audio",portal,"retired") && !mkdirat(portal,"audio",0700));
    wait_until(!txAppPlaying);
    assert(!txAppOwns(box,path) && !running && destroy==prev+2);
    assert(!unlinkat(portal,"audio",AT_REMOVEDIR) && !renameat(portal,"retired",portal,"audio"));
    assert(!unlinkat(box,"playback-ready",0));
    puts("PASS mismatched PID and directory replacement retire old IOProc and close FIFO");
    txAppStartPlayback(path);
    wait_until(!faccessat(box,"playback-ready",F_OK,0));
    txAppStopPlayback();
    wait_until(!txAppPlaying);
    assert(!running && destroy==prev+3 && faccessat(box,"playback-ready",F_OK,0));
    txAppStartPlayback(path);
    assert(!txAppPlaying && openat(box,"playback",O_NONBLOCK|O_WRONLY)<0 && errno==ENXIO);
    assert(!unlinkat(box,"active",0) && !unlinkat(box,"playback",0));
    close(box);
    assert(!unlinkat(portal,"audio",AT_REMOVEDIR));
    close(portal);
    assert(!rmdir(path));
    puts("PASS stop removes owned readiness and blocks reattachment during termination");
}
int main(void){
    buffers();
    AudioDeviceID dev=0;
    rate=44100;assert(!txSpeaker(&dev));rate=48000;
    model="Other Speaker";assert(!txSpeaker(&dev));model="ApfelkernAudio";assert(txSpeaker(&dev));
    char path[]="/tmp/tx-playback-XXXXXX";
    assert(mkdtemp(path));
    int box=open(path,O_RDONLY|O_DIRECTORY);
    assert(box>=0);
    int fd=openat(box,"active",O_CREAT|O_WRONLY,0600);assert(fd>=0);close(fd);
    fd=openat(box,"playback",O_CREAT|O_WRONLY,0600);assert(fd>=0);close(fd);
    txStartPlayback(box);assert(faccessat(box,"playback-ready",F_OK,0));
    unlinkat(box,"playback",0);
    assert(!mkfifoat(box,"playback",0600));
    struct stat st;assert(!fstatat(box,"playback",&st,0));
    assert(!fchmodat(box,"playback",0666,0) && !txPlaybackPipe(box,&st));
    assert(!fchmodat(box,"playback",0600,0) && txPlaybackPipe(box,&st));
    struct stat fdStat=st;
    ++fdStat.st_dev;
    assert(txPlaybackEndpoint(&fdStat,&st)); // raw vs guest device id
    assert(!txPlaybackPipe(box,&fdStat));    // path vs path remains strict
    ++fdStat.st_ino;assert(!txPlaybackEndpoint(&fdStat,&st));
    fdStat=st;++fdStat.st_nlink;assert(!txPlaybackEndpoint(&fdStat,&st));
    puts("PASS unsafe endpoint, swapped inode, hard link, incompatible output and guest FIFO device translation checks");
    pthread_t worker;
    assert(!pthread_create(&worker,NULL,txPlaybackThread,(void *)(intptr_t)box));
    wait_until(!faccessat(box,"playback-ready",F_OK,0));
    fd=openat(box,"playback-ready",O_RDONLY);
    char tag[4]={0};assert(fd>=0 && read(fd,tag,4)==3 && !strcmp(tag,"v1\n"));close(fd);
    assert(!starts && !running);
    float data[512][2];for(int i=0;i<512;i++){data[i][0]=.25;data[i][1]=-.5;}
    for(unsigned i=1;i<=2;i++){
        fd=openat(box,"playback",O_WRONLY|O_NONBLOCK);assert(fd>=0);
        assert(write(fd,data,511)==511);usleep(200);
        assert(write(fd,(char*)data+511,sizeof(data)-511)==(ssize_t)sizeof(data)-511);
        close(fd);
        wait_until(stops==i);
        assert(starts==i && left==i*512 && right==left);
    }
    puts("PASS real nonblocking FIFO, marker, synthetic speaker callback, idle stop and second writer");
    freeze=1;
    fd=openat(box,"playback",O_WRONLY|O_NONBLOCK);assert(fd>=0);
    assert(write(fd,data,sizeof data)==(ssize_t)sizeof data);close(fd);
    wait_until(destroy==1);
    assert(stops==3 && starts==3 && faccessat(box,"playback-ready",F_OK,0));
    freeze=0;
    wait_until(!faccessat(box,"playback-ready",F_OK,0));
    device=0;
    wait_until(destroy==2);
    assert(faccessat(box,"playback-ready",F_OK,0));
    unlinkat(box,"active",0);assert(!pthread_join(worker,NULL));
    unlinkat(box,"playback",0);close(box);assert(!rmdir(path));
    puts("PASS stalled callback, removal and recovery of readiness marker, device loss, shutdown");
    appOwner();
}

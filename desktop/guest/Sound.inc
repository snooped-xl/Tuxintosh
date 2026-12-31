// SPDX-License-Identifier: GPL-3.0-or-later
// Observe the default Mac speaker's controls. No IOProc or PCM capture.
#include "Speaker.h"
#include <math.h>
static const AudioObjectPropertyAddress txOutputLevel={
    kAudioDevicePropertyVolumeScalar,kAudioObjectPropertyScopeOutput,kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress txOutputMute={
    kAudioDevicePropertyMute,kAudioObjectPropertyScopeOutput,kAudioObjectPropertyElementMain};
static dispatch_source_t txSoundChanges;
static dispatch_source_t txSoundFallback;
static OSStatus txAudioChanged(AudioObjectID device, UInt32 count,
                               const AudioObjectPropertyAddress *addrs,void *unused) {
    (void)device;(void)count;(void)addrs;(void)unused;
    dispatch_source_merge_data(txSoundChanges,1);
    return noErr;
}
static void txSendControls(int box) {
    static AudioDeviceID current=0;
    static int last=-1,lastMute=-1;
    AudioDeviceID device=0;
    if (!txGetControl(kAudioObjectSystemObject,&txDefaultOut,&device,sizeof device) || !device)return;
    if(device!=current){
        if(current){
            AudioObjectRemovePropertyListener(current,&txOutputLevel,txAudioChanged,NULL);
            AudioObjectRemovePropertyListener(current,&txOutputMute,txAudioChanged,NULL);
        }
        current=device;
        AudioObjectAddPropertyListener(device,&txOutputLevel,txAudioChanged,NULL);
        AudioObjectAddPropertyListener(device,&txOutputMute,txAudioChanged,NULL);
        last=-1;
    }
    Float32 scalar=0;
    UInt32 mute=0;
    if(!txGetControl(device,&txOutputLevel,&scalar,sizeof scalar) || !isfinite(scalar) ||
       !txGetControl(device,&txOutputMute,&mute,sizeof mute))return;
    int level=(int)lroundf(fminf(1.f,fmaxf(0.f,scalar))*1000000.f);
    struct stat st;
    if(last==level && lastMute==!!mute && !fstatat(box,"sound.json",&st,AT_SYMLINK_NOFOLLOW)
       && S_ISREG(st.st_mode))return;
    char data[96];
    int n=snprintf(data,sizeof data,"{\"v\":1,\"volume\":%d.%06d,\"mute\":%s}\n",
                   level/1000000,level%1000000,mute?"true":"false");
    if(n<=0 || (size_t)n>=sizeof data)return;
    const char *tmp=".sound-stage";
    unlinkat(box,tmp,0);
    int fd=openat(box,tmp,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0)return;
    BOOL sent=transfer(fd,data,(size_t)n,YES);
    if(close(fd) || !sent || renameat(box,tmp,box,"sound.json")){
        unlinkat(box,tmp,0);
        return;
    }
    last=level;lastMute=!!mute;
}
static void txWatchOutput(int box){
    // The serial queue keeps a slow or restarting audio daemon off AppKit.
    dispatch_queue_t q=dispatch_queue_create("org.tuxintosh.sound",DISPATCH_QUEUE_SERIAL);
    txSoundChanges=dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD,0,0,q);
    dispatch_source_set_event_handler(txSoundChanges,^{txSendControls(box);});
    dispatch_resume(txSoundChanges);
    dispatch_async(q,^{
        AudioObjectAddPropertyListener(kAudioObjectSystemObject,&txDefaultOut,txAudioChanged,NULL);
        txSendControls(box);
    });
    // Resync if the device is replaced, starts late or drops notifications.
    txSoundFallback=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,q);
    dispatch_source_set_timer(txSoundFallback,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),NSEC_PER_SEC,75000000);
    dispatch_source_set_event_handler(txSoundFallback,^{txSendControls(box);});
    dispatch_resume(txSoundFallback);
}

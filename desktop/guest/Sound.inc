// SPDX-License-Identifier: GPL-3.0-or-later
// Observe the default Mac speaker's controls. No IOProc or PCM capture.
#include "Speaker.h"
#include <math.h>
static const AudioObjectPropertyAddress txOutputLevel={
    kAudioDevicePropertyVolumeScalar,kAudioObjectPropertyScopeOutput,kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress txOutputMute={
    kAudioDevicePropertyMute,kAudioObjectPropertyScopeOutput,kAudioObjectPropertyElementMain};
// The Tuxintosh speaker plug-in exposes its master controls as AudioControl
// objects 4 and 5. Newer macOS HAL builds synthesize device properties, older
// ones do not. Read and write both so the HUD sync works on every build.
static const AudioObjectPropertyAddress txVolScalarControl={
    kAudioLevelControlPropertyScalarValue,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress txMuteControl={
    kAudioBooleanControlPropertyValue,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
static dispatch_source_t txSoundChanges;
static dispatch_source_t txSoundFallback;
static dispatch_source_t txHostSoundTimer;
static int txLastLevel=-1, txLastMute=-1;
static dev_t txHostDev;
static ino_t txHostIno;
static struct timespec txHostMtime;
static OSStatus txAudioChanged(AudioObjectID device, UInt32 count,
                               const AudioObjectPropertyAddress *addrs,void *unused) {
    (void)device;(void)count;(void)addrs;(void)unused;
    dispatch_source_merge_data(txSoundChanges,1);
    return noErr;
}
static AudioDeviceID txSoundDevice(void) {
    static AudioDeviceID current=0;
    AudioDeviceID device=0;
    if (!txGetControl(kAudioObjectSystemObject,&txDefaultOut,&device,sizeof device) || !device)return 0;
    if(device!=current){
        if(current){
            AudioObjectRemovePropertyListener(current,&txOutputLevel,txAudioChanged,NULL);
            AudioObjectRemovePropertyListener(current,&txOutputMute,txAudioChanged,NULL);
            AudioObjectRemovePropertyListener(4,&txVolScalarControl,txAudioChanged,NULL);
            AudioObjectRemovePropertyListener(5,&txMuteControl,txAudioChanged,NULL);
        }
        current=device;
        AudioObjectAddPropertyListener(device,&txOutputLevel,txAudioChanged,NULL);
        AudioObjectAddPropertyListener(device,&txOutputMute,txAudioChanged,NULL);
        AudioObjectAddPropertyListener(4,&txVolScalarControl,txAudioChanged,NULL);
        AudioObjectAddPropertyListener(5,&txMuteControl,txAudioChanged,NULL);
        txLastLevel=-1;txLastMute=-1;
        // Re-apply host-sound.json whenever CoreAudio attaches or switches devices
        // so the guest adopts PipeWire's current volume instead of bouncing to 0.75.
        txHostIno=0;
    }
    return device;
}
static void txApplyHostSound(int box) {
    struct stat st;
    if(fstatat(box,"host-sound.json",&st,AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
       st.st_size<=0 || st.st_size>512)return;
    if(txHostIno && st.st_dev==txHostDev && st.st_ino==txHostIno &&
       st.st_mtimespec.tv_sec==txHostMtime.tv_sec && st.st_mtimespec.tv_nsec==txHostMtime.tv_nsec)return;
    int fd=openat(box,"host-sound.json",O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return;
    char buf[513];
    ssize_t n=read(fd,buf,sizeof buf-1);
    struct stat fst;
    BOOL ok=!fstat(fd,&fst) && S_ISREG(fst.st_mode) && n>0 && n<=(ssize_t)512;
    close(fd);
    if(!ok)return;
    txHostDev=fst.st_dev;txHostIno=fst.st_ino;txHostMtime=fst.st_mtimespec;
    NSData *raw=[NSData dataWithBytes:buf length:(NSUInteger)n];
    id obj=[NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
    if(![obj isKindOfClass:NSDictionary.class] || ![obj[@"v"] isEqual:@1])return;
    id volObj=obj[@"volume"], muteObj=obj[@"mute"];
    if(![volObj isKindOfClass:NSNumber.class] || ![muteObj isKindOfClass:NSNumber.class])return;
    float vol=fminf(1.f,fmaxf(0.f,[volObj floatValue]));
    if(!isfinite(vol))return;
    UInt32 mute=[muteObj boolValue] ? 1 : 0;
    AudioDeviceID device=txSoundDevice();
    if(!device)return;
    int level=(int)lroundf(vol*1000000.f);
    // Record target before CoreAudio notifies back so we don't echo a host
    // hotkey change into sound.json and trigger a feedback loop.
    txLastLevel=level;txLastMute=(int)mute;
    Float32 scalar=(Float32)level/1000000.f;
    if(AudioObjectSetPropertyData(device,&txOutputLevel,0,NULL,sizeof scalar,&scalar))
        (void)AudioObjectSetPropertyData(4,&txVolScalarControl,0,NULL,sizeof scalar,&scalar);
    if(AudioObjectSetPropertyData(device,&txOutputMute,0,NULL,sizeof mute,&mute))
        (void)AudioObjectSetPropertyData(5,&txMuteControl,0,NULL,sizeof mute,&mute);
}
static BOOL txReadLevel(AudioDeviceID device,Float32 *scalar) {
    if(txGetControl(device,&txOutputLevel,scalar,sizeof *scalar))return YES;
    return txGetControl(4,&txVolScalarControl,scalar,sizeof *scalar);
}
static BOOL txReadMute(AudioDeviceID device,UInt32 *mute) {
    if(txGetControl(device,&txOutputMute,mute,sizeof *mute))return YES;
    return txGetControl(5,&txMuteControl,mute,sizeof *mute);
}
static void txSendControls(int box) {
    AudioDeviceID device=txSoundDevice();
    if(!device)return;
    if(!txHostIno)txApplyHostSound(box);
    Float32 scalar=0;
    UInt32 mute=0;
    if(!txReadLevel(device,&scalar) || !isfinite(scalar) ||
       !txReadMute(device,&mute))return;
    int level=(int)lroundf(fminf(1.f,fmaxf(0.f,scalar))*1000000.f);
    struct stat st;
    if(txLastLevel==level && txLastMute==!!mute && !fstatat(box,"sound.json",&st,AT_SYMLINK_NOFOLLOW)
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
    txLastLevel=level;txLastMute=!!mute;
}
static void txWatchOutput(int box){
    // The serial queue keeps a slow or restarting audio daemon off AppKit.
    dispatch_queue_t q=dispatch_queue_create("org.tuxintosh.sound",DISPATCH_QUEUE_SERIAL);
    txSoundChanges=dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD,0,0,q);
    dispatch_source_set_event_handler(txSoundChanges,^{txSendControls(box);});
    dispatch_resume(txSoundChanges);
    dispatch_async(q,^{
        AudioObjectAddPropertyListener(kAudioObjectSystemObject,&txDefaultOut,txAudioChanged,NULL);
        txApplyHostSound(box);
        txSendControls(box);
    });
    // Fast poll for host-driven volume/mute updates (hardware keys, output switch).
    txHostSoundTimer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,q);
    dispatch_source_set_timer(txHostSoundTimer,dispatch_time(DISPATCH_TIME_NOW,80000000),80000000,20000000);
    dispatch_source_set_event_handler(txHostSoundTimer,^{txApplyHostSound(box);});
    dispatch_resume(txHostSoundTimer);
    // Resync if the device is replaced, starts late or drops notifications.
    txSoundFallback=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,q);
    dispatch_source_set_timer(txSoundFallback,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),NSEC_PER_SEC,75000000);
    dispatch_source_set_event_handler(txSoundFallback,^{txSendControls(box);});
    dispatch_resume(txSoundFallback);
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#import <CoreAudio/CoreAudio.h>
static const AudioObjectPropertyAddress txDefaultOut={
    kAudioHardwarePropertyDefaultOutputDevice,kAudioObjectPropertyScopeGlobal,kAudioObjectPropertyElementMain};
static BOOL txGetControl(AudioObjectID device,const AudioObjectPropertyAddress *addr,void *out,UInt32 bytes) {
    UInt32 size=bytes;
    return !AudioObjectGetPropertyData(device,addr,0,NULL,&size,out) && size==bytes;
}

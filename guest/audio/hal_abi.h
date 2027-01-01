// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: x86_64 Darwin ABI for just this HAL plug-in. Names, sizes and
// values from the public CoreAudio AudioHardware, AudioServerPlugIn and
// CoreAudioTypes interfaces, CoreFoundation CFPlugInCOM, Darwin fcntl, socket,
// mach_time and pthread. Selector values cross-checked against the public
// objc2-core-audio and objc2-core-audio-types 0.3.2 bindings. No SDK needed.
#pragma once

typedef __SIZE_TYPE__ size_t;
typedef __INT16_TYPE__ int16_t;
typedef __UINT32_TYPE__ UInt32;
typedef __UINT64_TYPE__ UInt64;
typedef __INT32_TYPE__ pid_t, OSStatus, HRESULT;
typedef unsigned char Boolean;
typedef UInt32 ULONG, AudioClassID, AudioObjectID, AudioChannelLabel;
typedef UInt32 AudioObjectPropertySelector, AudioObjectPropertyScope, AudioObjectPropertyElement;
typedef float Float32;
typedef double Float64;
typedef _Bool bool;
typedef void* LPVOID;
#define NULL ((void*)0)
#define true 1
#define false 0
#define offsetof(t, m) __builtin_offsetof(t, m)
#define O_WRONLY 1
#define O_CLOEXEC 0x1000000
#define SOL_SOCKET 0xffff
#define SO_NOSIGPIPE 0x1022
#define S_OK 0
#define E_NOINTERFACE ((HRESULT)0x80004002)

typedef struct { long signature; char opaque[56]; } pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER {0x32aaaba7, {0}}
typedef struct { UInt32 numer, denom; } mach_timebase_info_data_t;
extern int pthread_mutex_lock(pthread_mutex_t*);
extern int pthread_mutex_unlock(pthread_mutex_t*);
extern int mach_timebase_info(mach_timebase_info_data_t*);
extern UInt64 mach_absolute_time(void);
extern int open(const char*, int, ...);
extern long read(int, void*, size_t);
extern long write(int, const void*, size_t);
extern int close(int);
extern int socket(int, int, int);
extern int connect(int, const void*, UInt32);
extern int fcntl(int, int, ...);
extern long send(int, const void*, size_t, int);
extern long recv(int, void*, size_t, int);
extern int setsockopt(int, int, int, const void*, UInt32);
extern void* memcpy(void*, const void*, size_t);
extern void* memset(void*, int, size_t);
extern float log10f(float);
extern float powf(float, float);

typedef const void *CFStringRef, *CFDictionaryRef, *CFAllocatorRef, *CFUUIDRef;
typedef struct { unsigned char bytes[16]; } REFIID;
extern Boolean CFEqual(const void*, const void*);
extern void CFRelease(const void*);
extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char*, UInt32);
extern CFUUIDRef CFUUIDCreateFromUUIDBytes(CFAllocatorRef, REFIID);
extern CFUUIDRef CFUUIDGetConstantUUIDWithBytes(CFAllocatorRef, unsigned char, unsigned char,
    unsigned char, unsigned char, unsigned char, unsigned char, unsigned char, unsigned char,
    unsigned char, unsigned char, unsigned char, unsigned char, unsigned char, unsigned char,
    unsigned char, unsigned char);
#define CFSTR(s) ((CFStringRef)__builtin___CFStringMakeConstantString(s))
#define IUnknownUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0,0,0,0,0,0,0,0,0xc0,0,0,0,0,0,0,0x46)
#define kAudioServerPlugInDriverInterfaceUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0xee,0xa5,0x77,0x3d,0xcc,0x43,0x49,0xf1,0x8e,0,0x8f,0x96,0xe7,0xd2,0x3b,0x17)
#define kAudioServerPlugInTypeUUID CFUUIDGetConstantUUIDWithBytes(NULL, \
    0x44,0x3a,0xba,0xb8,0xe7,0xb3,0x49,0x1a,0xb9,0x85,0xbe,0xb9,0x18,0x70,0x30,0xdb)

typedef struct { UInt32 mSelector, mScope, mElement; } AudioObjectPropertyAddress;
typedef struct { Float64 minimum, maximum; } AudioValueRange;
typedef struct {
  Float64 mSampleRate;
  UInt32 mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket;
  UInt32 mBytesPerFrame, mChannelsPerFrame, mBitsPerChannel, mReserved;
} AudioStreamBasicDescription;
typedef struct { AudioStreamBasicDescription format; AudioValueRange rates; } AudioStreamRangedDescription;
typedef struct { AudioChannelLabel mChannelLabel; UInt32 flags; Float32 coords[3]; } AudioChannelDescription;
typedef struct {
  UInt32 mChannelLayoutTag, bitmap, mNumberChannelDescriptions;
  AudioChannelDescription mChannelDescriptions[];
} AudioChannelLayout;
typedef struct DriverVTable AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface** AudioServerPlugInDriverRef;
typedef struct ClientInfo AudioServerPlugInClientInfo;
// AudioTimeStamp and the leading fields of AudioServerPlugInIOCycleInfo.
// The probe reports only relative timing and a count of overdue cycles.
typedef struct {
  Float64 sample;
  UInt64 host;
  Float64 rate;
  UInt64 wordClock;
  unsigned char smpte[24];
  UInt32 flags, reserved;
} AudioTimeStamp;
typedef struct {
  UInt64 counter;
  UInt32 nominalFrames;
  AudioTimeStamp now, input, output;
} AudioServerPlugInIOCycleInfo;
_Static_assert(sizeof(AudioTimeStamp) == 64 && offsetof(AudioServerPlugInIOCycleInfo, output) == 144,
               "IO cycle timestamp ABI");
typedef const struct HostVTable* AudioServerPlugInHostRef;
struct HostVTable {
  OSStatus (*PropertiesChanged)(AudioServerPlugInHostRef, AudioObjectID, UInt32,
                                const AudioObjectPropertyAddress*);
};
_Static_assert(sizeof(AudioStreamBasicDescription) == 40, "stream ABI");
_Static_assert(sizeof(AudioStreamRangedDescription) == 56, "range ABI");
_Static_assert(sizeof(AudioChannelDescription) == 20, "channel ABI");

enum {
  kAudioBooleanControlClassID = 'togl',
  kAudioBooleanControlPropertyValue = 'bcvl',
  kAudioChannelLabel_Left = 1, kAudioChannelLabel_Right = 2,
  kAudioChannelLabel_LeftSurround = 5, kAudioChannelLabel_RightSurround = 6,
  kAudioChannelLabel_Mono = 42,
  kAudioChannelLayoutTag_UseChannelDescriptions = 0,
  kAudioControlPropertyElement = 'celm',
  kAudioControlPropertyScope = 'cscp',
  kAudioDeviceClassID = 'adev',
  kAudioDevicePropertyAvailableNominalSampleRates = 'nsr#',
  kAudioDevicePropertyBufferFrameSize = 'fsiz',
  kAudioDevicePropertyBufferFrameSizeRange = 'fsz#',
  kAudioDevicePropertyClockDomain = 'clkd',
  kAudioDevicePropertyClockIsStable = 'cstb',
  kAudioDevicePropertyDeviceCanBeDefaultDevice = 'dflt',
  kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = 'sflt',
  kAudioDevicePropertyDeviceIsAlive = 'livn',
  kAudioDevicePropertyDeviceIsRunning = 'goin',
  kAudioDevicePropertyDeviceUID = 'uid ',
  kAudioDevicePropertyIsHidden = 'hidn',
  kAudioDevicePropertyLatency = 'ltnc',
  kAudioDevicePropertyModelUID = 'muid',
  kAudioDevicePropertyNominalSampleRate = 'nsrt',
  kAudioDevicePropertyPreferredChannelLayout = 'srnd',
  kAudioDevicePropertyPreferredChannelsForStereo = 'dch2',
  kAudioDevicePropertyRelatedDevices = 'akin',
  kAudioDevicePropertySafetyOffset = 'saft',
  kAudioDevicePropertyStreams = 'stm#',
  kAudioDevicePropertyTransportType = 'tran',
  kAudioDevicePropertyZeroTimeStampPeriod = 'ring',
  kAudioDeviceTransportTypeBuiltIn = 'bltn',
  kAudioDeviceTransportTypeVirtual = 'virt',
  kAudioDeviceUnsupportedFormatError = '!dat',
  kAudioFormatFlagIsFloat = 1,
  kAudioFormatFlagIsPacked = 8,
  kAudioFormatFlagsNativeEndian = 0,
  kAudioFormatLinearPCM = 'lpcm',
  kAudioHardwareBadObjectError = '!obj',
  kAudioHardwareBadPropertySizeError = '!siz',
  kAudioHardwareIllegalOperationError = 'nope',
  kAudioHardwareNoError = 0,
  kAudioHardwareUnknownPropertyError = 'who?',
  kAudioHardwareUnsupportedOperationError = 'unop',
  kAudioLevelControlClassID = 'levl',
  kAudioLevelControlPropertyConvertDecibelsToScalar = 'lcds',
  kAudioLevelControlPropertyConvertScalarToDecibels = 'lcsd',
  kAudioLevelControlPropertyDecibelRange = 'lcdr',
  kAudioLevelControlPropertyDecibelValue = 'lcdv',
  kAudioLevelControlPropertyScalarValue = 'lcsv',
  kAudioMuteControlClassID = 'mute',
  kAudioObjectClassID = 'aobj',
  kAudioObjectPlugInObject = 1,
  kAudioObjectPropertyBaseClass = 'bcls',
  kAudioObjectPropertyClass = 'clas',
  kAudioObjectPropertyControlList = 'ctrl',
  kAudioObjectPropertyElementMain = 0,
  kAudioObjectPropertyManufacturer = 'lmak',
  kAudioObjectPropertyName = 'lnam',
  kAudioObjectPropertyOwnedObjects = 'ownd',
  kAudioObjectPropertyOwner = 'stdv',
  kAudioObjectPropertyScopeGlobal = 'glob',
  kAudioObjectPropertyScopeInput = 'inpt',
  kAudioObjectPropertyScopeOutput = 'outp',
  kAudioObjectUnknown = 0,
  kAudioPlugInClassID = 'aplg',
  kAudioPlugInPropertyBoxList = 'box#',
  kAudioPlugInPropertyDeviceList = 'dev#',
  kAudioPlugInPropertyResourceBundle = 'rsrc',
  kAudioPlugInPropertyTranslateUIDToBox = 'uidb',
  kAudioPlugInPropertyTranslateUIDToDevice = 'uidd',
  kAudioServerPlugInIOOperationReadInput = 'read',
  kAudioServerPlugInIOOperationWriteMix = 'rite',
  kAudioStreamClassID = 'astr',
  kAudioStreamPropertyAvailablePhysicalFormats = 'pfta',
  kAudioStreamPropertyAvailableVirtualFormats = 'sfma',
  kAudioStreamPropertyDirection = 'sdir',
  kAudioStreamPropertyIsActive = 'sact',
  kAudioStreamPropertyLatency = 'ltnc',
  kAudioStreamPropertyPhysicalFormat = 'pft ',
  kAudioStreamPropertyStartingChannel = 'schn',
  kAudioStreamPropertyTerminalType = 'term',
  kAudioStreamPropertyVirtualFormat = 'sfmt',
  kAudioStreamTerminalTypeMicrophone = 'micr',
  kAudioStreamTerminalTypeSpeaker = 'spkr',
  kAudioVolumeControlClassID = 'vlme'
};

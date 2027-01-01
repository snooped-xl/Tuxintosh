// SPDX-License-Identifier: GPL-3.0-or-later

// Tuxintosh: macOS audio branch of guest/audio/idroid_audio.c from
// tiann/iDroid 0318f3a5ea842a37cb8cc779f2373659717581d6. The HAL supplies
// interleaved stereo floats. Send its mix to the speaker, never to disk.
// The input has independent IO and never opens for speaker playback.
#include "hal_abi.h"

enum { kObjPlugIn = kAudioObjectPlugInObject, kObjDevice = 2, kObjStream = 3, kObjVolume = 4, kObjMute = 5, kObjInput = 6, kObjMic = 7 };
enum { kSpeaker, kInput, kFirstNamedInput, kDeviceCount = kFirstNamedInput + 16 };

#define kMicUID CFSTR("ApfelkernMicrophone")
#define kDeviceUID CFSTR("Speaker")
#define kSampleRate 48000.0
#define kChannels 2
#define kMaxSpeakerChannels 4
#define kBytesPerFrame (kChannels * sizeof(Float32))
// The device's clock: a time stamp every kPeriodFrames, counted from when IO started.
#define kPeriodFrames 4800
#define kMinBufferFrames 64
#define kMaxBufferFrames 4096
#define kDefaultBufferFrames 512
#define kMinVolumeDB (-96.0f)
#define kMaxVolumeDB (0.0f)

static AudioServerPlugInHostRef gHost;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static UInt32 gRefCount;
static UInt32 gIOClients[kDeviceCount];       // guarded by gLock
static UInt64 gAnchorHostTime[kDeviceCount];  // guarded by gLock: host time of sample 0
static UInt64 gPeriods[kDeviceCount];         // guarded by gLock: time stamps given so far
static Float64 gHostTicksPerFrame;
static int gSpeaker = -1;          // /dev/idroid-audio
static _Atomic(float) gVolume = 0.75f;  // Tuxintosh: read without a lock in WriteMix
static _Atomic(bool) gMuted = false;
// When standalone Tuxintosh DE syncs the host PipeWire hardware sink 1:1 with
// CoreAudio volume/mute, pass unity-gain PCM here to avoid double attenuation.
static _Atomic(bool) gHostMixer = false;
static void refresh_host_mixer(void) {
  // coreaudiod runs as guest _coreaudiod (UID 202), which cannot traverse the
  // user's 0700 TuxBridge cache directory. Prefer the world-readable marker in
  // /Library/Application Support/Apfelkern (same directory as mic-list.bin).
  int fd = open("/Library/Application Support/Apfelkern/host-mixer",
                O_CLOEXEC | 0x100 /* O_NOFOLLOW */ | 4 /* O_NONBLOCK */);
  if (fd < 0) {
    fd = open("/Users/darwin/Library/Caches/Apfelkern/TuxBridge/host-mixer",
              O_CLOEXEC | 0x100 /* O_NOFOLLOW */ | 4 /* O_NONBLOCK */);
  }
  if (fd >= 0) {
    close(fd);
    gHostMixer = true;
  } else {
    gHostMixer = false;
  }
}
static UInt32 gBufferFrames[kDeviceCount] = {kDefaultBufferFrames, kDefaultBufferFrames};  // guarded by gLock

// Tuxintosh: keep the original float mix all the way to PulseAudio. Converting
// quiet samples to integer PCM here can discard them before the final mix.
static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = kChannels * 4,
    .mFramesPerPacket = 1,
    .mBytesPerFrame = kChannels * 4,
    .mChannelsPerFrame = kChannels,
    .mBitsPerChannel = 32,
};

static const AudioStreamBasicDescription kInputFormat = {
    .mSampleRate = kSampleRate,
    .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
    .mBytesPerPacket = 4, .mFramesPerPacket = 1, .mBytesPerFrame = 4,
    .mChannelsPerFrame = 1, .mBitsPerChannel = 32,
};

// Tuxintosh: local sequenced packets keep each block float-aligned. The HAL
// serializes this device's IO cycles between StartIO and StopIO. No waits,
// allocation, or logging on the real-time thread.
enum { kPacketFrames = 480, kDontWait = 0x80 };
// One socket, FIFO and clock per input. A client selecting two devices
// must never drain, replace or retain a packet from a different source.
typedef struct {
  int fd;
  Float32 samples[kPacketFrames];
  UInt32 next, end, untilPing;
} InputState;
static InputState gInput[kDeviceCount];
typedef struct { char uid[32], label[128]; } InputInfo;
_Static_assert(sizeof(InputInfo)==160, "microphone list record");
static InputInfo gInfo[kDeviceCount];
static AudioObjectID kDevices[kDeviceCount] = {kObjDevice,kObjInput};
static UInt32 gDeviceCount = kFirstNamedInput;
static void inventory(void) {
  int fd=open("/Library/Application Support/Apfelkern/mic-list.bin",
              O_CLOEXEC | 0x100 /* O_NOFOLLOW */ | 4 /* O_NONBLOCK */);
  gDeviceCount=kFirstNamedInput;
  if(fd<0)return;
  while(gDeviceCount<kDeviceCount) {
    InputInfo* info=&gInfo[gDeviceCount];
    if(read(fd,info,sizeof *info)!=sizeof *info || !info->label[0] || info->label[127] ||
       info->uid[31] || info->uid[0]!='M')break;
    CFStringRef label=CFStringCreateWithCString(NULL,info->label,0x08000100);
    if(!label)break;
    CFRelease(label);
    kDevices[gDeviceCount]=kObjInput+2*(gDeviceCount-kInput);
    gBufferFrames[gDeviceCount]=kDefaultBufferFrames;
    ++gDeviceCount;
  }
  close(fd);
}
static int input_index(AudioObjectID object) {
  if(object<kObjInput || (object-kObjInput)/2>=gDeviceCount-kInput)return -1;
  return kInput+(int)((object-kObjInput)/2);
}
static int device_index(AudioObjectID device) {
  if(device==kObjDevice)return kSpeaker;
  return (device&1) ? -1 : input_index(device);
}
static CFStringRef mic_uid(int index) {
  return index==kInput ? kMicUID : CFStringCreateWithCString(NULL,gInfo[index].uid,0x08000100);
}

static int open_input(void) {
  static const struct { unsigned char size, family; char path[104]; } addr =
      {2 + sizeof("/Library/Application Support/Apfelkern/mic.sock"), 1,
       "/Library/Application Support/Apfelkern/mic.sock"};
  int fd = socket(1, 5, 0); // AF_LOCAL, SOCK_SEQPACKET
  if (fd < 0) return -1;
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  if (fcntl(fd, 2, 1) || fcntl(fd, 4, 4) || connect(fd, &addr, addr.size)) {
    close(fd);
    return -1;
  }
  return fd;
}

static void read_input(int index, Float32* dst, UInt32 frames) {
  InputState* mic=&gInput[index];
  if (!dst || !frames) return;
  if (mic->fd >= 0) {
    if (!mic->untilPing) {
      const char* request=index==kInput ? "R" : gInfo[index].uid;
      const int length=index==kInput ? 1 : 32;
      if(send(mic->fd,request,length,kDontWait)==length)mic->untilPing=4800;
    }
    mic->untilPing = mic->untilPing > frames ? mic->untilPing - frames : 0;
    while (frames) {
      if (mic->next == mic->end) {
        long n = recv(mic->fd, mic->samples, sizeof mic->samples, kDontWait);
        if (n <= 0 || n % 4) break;
        mic->next = 0;
        mic->end = (UInt32)n / 4;
      }
      UInt32 count = mic->end - mic->next;
      if (count > frames) count = frames;
      memcpy(dst, mic->samples + mic->next, count * sizeof(Float32));
      dst += count;
      mic->next += count;
      frames -= count;
    }
  }
  if (frames) memset(dst, 0, frames * sizeof(Float32));
}

#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
// A read-only, synthetic-test diagnostic. Remember only which stages ran
// in this I/O session, never any samples, filenames, client IDs or levels.
enum { kMixed = 1, kSent = 2, kDropped = 4, kOutputCalled = 8, kOutputSignal = 16,
       kProcessCalled = 32, kProcessSignal = 64, kOnTime = 128, kLate = 256 };
static _Atomic(UInt32) gMixState;
static void mark_stage(UInt32 bits) {
  if ((gMixState & bits) != bits)
    __c11_atomic_fetch_or(&gMixState, bits, __ATOMIC_RELAXED);
}
static char stage(UInt32 state, UInt32 called, UInt32 signal) {
  return state & signal ? '+' : state & called ? '0' : '-';
}
static CFStringRef mix_status(void) {
  UInt32 state = gMixState;
  if (gMuted) return CFSTR("muted");
  if (!(gVolume > 0)) return CFSTR("zero output volume");
  // Built only on the property reader's thread. No logging or string
  // allocation in the real-time callback.
  char text[] = "output=? mix=? sent=? dropped=? ontime=? late=?";
  char values[] = {stage(state, kOutputCalled, kOutputSignal),
                   stage(state, kProcessCalled, kProcessSignal),
                   stage(state, kMixed, kSent),
                   state & kDropped ? 'Y' : 'N', state & kOnTime ? 'Y' : 'N',
                   state & kLate ? 'Y' : 'N'};
  for (unsigned i = 0, j = 0; text[i]; ++i) if (text[i] == '?') text[i] = values[j++];
  return CFStringCreateWithCString(NULL, text, 0x08000100);
}
#endif

static float clamp_scalar(float s) {
  if (!(s > 0.0f)) return 0.0f;
  if (s > 1.0f) return 1.0f;
  return s;
}

static float scalar_to_db(float s) {
  // Tuxintosh: a quadratic volume curve, with the dB control in sync.
  s = clamp_scalar(s);
  if (s <= 0.0f) return kMinVolumeDB;
  float db = 40.0f * log10f(s);
  return db < kMinVolumeDB ? kMinVolumeDB : db;
}

static float db_to_scalar(float db) {
  if (!(db > kMinVolumeDB)) return 0.0f;
  if (db >= kMaxVolumeDB) return 1.0f;
  return powf(10.0f, db / 40.0f);
}

static void notify_volume_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addrs[2] = {
      {kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
      {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
  };
  gHost->PropertiesChanged(gHost, kObjVolume, 2, addrs);
}

static void notify_mute_changed(void) {
  if (!gHost) return;
  static const AudioObjectPropertyAddress addr = {
      kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
  gHost->PropertiesChanged(gHost, kObjMute, 1, &addr);
}

#define PUT(type, value)                                                \
  do {                                                                  \
    *outSize = sizeof(type);                                            \
    if (out) {                                                          \
      if (inSize < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
      *(type*)out = (value);                                            \
    }                                                                   \
    return kAudioHardwareNoError;                                       \
  } while (0)

// An array: all of it is the size; as many items as fit are given.
static OSStatus put_array(const void* items, UInt32 count, UInt32 item_size, UInt32 inSize, UInt32* outSize, void* out) {
  if (!out) {
    *outSize = count * item_size;
    return kAudioHardwareNoError;
  }
  UInt32 n = inSize / item_size;
  if (n > count) n = count;
  memcpy(out, items, (size_t)n * item_size);
  *outSize = n * item_size;
  return kAudioHardwareNoError;
}

// The value of a property, or with out == NULL its size; kAudioHardwareUnknownPropertyError
// for what the object does not have.
static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress* a, UInt32 qualifierSize,
                         const void* qualifier, UInt32 inSize, UInt32* outSize, void* out) {
  const bool output_side = a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput;
  const UInt32 count=gDeviceCount;
  const int slot=input_index(object);
  const bool input=slot>=kInput;
  const AudioObjectID role=input ? ((object&1) ? kObjMic : kObjInput) : object;
  static const AudioObjectID kOwned[3] = {kObjStream, kObjVolume, kObjMute};
  static const AudioObjectID kControls[2] = {kObjVolume, kObjMute};
  const int index = input ? slot : kSpeaker;
  const AudioStreamBasicDescription* format = input ? &kInputFormat : &kFormat;
  const UInt32 channels = format->mChannelsPerFrame;
  const AudioObjectID device[1] = {kDevices[index]};
  const AudioObjectID stream[1] = {input ? kDevices[index]+1 : kObjStream};
  const bool present = input ? a->mScope == kAudioObjectPropertyScopeInput || a->mScope == kAudioObjectPropertyScopeGlobal
                             : output_side;
  switch (role) {
    case kObjPlugIn:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("Tuxintosh"));
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
          return put_array(kDevices, count, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyBoxList: return put_array(kDevices, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioPlugInPropertyTranslateUIDToBox: PUT(AudioObjectID, kAudioObjectUnknown);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
          CFStringRef wanted = qualifierSize == sizeof(CFStringRef) && qualifier ? *(CFStringRef*)qualifier : NULL;
          AudioObjectID found = kAudioObjectUnknown;
          if (wanted && CFEqual(wanted, kDeviceUID)) found = kObjDevice;
          for(UInt32 i=kInput; wanted && i<count && !found; ++i) {
            CFStringRef u=mic_uid((int)i);
            if(u && CFEqual(wanted,u))found=kDevices[i];
            if(u && i!=kInput)CFRelease(u);
          }
          PUT(AudioObjectID, found);
        }
        case kAudioPlugInPropertyResourceBundle: PUT(CFStringRef, CFSTR(""));
      }
      break;
    case kObjInput:
    case kObjDevice:
      switch (a->mSelector) {
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
        // AudioServerPlugInCustomPropertyInfo, per AudioServerPlugIn.h.
        case 'cust': {
          static const UInt32 info[] = {'apmx', 'cfst', 0};
          return put_array(info, 1, sizeof info, inSize, outSize, out);
        }
        case 'apmx': PUT(CFStringRef, mix_status());
#endif
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjPlugIn);
        case kAudioObjectPropertyName: PUT(CFStringRef, !input ? CFSTR("Tuxintosh Speakers") :
          index==kInput ? CFSTR("Linux Default Input") : CFStringCreateWithCString(NULL,gInfo[index].label,0x08000100));
        case kAudioObjectPropertyManufacturer: PUT(CFStringRef, CFSTR("Tuxintosh"));
        case kAudioDevicePropertyDeviceUID: PUT(CFStringRef, input ? mic_uid(index) : kDeviceUID);
        case kAudioDevicePropertyModelUID: PUT(CFStringRef, input ? CFSTR("ApfelkernInput") : CFSTR("ApfelkernAudio"));
        case kAudioDevicePropertyTransportType: PUT(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices: return put_array(device, 1, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyClockDomain: PUT(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive: PUT(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning: {
          pthread_mutex_lock(&gLock);
          UInt32 running = gIOClients[index] > 0;
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, running);
        }
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
          PUT(UInt32, present && (input || index == kSpeaker));
        case kAudioDevicePropertyLatency: PUT(UInt32, input ? 960 : 0);
        // Allow two nominal cycles for the host to schedule the guest
        // application, coreaudiod and the separate driver process.
        case kAudioDevicePropertySafetyOffset: PUT(UInt32, present ? 2 * kDefaultBufferFrames : 0);
        // Timestamps come from mach_absolute_time. No hardware jitter to filter.
        case 'clok': PUT(UInt32, 'raww');
        case kAudioObjectPropertyOwnedObjects:
          return put_array(input ? stream : kOwned, present ? (input ? 1 : 3) : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyStreams:
          return put_array(stream, present ? 1 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioObjectPropertyControlList:
          return put_array(kControls, !input && output_side ? 2 : 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioDevicePropertyBufferFrameSize: {
          pthread_mutex_lock(&gLock);
          UInt32 frames = gBufferFrames[index];
          pthread_mutex_unlock(&gLock);
          PUT(UInt32, frames);
        }
        case kAudioDevicePropertyBufferFrameSizeRange: {
          static const AudioValueRange kRange = {(Float64)kMinBufferFrames, (Float64)kMaxBufferFrames};
          PUT(AudioValueRange, kRange);
        }
        case kAudioDevicePropertyClockIsStable: PUT(UInt32, 1);
        case kAudioDevicePropertyNominalSampleRate: PUT(Float64, kSampleRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
          static const AudioValueRange kRates[1] = {{kSampleRate, kSampleRate}};
          return put_array(kRates, 1, sizeof(AudioValueRange), inSize, outSize, out);
        }
        case kAudioDevicePropertyIsHidden: PUT(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod: PUT(UInt32, kPeriodFrames);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
          const UInt32 kLeftRight[2] = {1, channels >= 2 ? 2 : 1};
          *outSize = sizeof kLeftRight;
          if (out) {
            if (inSize < sizeof kLeftRight) return kAudioHardwareBadPropertySizeError;
            memcpy(out, kLeftRight, sizeof kLeftRight);
          }
          return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
          const UInt32 size = offsetof(AudioChannelLayout, mChannelDescriptions) + channels * sizeof(AudioChannelDescription);
          *outSize = size;
          if (out) {
            if (inSize < size) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout* layout = out;
            memset(layout, 0, size);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = channels;
            if (channels == 1) {
              layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            } else {
              static const AudioChannelLabel kLabels[kMaxSpeakerChannels] = {
                  kAudioChannelLabel_Left,
                  kAudioChannelLabel_Right,
                  kAudioChannelLabel_LeftSurround,
                  kAudioChannelLabel_RightSurround,
              };
              for (UInt32 i = 0; i < channels && i < kMaxSpeakerChannels; ++i)
                layout->mChannelDescriptions[i].mChannelLabel = kLabels[i];
            }
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjMic:
    case kObjStream:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, device[0]);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioStreamPropertyIsActive: PUT(UInt32, 1);
        case kAudioStreamPropertyDirection: PUT(UInt32, input);
        case kAudioStreamPropertyTerminalType:
          PUT(UInt32, input ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker);
        case kAudioStreamPropertyStartingChannel: PUT(UInt32, 1);
        case kAudioStreamPropertyLatency: PUT(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: PUT(AudioStreamBasicDescription, *format);
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
          const AudioStreamRangedDescription kFormats[1] = {{*format, {kSampleRate, kSampleRate}}};
          return put_array(kFormats, 1, sizeof(AudioStreamRangedDescription), inSize, outSize, out);
        }
      }
      break;
    case kObjVolume:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue: {
          pthread_mutex_lock(&gLock);
          Float32 v = gVolume;
          pthread_mutex_unlock(&gLock);
          PUT(Float32, v);
        }
        case kAudioLevelControlPropertyDecibelValue: {
          pthread_mutex_lock(&gLock);
          Float32 db = scalar_to_db(gVolume);
          pthread_mutex_unlock(&gLock);
          PUT(Float32, db);
        }
        case kAudioLevelControlPropertyDecibelRange: {
          static const AudioValueRange kRange = {(Float64)kMinVolumeDB, (Float64)kMaxVolumeDB};
          PUT(AudioValueRange, kRange);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = scalar_to_db(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
          *outSize = sizeof(Float32);
          if (out) {
            if (inSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32*)out = db_to_scalar(*(const Float32*)out);
          }
          return kAudioHardwareNoError;
        }
      }
      break;
    case kObjMute:
      switch (a->mSelector) {
        case kAudioObjectPropertyBaseClass: PUT(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass: PUT(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner: PUT(AudioObjectID, kObjDevice);
        case kAudioObjectPropertyOwnedObjects: return put_array(stream, 0, sizeof(AudioObjectID), inSize, outSize, out);
        case kAudioControlPropertyScope: PUT(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
        case kAudioControlPropertyElement: PUT(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue: PUT(UInt32, gMuted ? 1 : 0);
      }
      break;
    default:
      return kAudioHardwareBadObjectError;
  }
  return kAudioHardwareUnknownPropertyError;
}

static bool settable(AudioObjectID object, AudioObjectPropertySelector selector) {
  if (device_index(object)>=0)
    return selector == kAudioDevicePropertyNominalSampleRate || selector == kAudioDevicePropertyBufferFrameSize;
  if (object == kObjStream || ((object&1) && input_index(object)>=kInput))
    return selector == kAudioStreamPropertyIsActive || selector == kAudioStreamPropertyVirtualFormat ||
           selector == kAudioStreamPropertyPhysicalFormat;
  if (object == kObjVolume)
    return selector == kAudioLevelControlPropertyScalarValue || selector == kAudioLevelControlPropertyDecibelValue;
  if (object == kObjMute) return selector == kAudioBooleanControlPropertyValue;
  return false;
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                           const AudioObjectPropertyAddress* address) {
  UInt32 size = 0;
  bool has = property(object, address, 0, NULL, 0, &size, NULL) == kAudioHardwareNoError;
  return has;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                   const AudioObjectPropertyAddress* address, Boolean* outIsSettable) {
  UInt32 size = 0;
  OSStatus err = property(object, address, 0, NULL, 0, &size, NULL);
  if (err == kAudioHardwareNoError) *outIsSettable = settable(object, address->mSelector);
  return err;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                    const AudioObjectPropertyAddress* address, UInt32 qualifierSize,
                                    const void* qualifier, UInt32* outDataSize) {
  return property(object, address, qualifierSize, qualifier, 0, outDataSize, NULL);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, UInt32* outDataSize, void* outData) {
  if (!outData) return kAudioHardwareIllegalOperationError;
  return property(object, address, qualifierSize, qualifier, inDataSize, outDataSize, outData);
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t client,
                                const AudioObjectPropertyAddress* address, UInt32 qualifierSize, const void* qualifier,
                                UInt32 inDataSize, const void* inData) {
  if (!settable(object, address->mSelector)) return kAudioHardwareUnsupportedOperationError;
  switch (address->mSelector) {
    case kAudioDevicePropertyNominalSampleRate:
      if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
      return *(const Float64*)inData == kSampleRate ? kAudioHardwareNoError : kAudioHardwareIllegalOperationError;
    case kAudioStreamPropertyIsActive:
      return kAudioHardwareNoError;
    case kAudioDevicePropertyBufferFrameSize: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      UInt32 frames = *(const UInt32*)inData;
      if (frames < kMinBufferFrames) frames = kMinBufferFrames;
      if (frames > kMaxBufferFrames) frames = kMaxBufferFrames;
      bool changed = false;
      pthread_mutex_lock(&gLock);
      int index = device_index(object);
      if (gBufferFrames[index] != frames) {
        gBufferFrames[index] = frames;
        changed = true;
      }
      pthread_mutex_unlock(&gLock);
      if (changed && gHost) {
        static const AudioObjectPropertyAddress addr = {
            kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        gHost->PropertiesChanged(gHost, object, 1, &addr);
      }
      return kAudioHardwareNoError;
    }
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue: {
      if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
      Float32 raw = *(const Float32*)inData;
      float v = address->mSelector == kAudioLevelControlPropertyScalarValue ? clamp_scalar(raw) : db_to_scalar(raw);
      refresh_host_mixer();
      pthread_mutex_lock(&gLock);
      gVolume = v;
      pthread_mutex_unlock(&gLock);
      notify_volume_changed();
      return kAudioHardwareNoError;
    }
    case kAudioBooleanControlPropertyValue: {
      if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
      refresh_host_mixer();
      bool muted = *(const UInt32*)inData != 0;
      bool prev = __c11_atomic_exchange(&gMuted, muted, __ATOMIC_SEQ_CST);
      if (prev != muted) notify_mute_changed();
      return kAudioHardwareNoError;
    }
    default: {  // the stream's format: there is one
      if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
      const AudioStreamBasicDescription* f = inData;
      const AudioStreamBasicDescription* own = input_index(object)>=kInput ? &kInputFormat : &kFormat;
      bool same = f->mSampleRate == own->mSampleRate && f->mFormatID == own->mFormatID &&
                  f->mFormatFlags == own->mFormatFlags && f->mChannelsPerFrame == own->mChannelsPerFrame &&
                  f->mBitsPerChannel == own->mBitsPerChannel;
      return same ? kAudioHardwareNoError : kAudioDeviceUnsupportedFormatError;
    }
  }
}

// ---- the driver ----

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface);
static ULONG AddRef(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = ++gRefCount;
  pthread_mutex_unlock(&gLock);
  return n;
}
static ULONG Release(void* driver) {
  pthread_mutex_lock(&gLock);
  ULONG n = gRefCount ? --gRefCount : 0;
  pthread_mutex_unlock(&gLock);
  return n;
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
  gHost = host;
  inventory();
  refresh_host_mixer();
  mach_timebase_info_data_t tb;
  mach_timebase_info(&tb);
  gHostTicksPerFrame = (1e9 / kSampleRate) * tb.denom / tb.numer;
  gSpeaker = open("/dev/idroid-audio", O_WRONLY | O_CLOEXEC);
  const UInt32 format[4] = {0x55414449 /* 'IDAU' */, (UInt32)kSampleRate, kChannels, 32};
  if (gSpeaker < 0) return kAudioHardwareIllegalOperationError;
  int one = 1;
  setsockopt(gSpeaker, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  if (write(gSpeaker, format, sizeof format) != sizeof format) {
    close(gSpeaker);
    gSpeaker = -1;
    return kAudioHardwareIllegalOperationError;
  }
  return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo* client, AudioObjectID* outDevice) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID device) {
  return kAudioHardwareUnsupportedOperationError;
}
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef driver, AudioObjectID device,
                                   const AudioServerPlugInClientInfo* client) {
  return kAudioHardwareNoError;
}
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                                 void* info) {
  return kAudioHardwareNoError;
}
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt64 action,
                                               void* info) {
  return kAudioHardwareNoError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  if (i == kSpeaker) refresh_host_mixer();
  pthread_mutex_lock(&gLock);
  if (gIOClients[i]++ == 0) {
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
    gMixState = 0;
#endif
    if (i >= kInput) {
      memset(&gInput[i],0,sizeof gInput[i]); gInput[i].fd=open_input();
      if(gInput[i].fd<0) {
        --gIOClients[i];
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareIllegalOperationError;
      }
    }
    gPeriods[i] = 0;
    gAnchorHostTime[i] = mach_absolute_time();
  }
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  pthread_mutex_lock(&gLock);
  if (gIOClients[i] && --gIOClients[i] == 0 && i >= kInput) {
    if(gInput[i].fd>=0)close(gInput[i].fd);
    memset(&gInput[i],0,sizeof gInput[i]);
    gInput[i].fd=-1;
  }
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

// The clock: sample kPeriodFrames * n was at the anchor plus n periods of host time.
static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 Float64* outSampleTime, UInt64* outHostTime, UInt64* outSeed) {
  const int i = device_index(device);
  if (i < 0) return kAudioHardwareBadObjectError;
  const Float64 ticks_per_period = gHostTicksPerFrame * kPeriodFrames;
  pthread_mutex_lock(&gLock);
  UInt64 now = mach_absolute_time();
  // The most recent period is the one now falls in: after a stall (a descheduled
  // IO thread, a busy machine) whole periods are gone, and the HAL's clock needs
  // the mapping at once, not one period per call.
  if (gAnchorHostTime[i] && ticks_per_period > 0 && now > gAnchorHostTime[i]) {
    UInt64 periods = (UInt64)((now - gAnchorHostTime[i]) / ticks_per_period);
    if (periods > gPeriods[i]) gPeriods[i] = periods;
  }
  *outSampleTime = (Float64)(gPeriods[i] * kPeriodFrames);
  *outHostTime = gAnchorHostTime[i] + (UInt64)(gPeriods[i] * ticks_per_period);
  *outSeed = 1;
  pthread_mutex_unlock(&gLock);
  return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                  UInt32 operation, Boolean* outWillDo, Boolean* outWillDoInPlace) {
  *outWillDo = (device == kObjDevice && operation == kAudioServerPlugInIOOperationWriteMix) ||
               (device_index(device)>=kInput && operation == kAudioServerPlugInIOOperationReadInput);
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
  if (device == kObjDevice && (operation == 'pout' || operation == 'pmix')) *outWillDo = true;
#endif
  *outWillDoInPlace = true;
  return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client,
                                 UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}


static OSStatus DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, AudioObjectID stream,
                              UInt32 client, UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle,
                              void* mainBuffer, void* secondaryBuffer) {
  const int i=device_index(device);
  if(i<0)return kAudioHardwareBadObjectError;
  if(i>=kInput) {
    if(operation==kAudioServerPlugInIOOperationReadInput && stream==device+1)
      read_input(i,mainBuffer,frames);
    return kAudioHardwareNoError;
  }
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
  // The two canonical-format stages are pass-through. Track a single
  // presence bit per stage and I/O session, never the audio or client.
  if (operation == 'pout' || operation == 'pmix') {
    UInt32 signal = operation == 'pout' ? kOutputSignal : kProcessSignal;
    UInt32 bits = operation == 'pout' ? kOutputCalled : kProcessCalled;
    if (mainBuffer && !(gMixState & signal)) {
      const Float32* data = (const Float32*)mainBuffer;
      for (size_t i = 0; i < (size_t)frames * kChannels; ++i)
        if (data[i] != 0.0f) { bits |= signal; break; }
    }
    mark_stage(bits);
    return kAudioHardwareNoError;
  }
#endif
  if (operation != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareNoError;
  if (stream != kObjStream) return kAudioHardwareNoError;
  if (gSpeaker < 0) return kAudioHardwareNoError;
  if ((!gHostMixer && gMuted) || !mainBuffer || frames == 0) return kAudioHardwareNoError;
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
  if (cycle && (cycle->now.flags & cycle->output.flags & 1))
    mark_stage(cycle->now.sample > cycle->output.sample + frames ? kLate : kOnTime);
#endif
  // Tuxintosh: adjust this stream only unless standalone host-mixer sync is active.
  float volume = gVolume;
  float gain = gHostMixer ? 1.0f : (volume * volume);
  const Float32* src = (const Float32*)mainBuffer;
  Float32 pcm[1024 * kChannels];
  UInt32 done = 0;
  while (done < frames) {
    UInt32 chunk = frames - done;
    if (chunk > 1024) chunk = 1024;
    size_t samples = (size_t)chunk * kChannels;
    const Float32* in = src + (size_t)done * kChannels;
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
    bool nonzero = false;
#endif
    for (size_t i = 0; i < samples; ++i) {
      float s = in[i] * gain;
      if (s != s || s == 0.0f) s = 0.0f;  // canonicalize NaN and negative zero
      if (s > 1.0f) s = 1.0f;
      else if (s < -1.0f) s = -1.0f;
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
      nonzero |= s != 0.0f;
#endif
      pcm[i] = s;
    }
    size_t bytes = (size_t)chunk * kBytesPerFrame;
#ifdef TUXINTOSH_AUDIO_DIAGNOSTICS
    long sent = write(gSpeaker, pcm, bytes);
    UInt32 bits = kMixed | (sent != (long)bytes ? kDropped : nonzero ? kSent : 0);
    mark_stage(bits);
#else
    (void)write(gSpeaker, pcm, bytes);
#endif
    done += chunk;
  }
  return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID device, UInt32 client, UInt32 operation,
                               UInt32 frames, const AudioServerPlugInIOCycleInfo* cycle) {
  return kAudioHardwareNoError;
}

// Tuxintosh: AudioServerPlugInDriverInterface ABI in CoreAudio callback order.
struct DriverVTable {
  void* reserved;
  __typeof__(QueryInterface)* fnQueryInterface;
  __typeof__(AddRef)* fnAddRef;
  __typeof__(Release)* fnRelease;
  __typeof__(Initialize)* fnInitialize;
  __typeof__(CreateDevice)* fnCreateDevice;
  __typeof__(DestroyDevice)* fnDestroyDevice;
  __typeof__(AddDeviceClient)* fnAddDeviceClient;
  __typeof__(RemoveDeviceClient)* fnRemoveDeviceClient;
  __typeof__(PerformDeviceConfigurationChange)* fnPerformDeviceConfigurationChange;
  __typeof__(AbortDeviceConfigurationChange)* fnAbortDeviceConfigurationChange;
  __typeof__(HasProperty)* fnHasProperty;
  __typeof__(IsPropertySettable)* fnIsPropertySettable;
  __typeof__(GetPropertyDataSize)* fnGetPropertyDataSize;
  __typeof__(GetPropertyData)* fnGetPropertyData;
  __typeof__(SetPropertyData)* fnSetPropertyData;
  __typeof__(StartIO)* fnStartIO;
  __typeof__(StopIO)* fnStopIO;
  __typeof__(GetZeroTimeStamp)* fnGetZeroTimeStamp;
  __typeof__(WillDoIOOperation)* fnWillDoIOOperation;
  __typeof__(BeginIOOperation)* fnBeginIOOperation;
  __typeof__(DoIOOperation)* fnDoIOOperation;
  __typeof__(EndIOOperation)* fnEndIOOperation;
};
_Static_assert(sizeof(struct DriverVTable) == 23 * sizeof(void*), "HAL callback ABI");

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT QueryInterface(void* driver, REFIID iid, LPVOID* outInterface) {
  CFUUIDRef wanted = CFUUIDCreateFromUUIDBytes(NULL, iid);
  bool ours = CFEqual(wanted, IUnknownUUID) || CFEqual(wanted, kAudioServerPlugInDriverInterfaceUUID);
  CFRelease(wanted);
  if (!ours) {
    *outInterface = NULL;
    return E_NOINTERFACE;
  }
  AddRef(driver);
  *outInterface = gDriver;
  return S_OK;
}

// The factory named in Info.plist (CFPlugInFactories).
void* ApfelkernAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedType) {
  if (!CFEqual(requestedType, kAudioServerPlugInTypeUUID)) return NULL;
  return gDriver;
}

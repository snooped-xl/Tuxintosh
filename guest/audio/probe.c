// SPDX-License-Identifier: GPL-3.0-or-later

// Test the guest's default output from a macOS Terminal. The ABI is from
// CoreAudio AudioHardware, AudioToolbox AudioQueue and CFString. No SDK.
#include "hal_abi.h"

typedef struct Queue* QueueRef;
typedef struct {
  UInt32 capacity;
  void* data;
  UInt32 size;
  void* user;
  UInt32 packetCapacity;
  void* packets;
  UInt32 packetCount;
} Buffer;
typedef void (*Played)(void*, QueueRef, Buffer*);
extern OSStatus AudioObjectGetPropertyData(AudioObjectID, const AudioObjectPropertyAddress*,
                                         UInt32, const void*, UInt32*, void*);
extern Boolean CFStringGetCString(CFStringRef, char*, long, UInt32);
extern OSStatus AudioQueueNewOutput(const AudioStreamBasicDescription*, Played, void*, void*,
                                    CFStringRef, UInt32, QueueRef*);
extern OSStatus AudioQueueAllocateBuffer(QueueRef, UInt32, Buffer**);
extern OSStatus AudioQueueEnqueueBuffer(QueueRef, Buffer*, UInt32, const void*);
extern OSStatus AudioQueueStart(QueueRef, const void*);
extern OSStatus AudioQueueStop(QueueRef, Boolean);
extern OSStatus AudioQueueDispose(QueueRef, Boolean);
extern OSStatus AudioQueueGetProperty(QueueRef, UInt32, void*, UInt32*);
extern OSStatus AudioQueueSetProperty(QueueRef, UInt32, const void*, UInt32);
extern int dprintf(int, const char*, ...);
extern int usleep(UInt32);
extern double sin(double);
extern int strcmp(const char*, const char*);
_Static_assert(offsetof(Buffer, size) == 16, "AudioQueueBuffer ABI");

static _Atomic(UInt32) returned;
static void played(void* user, QueueRef queue, Buffer* buffer) {
  (void)user;
  (void)queue;
  (void)buffer;
  ++returned;
}

static OSStatus report(const char* operation, OSStatus status) {
  dprintf(1, "%s: %d (0x%08x)\n", operation, status, (UInt32)status);
  return status;
}

static OSStatus get(AudioObjectID id, UInt32 selector, UInt32* size, void* value) {
  AudioObjectPropertyAddress a = {selector, kAudioObjectPropertyScopeGlobal, 0};
  return AudioObjectGetPropertyData(id, &a, 0, NULL, size, value);
}

static void output_settings(AudioObjectID id) {
  AudioObjectPropertyAddress a = {'volm', kAudioObjectPropertyScopeOutput, 0};
  Float32 volume = 0;
  UInt32 muted = 0, size = sizeof volume;
  if (!AudioObjectGetPropertyData(id, &a, 0, NULL, &size, &volume))
    dprintf(1, "Output volume %.3f\n", (double)volume);
  a.mSelector = 'mute';
  size = sizeof muted;
  if (!AudioObjectGetPropertyData(id, &a, 0, NULL, &size, &muted))
    dprintf(1, "Output muted %u\n", muted);

  CFStringRef status = NULL;
  char text[96] = {0};
  size = sizeof status;
  if (!get(id, 'apmx', &size, &status) && status) {
    if (CFStringGetCString(status, text, sizeof text, 0x08000100))
      dprintf(1, "Apfelkern HAL: %s\n", text);
    CFRelease(status);
  }
}

static void describe(AudioObjectID device, const char* label) {
  CFStringRef name = NULL;
  char text[256] = {0};
  UInt32 size = sizeof name;
  OSStatus s = get(device, kAudioObjectPropertyName, &size, &name);
  if (!s && name) {
    CFStringGetCString(name, text, sizeof text, 0x08000100);  // UTF-8
    CFRelease(name);
  }
  dprintf(1, "%s id=%u name=%s status=%d\n", label, device, text, s);
}

// Exercise AudioHardware directly without an AudioQueue or decoder. Only
// register on the Apfelkern output. The callback ignores all input arguments.
typedef struct { UInt32 count; struct { UInt32 channels, bytes; float* data; } buffers[]; } BufferList;
typedef OSStatus (*IOProc)(AudioObjectID, const void*, const void*, const void*, BufferList*,
                           const void*, void*);
extern OSStatus AudioDeviceCreateIOProcID(AudioObjectID, IOProc, void*, IOProc*);
extern OSStatus AudioDeviceDestroyIOProcID(AudioObjectID, IOProc);
extern OSStatus AudioDeviceStart(AudioObjectID, IOProc);
extern OSStatus AudioDeviceStop(AudioObjectID, IOProc);
enum { toneFrames = 9600, lead = 12000 };
static Float32 tone[toneFrames];
static _Atomic(UInt32) rendered;
static _Atomic(bool) badLayout;
static UInt32 callbacks, gaps, late;
static Float64 expectedNext, minLead = 1e12, maxLead = -1e12;
static OSStatus render(AudioObjectID device, const void* now, const void* input, const void* inputTime,
                       BufferList* out, const void* outputTime, void* ctx) {
  (void)device; (void)input; (void)inputTime; (void)ctx;
  if (!out || out->count != 1 || !out->buffers[0].data || out->buffers[0].channels != 2 ||
      out->buffers[0].bytes % 8 != 0) {
    badLayout = true;
    return kAudioDeviceUnsupportedFormatError;
  }
  const AudioTimeStamp* current = now;
  const AudioTimeStamp* target = outputTime;
  if (current && target && (current->flags & target->flags & 1)) {
    Float64 ahead = target->sample - current->sample;
    if (ahead < minLead) minLead = ahead;
    if (ahead > maxLead) maxLead = ahead;
    if (ahead < 0) ++late;
    if (callbacks && (target->sample < expectedNext - 0.5 || target->sample > expectedNext + 0.5))
      ++gaps;
    expectedNext = target->sample + out->buffers[0].bytes / 8;
    ++callbacks;
  }
  UInt32 frame = rendered;
  Float32* dst = out->buffers[0].data;
  for (UInt32 i = 0; i < out->buffers[0].bytes / 8; ++i, ++frame) {
    Float32 value = frame >= lead && frame < lead + toneFrames ? tone[frame - lead] : 0;
    dst[2*i] = dst[2*i+1] = value;
  }
  rendered = frame;
  return 0;
}

static int device_test(AudioObjectID device) {
  CFStringRef model = NULL;
  UInt32 size = sizeof model;
  if (!device || get(device, 'muid', &size, &model) || !model) return 1;
  bool ours = CFEqual(model, CFSTR("ApfelkernAudio"));
  CFRelease(model);
  if (!ours) {
    dprintf(2, "Direct mode requires Apfelkern Speakers.\n");
    return 1;
  }
  AudioObjectPropertyAddress address = {'stm#', 'outp', 0};
  AudioObjectID stream = 0;
  size = sizeof stream;
  if (report("Output stream", AudioObjectGetPropertyData(device, &address, 0, NULL, &size, &stream)))
    return 1;
  AudioStreamBasicDescription fmt = {0};
  size = sizeof fmt;
  if (report("Output format", get(stream, 'sfmt', &size, &fmt))) return 1;
  dprintf(1, "Stream %.0f Hz flags=%#x channels=%u bits=%u bytes=%u\n", fmt.mSampleRate,
          fmt.mFormatFlags, fmt.mChannelsPerFrame, fmt.mBitsPerChannel, fmt.mBytesPerFrame);
  if (fmt.mSampleRate != 48000 || fmt.mFormatID != 'lpcm' || !(fmt.mFormatFlags & 1) ||
      fmt.mChannelsPerFrame != 2 || fmt.mBitsPerChannel != 32 || fmt.mBytesPerFrame != 8) return 1;
  for (int i = 0; i < toneFrames; ++i) {
    int edge = i < toneFrames / 2 ? i : toneFrames - 1 - i;
    double ramp = edge < 480 ? edge / 480.0 : 1.0;
    tone[i] = (Float32)(sin(6.283185307179586 * 440.0 * i / 48000) * ramp / 1024.0);
  }
  IOProc callback = NULL;
  if (report("AudioDeviceCreateIOProcID", AudioDeviceCreateIOProcID(device, render, NULL, &callback)))
    return 1;
  int result = 1;
  if (!report("AudioDeviceStart", AudioDeviceStart(device, callback))) {
    for (int i = 0; i < 250 && rendered < lead * 2 + toneFrames && !badLayout; ++i) usleep(10000);
    dprintf(1, "Rendered %u frames, layout error %u\n", (UInt32)rendered, (UInt32)badLayout);
    output_settings(device);
    result = rendered < lead + toneFrames || badLayout;
    if (!report("AudioDeviceStop", AudioDeviceStop(device, callback)) && callbacks)
      dprintf(1, "Callbacks %u lead %.0f to %.0f frames, %u late, %u timeline gaps\n",
              callbacks, minLead, maxLead, late, gaps);
  }
  report("AudioDeviceDestroyIOProcID", AudioDeviceDestroyIOProcID(device, callback));
  return result;
}

int main(int argc, char** argv) {
  bool direct = argc == 2 && !strcmp(argv[1], "--device");
  if (argc > 2 || (argc == 2 && !direct && strcmp(argv[1], "--list"))) {
    dprintf(2, "usage: audio-probe [--list|--device]\n");
    return 2;
  }
  AudioObjectID device = 0, devices[32] = {0};
  UInt32 size = sizeof device;
  report("Default output", get(1, 'dOut', &size, &device));
  if (device) {
    describe(device, "Default output");
    output_settings(device);
  }
  size = sizeof devices;
  if (!report("Enumerate devices", get(1, 'dev#', &size, devices))) {
    for (UInt32 i = 0; i < size / sizeof(*devices) && i < 32; ++i)
      describe(devices[i], "Device");
  }
  if (direct) return device_test(device);
  if (argc == 2) return device ? 0 : 1;

  // Three consecutive buffers form one 200 ms, 440 Hz test tone. Maximum
  // peak is 32/32768 (-60.2 dBFS). Fade both ends over 10 ms to avoid clicks.
  enum { rate = 48000, frames = 3200, buffers = 3, bytes = frames * 4 };
  const AudioStreamBasicDescription fmt = {rate, kAudioFormatLinearPCM,
      kAudioFormatFlagIsPacked | 4 /* signed integer */, 4, 1, 4, 2, 16, 0};
  QueueRef q = NULL;
  if (report("AudioQueueNewOutput", AudioQueueNewOutput(&fmt, played, NULL, NULL, NULL, 0, &q)))
    return 1;
  // Meter this queue's own test tone only. No input or system tap.
  const UInt32 enabled = 1;
  OSStatus meter = report("Enable queue meter", AudioQueueSetProperty(q, 'aqme', &enabled, sizeof enabled));
  int result = 1;
  for (int n = 0; n < buffers; ++n) {
    Buffer* b = NULL;
    if (report("AudioQueueAllocateBuffer", AudioQueueAllocateBuffer(q, bytes, &b))) goto done;
    if (!b || !b->data || b->capacity < bytes) goto done;
    int16_t* out = b->data;
    for (int i = 0; i < frames; ++i) {
      int t = n * frames + i;
      int remaining = frames * buffers - 1 - t;
      int edge = t < remaining ? t : remaining;
      double ramp = edge < 480 ? edge / 480.0 : 1.0;
      double wave = sin(6.283185307179586 * 440.0 * t / rate);
      out[2*i] = out[2*i+1] = (int16_t)(wave * ramp * 32.0);
    }
    b->size = bytes;
    if (report("AudioQueueEnqueueBuffer", AudioQueueEnqueueBuffer(q, b, 0, NULL))) goto done;
  }
  if (report("AudioQueueStart", AudioQueueStart(q, NULL))) goto done;
  Float32 peak = 0;
  for (int i = 0; i < 10; ++i) {
    usleep(10000);
    if (meter) continue;
    struct { Float32 average, peak; } levels[2] = {0};
    size = sizeof levels;
    meter = AudioQueueGetProperty(q, 'aqmv', levels, &size);
    if (meter) report("Read queue meter", meter);
    for (int ch = 0; ch < 2; ++ch) if (levels[ch].peak > peak) peak = levels[ch].peak;
  }
  if (!meter) dprintf(1, "Test queue peak %.8f\n", (double)peak);
  UInt32 running = 0;
  size = sizeof running;
  report("AudioQueueGetProperty", AudioQueueGetProperty(q, 'aqrn', &running, &size));
  dprintf(1, "AudioQueue running=%u\n", running);
  // Let the output thread return all buffers, then allow the hardware queue to finish.
  for (int i = 0; i < 200 && returned < buffers; ++i) usleep(10000);
  usleep(250000);
  dprintf(1, "Returned %u/%d buffers\n", (UInt32)returned, buffers);
  if (device) output_settings(device);
  result = returned == buffers ? 0 : 1;
  report("AudioQueueStop", AudioQueueStop(q, true));
done:
  report("AudioQueueDispose", AudioQueueDispose(q, true));
  return result;
}

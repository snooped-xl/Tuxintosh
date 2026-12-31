// SPDX-License-Identifier: GPL-3.0-or-later
#include <CoreFoundation/CoreFoundation.h>
#include <VideoToolbox/VideoToolbox.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>


// The compatibility selection is for this executable alone.
__attribute__((constructor)) static void privateSelection(void) {
    const char *selection = getenv("DYLD_INSERT_LIBRARIES");
    if (selection && !strcmp(selection, "/Library/Application Support/Apfelkern/TuxRealtimeVideo.dylib"))
        unsetenv("DYLD_INSERT_LIBRARIES");
    // A caller can opt in for a dlopen-only client without changing children.
    const char *mode = getenv("TUX_REALTIME_VIDEO");
    if (mode && !strcmp(mode, "1")) unsetenv("TUX_REALTIME_VIDEO");
}

// Only an actual low-latency retry needs compatibility. Track concurrent
// sessions atomically with respect to invalidation. Never retain pixel data,
// own the session, or hold this lock across a VideoToolbox call.
enum { Software = 1, LargePicture = 2 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct { VTSessionRef session; unsigned flags; } retries[256];

static void track(VTSessionRef session, unsigned flags) {
    pthread_mutex_lock(&lock);
    size_t capacity = sizeof retries / sizeof *retries, slot = capacity;
    for (size_t i = 0; i < capacity; ++i) {
        if (retries[i].session == session) { slot = i; break; }
        if (!retries[i].session && slot == capacity) slot = i;
    }
    if (slot < capacity) {
        retries[slot].session = flags ? session : NULL;
        retries[slot].flags = flags;
    }
    pthread_mutex_unlock(&lock);
}

static unsigned optionsFor(VTSessionRef session) {
    unsigned flags = 0;
    pthread_mutex_lock(&lock);
    for (size_t i = 0; i < sizeof retries / sizeof *retries; ++i)
        if (retries[i].session == session) { flags = retries[i].flags; break; }
    pthread_mutex_unlock(&lock);
    return flags;
}

static OSStatus createRealtime(CFAllocatorRef allocator, int32_t width, int32_t height,
        CMVideoCodecType codec, CFDictionaryRef spec, CFDictionaryRef attributes,
        CFAllocatorRef buffers, VTCompressionOutputCallback callback, void *context,
        VTCompressionSessionRef *out) {
    OSStatus rc = VTCompressionSessionCreate(allocator, width, height, codec, spec, attributes,
                                              buffers, callback, context, out);
    if (rc == noErr && out && *out) track(*out, 0);
    // Intel AppleGVA can reject this unsupported option with InvalidSession
    // at creation, before returning a session. Keep all explicit constraints.
    if ((rc != kVTParameterErr && rc != kVTInvalidSessionErr) ||
        codec != kCMVideoCodecType_H264 || !spec || !out ||
        CFDictionaryGetValue(spec,kVTVideoEncoderSpecification_EnableLowLatencyRateControl) != kCFBooleanTrue ||
        CFDictionaryGetValue(spec,kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder) == kCFBooleanTrue ||
        CFDictionaryContainsKey(spec,kVTVideoEncoderSpecification_EncoderID)) return rc;

    // Low latency rate control needs an Apple hardware controller. Preserve every
    // other setting, including the real-time property applied by the caller.
    CFMutableDictionaryRef compatible = CFDictionaryCreateMutableCopy(NULL, 0, spec);
    if (!compatible) return rc;
    CFDictionaryRemoveValue(compatible, kVTVideoEncoderSpecification_EnableLowLatencyRateControl);
    VTCompressionSessionRef alternate = NULL;
    OSStatus retry = VTCompressionSessionCreate(allocator, width, height, codec, compatible,
                                                attributes, buffers, callback, context, &alternate);
    CFRelease(compatible);
    if (retry != noErr || !alternate) return rc;
    // AppleGVA treats CompleteFrames as the end of a prediction group.
    // Flushing that path every frame turns the entire stream into IDRs.
    CFTypeRef value = NULL;
    OSStatus property = VTSessionCopyProperty(alternate,
        kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
        kCFAllocatorDefault, &value);
    // Some software encoders do not implement this query. In that case
    // only an explicit request to disable hardware establishes software use.
    bool software = (property == noErr && value == kCFBooleanFalse) ||
        (property == kVTPropertyNotSupportedErr &&
         CFDictionaryGetValue(spec,kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder) == kCFBooleanFalse);
    if (value) CFRelease(value);
    unsigned flags = software ? Software : 0;
    // Level 3.1 limits the frame size regardless of the encoder. A software
    // session can accept the profile and then fail every output callback.
    if (width > 0 && height > 0 && ((width + 15LL)/16) * ((height + 15LL)/16) > 3600)
        flags |= LargePicture;
    track(alternate, flags);
    *out = alternate;
    return noErr;
}

static CFTypeRef compatibleProfile(VTSessionRef session, CFTypeRef value) {
    if (!session || !value || !(optionsFor(session) & LargePicture)) return value;
    if (CFEqual(value, kVTProfileLevel_H264_High_3_1)) return kVTProfileLevel_H264_High_AutoLevel;
    if (CFEqual(value, kVTProfileLevel_H264_Baseline_3_1)) return kVTProfileLevel_H264_Baseline_AutoLevel;
    if (CFEqual(value, kVTProfileLevel_H264_Main_3_1)) return kVTProfileLevel_H264_Main_AutoLevel;
    return value;
}

static OSStatus property(VTSessionRef session, CFStringRef key, CFTypeRef value) {
    if (key && CFEqual(key, kVTCompressionPropertyKey_ProfileLevel))
        value = compatibleProfile(session, value);
    return VTSessionSetProperty(session, key, value);
}

static OSStatus properties(VTSessionRef session, CFDictionaryRef values) {
    CFStringRef key = kVTCompressionPropertyKey_ProfileLevel;
    CFTypeRef profile = values ? CFDictionaryGetValue(values, key) : NULL;
    CFTypeRef replacement = compatibleProfile(session, profile);
    if (profile == replacement) return VTSessionSetProperties(session, values);
    CFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(NULL, 0, values);
    if (!copy) return VTSessionSetProperties(session, values);
    CFDictionarySetValue(copy, key, replacement);
    OSStatus status = VTSessionSetProperties(session, copy);
    CFRelease(copy);
    return status;
}

static void invalidate(VTCompressionSessionRef session) {
    if (session) track(session, 0);
    VTCompressionSessionInvalidate(session);
}

// WebRTC can submit a valid presentation timestamp and kCMTimeInvalid
// duration. Under congestion the gaps between submitted frames may be
// several times the requested interval. Give the fallback encoder the
// negotiated frame period for rate control, never change presentation time.
static CMTime frameDuration(VTCompressionSessionRef session, CMTime duration) {
    if (CMTIME_IS_VALID(duration)) return duration;
    CFTypeRef value = NULL;
    OSStatus status = VTSessionCopyProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate,
                                             kCFAllocatorDefault, &value);
    if (!value) return duration;
    double hz = 0;
    if (!status && CFGetTypeID(value) == CFNumberGetTypeID() &&
        CFNumberGetValue(value, kCFNumberDoubleType, &hz) && hz >= 1 && hz <= 240)
        duration = CMTimeMake(1000, (int32_t)(hz * 1000.0 + 0.5));
    CFRelease(value);
    return duration;
}

// A synchronous output callback may invalidate or release its encoder.
// Keep it alive until after rechecking membership. Never hold the table
// lock while calling out to VT or a client callback.
static bool beginSubmit(VTCompressionSessionRef session, CMTime pts, CMTime *duration) {
    if (!session || !CMTIME_IS_NUMERIC(pts) || !(optionsFor(session) & Software)) return false;
    CFRetain(session);
    *duration = frameDuration(session, *duration);
    return true;
}

static OSStatus endSubmit(VTCompressionSessionRef session, CMTime pts, bool drain, OSStatus rc) {
    if (drain) {
        // A software retry may keep its last frames forever on a static screen.
        // Never resubmit an accepted frame or force a hardware prediction group.
        if (rc == noErr && (optionsFor(session) & Software))
            (void)VTCompressionSessionCompleteFrames(session, pts);
        CFRelease(session);
    }
    return rc;
}

static OSStatus submit(VTCompressionSessionRef session, CVImageBufferRef image,
                       CMTime pts, CMTime duration, CFDictionaryRef options,
                       void *frame, VTEncodeInfoFlags *flags) {
    bool drain = beginSubmit(session, pts, &duration);
    OSStatus rc = VTCompressionSessionEncodeFrame(session, image, pts, duration,
                                                  options, frame, flags);
    return endSubmit(session, pts, drain, rc);
}

static OSStatus submitBlock(VTCompressionSessionRef session, CVImageBufferRef image,
                            CMTime pts, CMTime duration, CFDictionaryRef options,
                            VTEncodeInfoFlags *flags, VTCompressionOutputHandler handler) {
    bool drain = beginSubmit(session, pts, &duration);
    OSStatus rc = VTCompressionSessionEncodeFrameWithOutputHandler(session, image, pts, duration,
                                                                   options, flags, handler);
    return endSubmit(session, pts, drain, rc);
}

#define BIND(replacement, original) \
    __attribute__((used,section("__DATA,__interpose"))) \
    static const struct { __typeof__(&original) alternate, api; } \
        binding_##original = { replacement, original }

BIND(createRealtime, VTCompressionSessionCreate);
BIND(submit, VTCompressionSessionEncodeFrame);
BIND(submitBlock, VTCompressionSessionEncodeFrameWithOutputHandler);
BIND(invalidate, VTCompressionSessionInvalidate);
BIND(properties, VTSessionSetProperties);
BIND(property, VTSessionSetProperty);

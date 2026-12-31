// SPDX-License-Identifier: GPL-3.0-or-later
// Run inside the Mac as an ordinary user. No display, audio, files or network.
// clang -fblocks -O2 intel_realtime_video.c -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o intel_realtime_video
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum { frames = 24, width = 1920, height = 1080 };
struct results { atomic_uint mask, errors; };

static CFDictionaryRef options(CFStringRef k, CFTypeRef v) {
    return CFDictionaryCreate(NULL, (const void **)&k, &v, 1,
                              &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

static int exercise(int software) {
    struct results r = {0};
    struct results *result = &r;
    VTCompressionSessionRef s = NULL;
    CFStringRef keys[] = {kVTVideoEncoderSpecification_EnableLowLatencyRateControl,
                          kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder};
    CFBooleanRef values[] = {kCFBooleanTrue, kCFBooleanFalse};
    CFDictionaryRef spec = CFDictionaryCreate(NULL, (const void **)keys, (const void **)values,
        software ? 2 : 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264,
                                            spec, NULL, NULL, NULL, NULL, &s);
    CFRelease(spec);
    if (rc || !s) {
        fprintf(stderr, "H.264 creation failed (%d)\n", (int)rc);
        return 1;
    }
    // A successful property call alone cannot prove this oversized profile works.
    CFDictionaryRef properties = options(kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_3_1);
    rc = VTSessionSetProperties(s, properties);
    CFRelease(properties);
    if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    if (!rc) rc = VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    if (!rc) rc = VTCompressionSessionPrepareToEncodeFrames(s);
    CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef attrs = options(kCVPixelBufferIOSurfacePropertiesKey, empty);
    CFRelease(empty);
    for (unsigned i = 0; !rc && i < frames; ++i) {
        CVPixelBufferRef image = NULL;
        rc = CVPixelBufferCreate(NULL, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs, &image);
        if (rc) break;
        rc = CVPixelBufferLockBaseAddress(image, 0);
        if (!rc) {
            size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
            unsigned char *y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
            memset(y, 32, stride * height);
            for (int line = 0; line < height; ++line) memset(y + line * stride + 32 * i, 220, 32);
            memset(CVPixelBufferGetBaseAddressOfPlane(image, 1), 128,
                   CVPixelBufferGetBytesPerRowOfPlane(image, 1) * (height / 2));
            rc = CVPixelBufferUnlockBaseAddress(image, 0);
        }
        CMTime pts = CMTimeMake(i, 30);
        if (!rc) rc = VTCompressionSessionEncodeFrameWithOutputHandler(s, image, pts, kCMTimeInvalid,
            NULL, NULL, ^(OSStatus err, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
                unsigned bit = 1u << i;
                if (err || (flags & kVTEncodeInfo_FrameDropped) || !sample ||
                    !CMSampleBufferDataIsReady(sample) || !CMSampleBufferGetTotalSampleSize(sample) ||
                    CMTimeCompare(pts, CMSampleBufferGetPresentationTimeStamp(sample)) ||
                    (atomic_fetch_or(&result->mask, bit) & bit)) atomic_fetch_add(&result->errors, 1);
            });
        CVPixelBufferRelease(image);
        if (!rc) usleep(33333);  // Feed in real time, without a synchronous flush.
    }
    CFRelease(attrs);
    unsigned before = atomic_load(&r.mask);
    OSStatus flush = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
    printf("%s submit_status=%d flush=%d before=%u valid_outputs=%u errors=%u\n",
           software ? "software" : "automatic", (int)rc, (int)flush, __builtin_popcount(before),
           __builtin_popcount(atomic_load(&r.mask)), atomic_load(&r.errors));
    return rc || flush || r.errors || r.mask != (1u << frames) - 1 || !before;
}

int main(void) {
    int normal = exercise(0);
    int software = exercise(1);
    return normal || software;
}

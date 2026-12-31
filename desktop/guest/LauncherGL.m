// SPDX-License-Identifier: GPL-3.0-or-later
// Intel launcher compatibility. The bootstrap asks AppKit for a hardware
// context just to read GL_VERSION, then assumes a non-null string. Let
// AppKit choose an available renderer if that particular request fails.
#import <AppKit/AppKit.h>
#import <objc/runtime.h>
#include <stdlib.h>
#include <string.h>

typedef NSOpenGLPixelFormatAttribute Attr;
typedef id (*FormatInit)(id, SEL, const Attr *);
static FormatInit original;

enum { Capacity = 64 };
// Restrict the retry to core-profile, offline-capable queries. Unknown
// attributes, explicit renderer IDs and compute requests stay untouched.
// A value equal to 73 is data, not necessarily the acceleration flag.
static BOOL portableFormat(const Attr *in, Attr out[Capacity]) {
    BOOL core = NO, offline = NO, accelerated = NO;
    if (!in) return NO;
    unsigned n = 0;
    for (unsigned i = 0; i < Capacity; ) {
        Attr key = in[i++];
        if (!key) {
            out[n] = 0;
            return core && offline && accelerated;
        }
        if (key == NSOpenGLPFAAccelerated) {
            accelerated = YES;
            continue;
        }
        out[n++] = key;
        switch (key) {
        case NSOpenGLPFAOpenGLProfile:
        case NSOpenGLPFAAlphaSize:
        case NSOpenGLPFAColorSize:
        case NSOpenGLPFADepthSize:
        case NSOpenGLPFAStencilSize:
        case NSOpenGLPFASampleBuffers:
        case NSOpenGLPFASamples:
            if (i == Capacity) return NO;
            if (key == NSOpenGLPFAOpenGLProfile)
                core = in[i] == NSOpenGLProfileVersion3_2Core || in[i] == NSOpenGLProfileVersion4_1Core;
            out[n++] = in[i++];
            break;
        case NSOpenGLPFAAllowOfflineRenderers:
            offline = YES;
            break;
        case NSOpenGLPFAAllRenderers:
        case NSOpenGLPFAMinimumPolicy:
        case NSOpenGLPFAMaximumPolicy:
        case NSOpenGLPFANoRecovery:
        case NSOpenGLPFAMultisample:
            break;
        default:
            return NO;
        }
    }
    return NO;
}

static id launcherFormat(id object, SEL cmd, const Attr *attributes) {
    id format = original(object, cmd, attributes);
    if (format) return format;
    Attr fallback[Capacity];
    if (!portableFormat(attributes, fallback)) return nil;
    // init consumed the original receiver on failure. Do not reuse it.
    return original([NSOpenGLPixelFormat alloc], cmd, fallback);
}

__attribute__((constructor)) static void setupLauncherGL(void) {
    // Do not propagate driver selection to helpers, Java or games.
    const char *selection = getenv("DYLD_INSERT_LIBRARIES");
    if (selection && !strcmp(selection, "/Library/Application Support/Apfelkern/TuxLauncherGL.dylib"))
        unsetenv("DYLD_INSERT_LIBRARIES");
    @autoreleasepool {
        Method init = class_getInstanceMethod([NSOpenGLPixelFormat class], @selector(initWithAttributes:));
        if (!init || method_getNumberOfArguments(init) != 3) return;
        original = (FormatInit)method_getImplementation(init);
        if (original) method_setImplementation(init, (IMP)launcherFormat);
    }
}

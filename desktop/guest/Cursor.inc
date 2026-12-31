// SPDX-License-Identifier: GPL-3.0-or-later
// The host compositor moves the pointer. Only changes of shape require
// communication with the guest, independent of the screen refresh rate.
#include "../../shell/CursorWire.h"
#include <dlfcn.h>

typedef struct {
    int fd;
    BOOL hidden;
    uint32_t (*seed)(void);
    uint32_t last;
} TXCursorBridge;

static void txEndCursor(TXCursorBridge *cursor) {
    if (cursor->hidden) CGDisplayShowCursor(kCGDirectMainDisplay);
    if (cursor->fd >= 0) close(cursor->fd);
    cursor->hidden = NO;
    cursor->fd = -1;
}

static TXCursorBridge txOpenCursor(int d) {
    TXCursorBridge cursor = {.fd = -1};
    struct stat st;
    if (fstatat(d, "cursor", &st, AT_SYMLINK_NOFOLLOW) || !S_ISFIFO(st.st_mode) ||
        (st.st_mode & 0777) != 0600 || st.st_nlink != 1) return cursor;
    // The ordinary background hide request can succeed without hiding
    // anything. Only attempt the handoff on systems with background control.
    int (*connection)(void) = dlsym(RTLD_DEFAULT, "CGSMainConnectionID");
    int (*property)(int,int,CFStringRef,CFTypeRef) = dlsym(RTLD_DEFAULT, "CGSSetConnectionProperty");
    cursor.seed = dlsym(RTLD_DEFAULT, "CGSCurrentCursorSeed");
    if (!connection || !property || !cursor.seed) return cursor;
    int fd = openat(d, "cursor", O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return cursor;  // No cooperating panel.
    struct stat pipe;
    int cid = connection();
    if (fstat(fd, &pipe) || !S_ISFIFO(pipe.st_mode) || pipe.st_ino != st.st_ino ||
        !cid || property(cid, cid, CFSTR("SetsCursorInBackground"), kCFBooleanTrue)) {
        close(fd);
        return cursor;
    }
    fcntl(fd, F_SETNOSIGPIPE, 1);
    cursor.fd = fd;
    return cursor;
}

static BOOL txRenderCursor(TXCursor *packet, CGImageRef cg, NSSize size, NSPoint hot, CGFloat scale) {
    int w = MAX(1, lround(size.width * scale));
    int h = MAX(1, lround(size.height * scale));
    int x = lround(fmax(0, fmin(w - 1, hot.x * scale)));
    int y = lround(fmax(0, fmin(h - 1, hot.y * scale)));
    uint32_t *pixels = calloc(w * h, sizeof *pixels);
    if (!pixels) return NO;
    CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(pixels, w, h, 8, w * 4, rgb,
        kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(rgb);
    BOOL packed = NO;
    if (ctx) {
        CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
        CGContextRelease(ctx);
        packed = txPackCursor(packet, pixels, w, h, x, y);
    }
    free(pixels);
    return packed;
}

static void txUpdateCursor(TXCursorBridge *cursor) {
    if (cursor->fd < 0) return;
    // Login and display transitions can reset WindowServer's hide state.
    // Balance our request before reacquiring it and resending the shape.
    if (cursor->hidden && CGCursorIsVisible()) {
        CGDisplayShowCursor(kCGDirectMainDisplay);
        cursor->hidden = NO;
    }
    uint32_t seed = cursor->seed();
    if (cursor->hidden && cursor->last == seed) return;
    TXCursor packet = {.magic = TXCursorMagic};
    @try {
        NSCursor *shape = NSCursor.currentSystemCursor;
        NSImage *image = shape.image;
        CGImageRef cg = [image CGImageForProposedRect:NULL context:nil hints:nil];
        if (!cg) return;
        NSSize size = image.size;
        NSPoint hot = shape.hotSpot;
        if (!(size.width > 0 && size.height > 0 && size.width <= 1024 && size.height <= 1024 &&
              isfinite(hot.x) && isfinite(hot.y))) return;
        // Try native pixels first. Bound the temporary bitmap for custom cursors.
        CGFloat side = fmax(size.width, size.height);
        if (side > 128 || !txRenderCursor(&packet, cg, size, hot, 1.0)) {
            if (side <= TXCursorSide || !txRenderCursor(&packet, cg, size, hot, TXCursorSide / side))
                return;
        }
    } @catch (NSException *exception) {
        (void)exception;
        return;
    }
    BOOL first = !cursor->hidden;
    if (first) {
        if (!CGCursorIsVisible()) return;
        if (CGDisplayHideCursor(kCGDirectMainDisplay) != kCGErrorSuccess) {
            txEndCursor(cursor);
            return;
        }
        cursor->hidden = YES;
        if (CGCursorIsVisible()) {
            txEndCursor(cursor);
            return;
        }
    }
    ssize_t n = write(cursor->fd, &packet, sizeof packet);
    if (n == sizeof packet) cursor->last = seed;
    else if (first || n >= 0 || (errno != EAGAIN && errno != EINTR)) txEndCursor(cursor);
}

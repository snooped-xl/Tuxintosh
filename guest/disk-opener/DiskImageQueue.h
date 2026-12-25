// SPDX-License-Identifier: GPL-3.0-or-later
// Shared queue transport for the Finder viewer and the command line client.
#pragma once
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *const Inbox = @"/Library/Application Support/Apfelkern/DiskImages";

static BOOL validField(NSString *text) {
    return text.length && [text rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location == NSNotFound &&
        [text rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location == NSNotFound;
}

// Foundation can shorten /private/tmp to /tmp when standardizing a path.
// The host walks real directories only, so expand these two macOS aliases.
static NSString *imageSource(NSString *path) {
    NSString *standard = path.stringByStandardizingPath;
    if ([standard hasPrefix:@"/tmp/"] || [standard hasPrefix:@"/var/folders/"])
        return [@"/private" stringByAppendingString:standard];
    return standard;
}

// A direct child of /Volumes only. Do not normalize "a/../b" into a request.
static BOOL isVolumePath(NSString *name) {
    if (![name hasPrefix:@"/Volumes/"] || !validField(name)) return NO;
    NSString *leaf = [name substringFromIndex:9];
    return leaf.length && ![leaf containsString:@"/"] && ![leaf isEqualToString:@"."] && ![leaf isEqualToString:@".."];
}

static BOOL isDiskDevice(NSString *name) {
    if (![name hasPrefix:@"/dev/disk"] || !validField(name)) return NO;
    const char *p = name.UTF8String + 9;
    size_t length = strspn(p, "0123456789");
    if (!length) return NO;
    p += length;
    if (*p == 's') {
        length = strspn(++p, "0123456789");
        if (!length) return NO;
        p += length;
    }
    return *p == 0;
}

static NSString *uniqueID(void) {
    return [[NSUUID.UUID.UUIDString stringByReplacingOccurrencesOfString:@"-" withString:@""] lowercaseString];
}

static int queueFD(void) {
    return open(Inbox.fileSystemRepresentation, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
}

// Write a complete UTF-8 request before publishing it to the host.
static BOOL submit(int dir, NSString *token, NSString *payload) {
    const char *tmp = [token stringByAppendingString:@".part"].UTF8String;
    const char *request = [token stringByAppendingString:@".request"].UTF8String;
    NSData *data = [payload dataUsingEncoding:NSUTF8StringEncoding];
    if (!data.length || data.length > 4096) return NO;
    int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return NO;
    size_t pos = 0;
    while (pos < data.length) {
        ssize_t wrote = write(fd, (const char *)data.bytes + pos, data.length - pos);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) break;
        pos += (size_t)wrote;
    }
    BOOL ok = (close(fd) == 0 && pos == data.length && renameat(dir, tmp, dir, request) == 0);
    if (!ok) unlinkat(dir, tmp, 0);
    return ok;
}

// nil means that there is no reply yet. Discard malformed replies rather than
// acting on truncated text or following a symlink sent in place of a file.
static NSString *readReply(int dir, NSString *token) {
    const char *name = [token stringByAppendingString:@".reply"].UTF8String;
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) return nil;
        if (errno == ELOOP) unlinkat(dir, name, 0);
        return @"ERR\nCannot read the disk image service response.";
    }
    struct stat st;
    NSMutableData *data = nil;
    ssize_t pos = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 256 * 1024) {
        data = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
        char *buf = data.mutableBytes;
        while (pos < st.st_size) {
            ssize_t n = read(fd, buf + pos, (size_t)(st.st_size - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        if (pos != st.st_size || memchr(buf, 0, (size_t)pos)) pos = 0;
    }
    close(fd);
    unlinkat(dir, name, 0);
    NSString *text = pos ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    return text ?: @"ERR\nThe disk image service returned an invalid reply.";
}

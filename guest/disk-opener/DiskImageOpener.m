// SPDX-License-Identifier: GPL-3.0-or-later
// Finder opens a read-only volume or the host's extracted copy. The opener
// never starts installers or applications from the image.
#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import "DiskImageQueue.h"
#include <sys/mount.h>

static NSString *const Identifier = @"org.apfelkern.diskimageopener";
static NSString *const UDIF = @"com.apple.disk-image-udif";
static NSString *const Mounter = @"/System/Library/CoreServices/DiskImageMounter.app";
static NSString *const SavedViewer = @"PriorUDIFViewer";
static const NSTimeInterval Timeout = 180.0;

static BOOL checkQueue(void) {
    int fd = queueFD();
    if (fd < 0) return NO;
    NSString *idString = uniqueID();
    const char *first = [idString stringByAppendingString:@".part"].UTF8String;
    const char *second = [idString stringByAppendingString:@".check"].UTF8String;
    int probe = openat(fd, first, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    BOOL ok = NO;
    if (probe >= 0) {
        close(probe);
        if (!renameat(fd, first, fd, second)) ok = unlinkat(fd, second, 0) == 0;
        else unlinkat(fd, first, 0);
    }
    close(fd);
    return ok;
}

// LaunchServices allows a per-role choice. Use only the Viewer of the UDIF
// type, leaving the parent disk-image type and every other role untouched.
static NSString *viewer(void) {
    return CFBridgingRelease(LSCopyDefaultRoleHandlerForContentType((__bridge CFStringRef)UDIF, kLSRolesViewer));
}

static BOOL sameID(NSString *a, NSString *b) {
    return a.length && b.length && [a caseInsensitiveCompare:b] == NSOrderedSame;
}

static int configure(BOOL change, BOOL restore) {
    NSBundle *app = NSBundle.mainBundle;
    if (!sameID(app.bundleIdentifier, Identifier)) {
        fprintf(stderr, "Run the executable inside the installed application bundle.\n");
        return 1;
    }
    BOOL ready = checkQueue();
    printf("Disk image queue: %s\n", ready ? "read/write" : "unavailable");
    if (change && !restore && !ready) return 2;
    if (change && !restore) {
        OSStatus result = LSRegisterURL((__bridge CFURLRef)app.bundleURL, true);
        if (result) {
            fprintf(stderr, "LaunchServices registration failed (%d).\n", (int)result);
            return 3;
        }
    }
    UTType *type = [UTType typeWithFilenameExtension:@"dmg"];
    printf(".dmg type: %s\n", type.identifier.UTF8String ?: "unknown");
    if (![type.identifier isEqualToString:UDIF] && !restore) {
        fprintf(stderr, "No change made to the broader disk-image default.\n");
        return 4;
    }
    NSString *before = viewer();
    NSUserDefaults *prefs = NSUserDefaults.standardUserDefaults;
    NSString *prior = [prefs stringForKey:SavedViewer];
    NSString *wanted = restore ? (prior.length ? prior : @"com.apple.DiskImageMounter") : Identifier;
    if (change && !sameID(before, wanted)) {
        if (restore && !sameID(before, Identifier)) {
            fprintf(stderr, "A different viewer is already selected. No change made.\n");
            return 5;
        }
        if (!restore) {
            [prefs setObject:(before.length ? before : @"com.apple.DiskImageMounter") forKey:SavedViewer];
            [prefs synchronize];
        }
        OSStatus status = LSSetDefaultRoleHandlerForContentType((__bridge CFStringRef)UDIF,
                   kLSRolesViewer, (__bridge CFStringRef)wanted);
        printf("LaunchServices viewer change: %d\n", (int)status);
        if (status) return 6;
    }
    NSString *current = viewer();
    NSURL *openURL = type ? [NSWorkspace.sharedWorkspace URLForApplicationToOpenContentType:type] : nil;
    NSString *resolved = openURL ? [NSBundle bundleWithURL:openURL].bundleIdentifier : nil;
    printf("Viewer: %s\nFinder default: %s\n", current.UTF8String ?: "unknown", resolved.UTF8String ?: "unknown");
    BOOL correct = sameID(current, wanted) && sameID(resolved, wanted);
    if (!correct) fprintf(stderr, "The selected application could not be verified.\n");
    return !correct ? 7 : (!ready && !restore ? 2 : 0);
}

static BOOL permittedDirectory(NSString *path) {
    if (!path.isAbsolutePath || ![path isEqualToString:path.stringByStandardizingPath]) return NO;
    if (isVolumePath(path)) {
        struct stat st;
        struct statfs fs;
        const char *name = path.fileSystemRepresentation;
        if (lstat(name, &st) || !S_ISDIR(st.st_mode) || statfs(name, &fs) ||
            !(fs.f_flags & MNT_RDONLY) || !memchr(fs.f_mntonname, 0, sizeof(fs.f_mntonname)) ||
            strcmp(fs.f_mntonname, name) || !memchr(fs.f_mntfromname, 0, sizeof(fs.f_mntfromname))) return NO;
        return isDiskDevice([NSString stringWithUTF8String:fs.f_mntfromname]);
    }
    NSString *root = [NSHomeDirectory() stringByAppendingPathComponent:@"Downloads/Opened Disk Images"];
    if (![path.stringByDeletingLastPathComponent isEqualToString:root]) return NO;
    struct stat st;
    if (lstat(path.fileSystemRepresentation, &st) || !S_ISDIR(st.st_mode)) return NO;
    NSString *actual = path.stringByResolvingSymlinksInPath;
    return [actual isEqualToString:path] && ![NSWorkspace.sharedWorkspace isFilePackageAtPath:path];
}

@interface Opener : NSObject <NSApplicationDelegate>
@end

@implementation Opener {
    NSMutableDictionary<NSString *, NSString *> *_files;
    NSMutableDictionary<NSString *, NSNumber *> *_started;
    NSTimer *_poll;
    NSPanel *_panel;
    NSTextField *_text;
    NSTimer *_dismiss;
}

- (instancetype)init {
    if ((self = [super init])) {
        _files = [NSMutableDictionary dictionary];
        _started = [NSMutableDictionary dictionary];
    }
    return self;
}

// A nonactivating panel leaves Finder usable, including while another image is
// being opened. It disappears on its own and can also be closed immediately.
- (void)notice:(NSString *)message duration:(NSTimeInterval)seconds {
    if (!_panel) {
        _panel = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 420, 102)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskNonactivatingPanel
            backing:NSBackingStoreBuffered defer:NO];
        _panel.title = @"Disk Image Opener";
        _panel.releasedWhenClosed = NO;
        _panel.hidesOnDeactivate = NO;
        _panel.level = NSFloatingWindowLevel;
        _text = [NSTextField wrappingLabelWithString:@""];
        _text.frame = NSMakeRect(20, 12, 380, 72);
        [_panel.contentView addSubview:_text];
        [_panel center];
    }
    _text.stringValue = message;
    [_panel orderFrontRegardless];
    [_dismiss invalidate];
    _dismiss = [NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO block:^(NSTimer *timer) {
        (void)timer;
        [self->_panel orderOut:nil];
        self->_dismiss = nil;
    }];
}

- (void)handleReply:(NSString *)reply {
    NSArray<NSString *> *lines = [reply componentsSeparatedByString:@"\n"];
    if ([lines.firstObject isEqualToString:@"ERR"]) {
        [self notice:lines.count > 1 && lines[1].length ? lines[1] : @"This disk image could not be opened." duration:16];
        return;
    }
    if (![lines.firstObject isEqualToString:@"OK"] || lines.count < 2 || !permittedDirectory(lines[1])) {
        [self notice:@"The disk image service did not return a valid volume or folder." duration:14];
        return;
    }
    NSURL *folder = [NSURL fileURLWithPath:lines[1] isDirectory:YES];
    NSURL *finder = [NSURL fileURLWithPath:@"/System/Library/CoreServices/Finder.app" isDirectory:YES];
    [NSWorkspace.sharedWorkspace openURLs:@[folder] withApplicationAtURL:finder
        configuration:[NSWorkspaceOpenConfiguration configuration]
        completionHandler:^(NSRunningApplication *app, NSError *error) {
            (void)app;
            if (error) dispatch_async(dispatch_get_main_queue(), ^{
                NSString *message = isVolumePath(lines[1])
                    ? @"In Finder, choose Go to Folder and enter /Volumes to see the mounted image."
                    : @"Open the Opened Disk Images folder in Downloads to see the extracted files.";
                [self notice:message duration:16];
            });
        }];
    if (lines.count > 2 && lines[2].length) [self notice:lines[2] duration:16];
}

- (void)tick:(NSTimer *)timer {
    int dir = queueFD();
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    for (NSString *token in _files.allKeys) {
        NSString *reply = dir >= 0 ? readReply(dir, token) : @"ERR\nThe disk image service folder is unavailable.";
        if (!reply && now - _started[token].doubleValue < Timeout) continue;
        if (dir >= 0 && !reply) unlinkat(dir, [token stringByAppendingString:@".request"].UTF8String, 0);
        [_files removeObjectForKey:token];
        [_started removeObjectForKey:token];
        [self handleReply:reply ?: @"ERR\nThe disk image service did not respond within three minutes."];
    }
    if (dir >= 0) close(dir);
    if (!_files.count) {
        [timer invalidate];
        _poll = nil;
    }
}

- (BOOL)enqueue:(NSString *)path {
    if (!path.isAbsolutePath || !validField(path))
        return NO;
    // UDIF is also used for .img and .udif. Keep these with Apple's original
    // viewer instead of routing them to the .dmg transport.
    NSString *ext = path.pathExtension.lowercaseString;
    if (![ext isEqualToString:@"dmg"]) {
        if (![@[@"img", @"udif", @"dmgpart"] containsObject:ext]) return NO;
        [NSWorkspace.sharedWorkspace openURLs:@[[NSURL fileURLWithPath:path]]
            withApplicationAtURL:[NSURL fileURLWithPath:Mounter isDirectory:YES]
            configuration:[NSWorkspaceOpenConfiguration configuration] completionHandler:nil];
        return YES;
    }
    NSString *source = imageSource(path);
    struct stat st;
    if (!validField(source) || lstat(source.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode)) return NO;
    if ([_files.allValues containsObject:source]) return YES;
    if (_files.count >= 16) return NO;
    NSString *token = uniqueID();
    int dir = queueFD();
    BOOL sent = dir >= 0 && submit(dir, token, [@"VIEW\n" stringByAppendingString:source]);
    if (dir >= 0) close(dir);
    if (!sent) return NO;
    _files[token] = source;
    _started[token] = @(NSProcessInfo.processInfo.systemUptime);
    if (!_poll)
        _poll = [NSTimer scheduledTimerWithTimeInterval:0.25 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    return YES;
}

- (void)application:(NSApplication *)app openFiles:(NSArray<NSString *> *)paths {
    BOOL ok = YES;
    for (NSString *path in paths) if (![self enqueue:path]) ok = NO;
    if (!ok) [self notice:@"Check the disk image file and the connection to Apfelkern, then try again." duration:15];
    [app replyToOpenOrPrint:ok ? NSApplicationDelegateReplySuccess : NSApplicationDelegateReplyFailure];
}

- (BOOL)applicationShouldOpenUntitledFile:(NSApplication *)sender {
    (void)sender;
    [self notice:@"Double-click a DMG in Finder to open a read-only volume or a copy in Downloads." duration:8];
    return NO;
}
@end

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--status")) return configure(NO, NO);
        if (argc == 2 && !strcmp(argv[1], "--register")) return configure(YES, NO);
        if (argc == 2 && !strcmp(argv[1], "--restore")) return configure(YES, YES);
        NSApplication *app = NSApplication.sharedApplication;
        __attribute__((objc_precise_lifetime)) Opener *opener = [Opener new];
        app.delegate = opener;
        [app run];
    }
    return 0;
}

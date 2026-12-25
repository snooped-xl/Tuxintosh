// SPDX-License-Identifier: GPL-3.0-or-later
// Read-only hdiutil operations for the Apfelkern disk image service.
// No AppKit, subprocesses, mounted application launch or automatic download.
#import "DiskImageQueue.h"

typedef enum { Attach, Detach, Info } Operation;

static int fail(NSString *message) {
    fprintf(stderr, "hdiutil: %s\n", message.UTF8String);
    return 1;
}

static int usage(void) {
    fprintf(stderr, "Usage: hdiutil attach [-readonly] [-nobrowse] [-noverify] [-noautoopen]\n"
                    "                       [-mountpoint /Volumes/name] [-plist] [-quiet] image.dmg\n"
                    "       hdiutil detach [-force] [-plist] [-quiet] /Volumes/name | /dev/diskN\n"
                    "       hdiutil info [-plist] [-quiet]\n");
    return 2;
}

static NSString *request(NSString *payload, unsigned seconds) {
    int dir = queueFD();
    if (dir < 0) return @"ERR\nThe Apfelkern disk image service is unavailable.";
    NSString *token = uniqueID();
    if (!submit(dir, token, payload)) {
        close(dir);
        return @"ERR\nCould not submit the disk image request.";
    }
    NSString *reply = nil;
    NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + seconds;
    // The iteration cap also bounds waiting on a guest with a stalled clock.
    for (unsigned i = 0; i <= seconds * 10; ++i) {
        @autoreleasepool {
            reply = readReply(dir, token);
            if (reply || NSProcessInfo.processInfo.systemUptime >= deadline) break;
            usleep(100000);
        }
    }
    if (!reply) {
        unlinkat(dir, [token stringByAppendingString:@".request"].UTF8String, 0);
        // The service may have completed while the request was being cancelled.
        reply = readReply(dir, token);
    }
    close(dir);
    return reply ?: @"ERR\nThe disk image service timed out. Check hdiutil info before retrying.";
}

static BOOL stringField(id value) {
    return [value isKindOfClass:NSString.class] && validField(value);
}

static BOOL renderEntities(NSDictionary *image, NSMutableString *out) {
    NSArray *entities = image[@"system-entities"];
    if (![entities isKindOfClass:NSArray.class] || !entities.count) return NO;
    for (NSDictionary *entity in entities) {
        if (![entity isKindOfClass:NSDictionary.class]) return NO;
        NSString *device = entity[@"dev-entry"], *hint = entity[@"content-hint"], *mount = entity[@"mount-point"];
        if (!stringField(device) || !isDiskDevice(device) || !stringField(hint) ||
            !stringField(mount) || !isVolumePath(mount)) return NO;
        [out appendFormat:@"%@\t%@\t%@\n", device, hint, mount];
    }
    return YES;
}

static BOOL renderResult(NSDictionary *object, Operation op, NSMutableString *out) {
    if (![object isKindOfClass:NSDictionary.class]) return NO;
    if (op == Attach) return renderEntities(object, out);
    if (op == Detach) {
        NSString *device = object[@"dev-entry"];
        if (!stringField(device) || !isDiskDevice(device)) return NO;
        [out appendFormat:@"\"%@\" ejected.\n", device.lastPathComponent];
        return YES;
    }
    NSArray *images = object[@"images"];
    if (![images isKindOfClass:NSArray.class]) return NO;
    for (NSDictionary *image in images) {
        if (![image isKindOfClass:NSDictionary.class]) return NO;
        NSString *path = image[@"image-path"];
        if (!stringField(path) || !path.isAbsolutePath) return NO;
        [out appendFormat:@"================================================\nimage-path      : %@\n", path];
        if (!renderEntities(image, out)) return NO;
    }
    return YES;
}

static int respond(NSString *reply, Operation op, BOOL plist, BOOL quiet) {
    if ([reply hasPrefix:@"ERR\n"]) {
        NSString *line = [[reply substringFromIndex:4] componentsSeparatedByString:@"\n"].firstObject;
        return fail(validField(line) ? line : @"The disk image service declined the request.");
    }
    NSString *bad = @"The disk image service returned an invalid result.";
    if (![reply hasPrefix:@"OK\n"]) return fail(bad);
    NSData *raw = [[reply substringFromIndex:3] dataUsingEncoding:NSUTF8StringEncoding];
    NSPropertyListFormat format = 0;
    NSDictionary *object = [NSPropertyListSerialization propertyListWithData:raw options:NSPropertyListImmutable
                                                                     format:&format error:nil];
    NSMutableString *text = [NSMutableString string];
    if (format != NSPropertyListXMLFormat_v1_0 || !renderResult(object, op, text)) return fail(bad);
    // Explicit machine-readable output takes precedence over progress suppression.
    if (quiet && !plist) return 0;
    NSData *output = plist ? raw : [text dataUsingEncoding:NSUTF8StringEncoding];
    if (fwrite(output.bytes, 1, output.length, stdout) != output.length || fflush(stdout))
        return fail(@"Could not write the result.");
    return 0;
}

static int command(int argc, const char **argv) {
    if (argc < 2) return usage();
    NSString *verb = [NSString stringWithUTF8String:argv[1]];
    Operation op;
    if ([@[@"attach", @"mount"] containsObject:verb]) op = Attach;
    else if ([@[@"detach", @"unmount", @"eject"] containsObject:verb]) op = Detach;
    else if ([verb isEqualToString:@"info"]) op = Info;
    else return usage();

    BOOL plist = NO, quiet = NO, nobrowse = NO, force = NO, options = YES;
    NSString *path = nil, *mount = nil;
    for (int i = 2; i < argc; ++i) {
        NSString *arg = [NSString stringWithUTF8String:argv[i]];
        if (!validField(arg)) return fail(@"Use a nonempty UTF-8 argument without control characters.");
        if (!options || ![arg hasPrefix:@"-"]) {
            if (op == Info || path) return usage();
            path = arg;
        } else if ([arg isEqualToString:@"--"]) options = NO;
        else if ([arg isEqualToString:@"-plist"]) plist = YES;
        else if ([arg isEqualToString:@"-quiet"]) quiet = YES;
        else if (op == Detach && [arg isEqualToString:@"-force"]) force = YES;
        else if (op == Attach && [arg isEqualToString:@"-nobrowse"]) nobrowse = YES;
        else if (op == Attach && [arg isEqualToString:@"-mountpoint"]) {
            if (mount || ++i >= argc) return usage();
            mount = [NSString stringWithUTF8String:argv[i]];
            if (!isVolumePath(mount)) return fail(@"The mount point must be a single name under /Volumes.");
        } else if (op == Attach && [@[@"-readonly", @"-noverify", @"-noautoopen"] containsObject:arg]) {
            // This service only mounts read-only and never opens a viewer from the CLI.
        } else {
            return fail([NSString stringWithFormat:@"Unsupported option %@ for %@. Apfelkern supports read-only DMG volumes.", arg, verb]);
        }
    }
    if (op != Info && !path) return usage();
    NSString *payload;
    if (op == Attach) {
        if (!path.isAbsolutePath)
            path = [NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:path];
        path = imageSource(path);
        struct stat st;
        if (!path.isAbsolutePath || !validField(path) || ![path.pathExtension.lowercaseString isEqualToString:@"dmg"] ||
            lstat(path.fileSystemRepresentation, &st) || !S_ISREG(st.st_mode))
            return fail(@"Specify an existing regular .dmg file.");
        payload = [NSString stringWithFormat:@"APF-ATTACH\n%@\n%@\n%d", path, mount ?: @"", nobrowse ? 1 : 0];
    } else if (op == Detach) {
        if ([path hasPrefix:@"/Volumes/"] && [path hasSuffix:@"/"]) path = [path substringToIndex:path.length - 1];
        if (!isVolumePath(path) && !isDiskDevice(path))
            return fail(@"Specify a mounted image by /Volumes/name or /dev/diskN.");
        payload = [NSString stringWithFormat:@"APF-DETACH\n%@\n%d", path, force ? 1 : 0];
    } else payload = @"APF-INFO";
    return respond(request(payload, op == Attach ? 180 : op == Detach ? 30 : 10), op, plist, quiet);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        return command(argc, argv);
    }
}

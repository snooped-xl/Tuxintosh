// SPDX-License-Identifier: GPL-3.0-or-later
#import "Index.h"
#include "FeedRules.h"
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>
#include <errno.h>

static NSString *const cursorFile=@"TuxIndex-v1.json";

static const int folderFlags=O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW;

BOOL LinuxMounted(void) {
    struct statfs fs;
    return !statfs(LinuxVolume.fileSystemRepresentation,&fs) &&
        !strcmp(fs.f_mntonname,LinuxVolume.fileSystemRepresentation) && !strcmp(fs.f_fstypename,"linuxfs");
}
BOOL IsProjected(NSString *p) {
    return [p isKindOfClass:NSString.class] && projectedPath(p.UTF8String,[p lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) && p.fileSystemRepresentation!=NULL;
}
static int inbox(void) {
    int dir=open(NSHomeDirectory().fileSystemRepresentation,folderFlags);
    for (NSString *component in @[@"Library",@"Caches",@"Apfelkern",@"LinuxSearch"]) {
        if (dir<0) return -1;
        int next=openat(dir,component.UTF8String,folderFlags);
        close(dir);dir=next;
    }
    if (dir<0) return -1;
    struct stat st;
    if (fstat(dir,&st) || st.st_uid!=geteuid() || (st.st_mode&0077)) {close(dir);return -1;}
    return dir;
}
static NSData *readFile(int dir,NSString *name,NSUInteger max,BOOL consume) {
    int fd=openat(dir,name.UTF8String,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) return nil;
    struct stat s;
    if (fstat(fd,&s) || s.st_uid!=geteuid() || !S_ISREG(s.st_mode) || s.st_nlink!=1 ||
        s.st_size<1 || (uint64_t)s.st_size>max) {close(fd);return nil;}
    if (consume) unlinkat(dir,name.UTF8String,0);
    NSMutableData *data=[NSMutableData dataWithLength:(NSUInteger)s.st_size];
    NSUInteger used=0;
    while (used<data.length) {
        ssize_t n=read(fd,(uint8_t *)data.mutableBytes+used,data.length-used);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        used+=n;
    }
    close(fd);
    return used==data.length ? data : nil;
}
static BOOL enabledAt(int dir) {
    struct stat st;
    if (fstatat(dir,"enabled",&st,AT_SYMLINK_NOFOLLOW)) return errno==ENOENT;
    NSData *value=readFile(dir,@"enabled",8,NO);
    return settingOn(value.bytes,value.length);
}
BOOL LinuxEnabled(void) {
    int dir=inbox();
    if (dir<0) return NO;
    BOOL enabled=enabledAt(dir);
    close(dir);
    return enabled && LinuxMounted();
}
static NSDictionary *dictionary(NSData *packet) {
    if (!packet) return nil;
    id object=[NSJSONSerialization JSONObjectWithData:packet options:0 error:nil];
    return [object isKindOfClass:NSDictionary.class] ? object : nil;
}
static BOOL atomicWrite(int dir,NSString *name,NSDictionary *object) {
    NSData *bytes=[NSJSONSerialization dataWithJSONObject:object options:0 error:nil];
    if (!bytes || bytes.length>16384) return NO;
    NSString *tmp=[@"." stringByAppendingString:[name hasPrefix:@"query-"]?name:NSUUID.UUID.UUIDString.lowercaseString];
    int fd=openat(dir,tmp.UTF8String,O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW|O_WRONLY,0600);
    if (fd<0) return NO;
    NSUInteger used=0;
    while (used<bytes.length) {
        ssize_t n=write(fd,(const uint8_t *)bytes.bytes+used,bytes.length-used);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) break;
        used+=n;
    }
    BOOL ok=!close(fd) && used==bytes.length && !renameat(dir,tmp.UTF8String,dir,name.UTF8String);
    if (!ok) unlinkat(dir,tmp.UTF8String,0);
    return ok;
}
static BOOL validCursor(NSDictionary *d) {
    return [d[@"epoch"] isKindOfClass:NSString.class] && [d[@"epoch"] length]<=128 &&
        [d[@"after"] isKindOfClass:NSNumber.class] && [d[@"after"] longLongValue]>=0;
}
static NSDictionary *fetch(int dir,NSDictionary *cursor) {
    NSString *token=NSUUID.UUID.UUIDString.lowercaseString;
    NSString *req=[NSString stringWithFormat:@"sync-%@.json",token];
    NSString *rsp=[NSString stringWithFormat:@"batch-%@.json",token];
    NSDictionary *packet=@{@"v":@1,@"id":token,@"after":cursor[@"after"],@"epoch":cursor[@"epoch"],@"limit":@(feedLimit)};
    if (!atomicWrite(dir,req,packet)) return nil;
    NSData *data=nil;
    for (int n=0;n<118;n++) {
        data=readFile(dir,rsp,feedPageBytes,YES);
        if (data) break;
        usleep(n<8 ? 3000 : 15000);
    }
    unlinkat(dir,req.UTF8String,0);
    NSDictionary *reply=dictionary(data);
    if (![reply[@"v"] isEqual:@1] || ![reply[@"id"] isEqual:token] || !validCursor(reply) ||
        ![reply[@"items"] isKindOfClass:NSArray.class] || [reply[@"items"] count]>feedLimit) return nil;
    for (NSString *key in @[@"enabled",@"more",@"reset",@"indexing"])
        if (![reply[key] isKindOfClass:NSNumber.class]) return nil;
    BOOL reset=[reply[@"reset"] boolValue];
    if (!goodProgress([reply[@"epoch"] isEqual:cursor[@"epoch"]],[cursor[@"after"] longLongValue],[reply[@"after"] longLongValue],
                      reset,[reply[@"more"] boolValue],[reply[@"items"] count])) return nil;
    return reply;
}

#include "QuickLinux.inc"

@implementation LinuxFeed {
    BOOL _disabled, _invalid, _absent;
    NSUInteger _published;
}
- (void)invalidate {
    _invalid=YES; _disabled=NO; _absent=NO;
    int dir=inbox();
    if (dir>=0) {unlinkat(dir,cursorFile.UTF8String,0);close(dir);}
}
- (SyncResult)disable:(int)dir {
    if (!_disabled || _invalid) {
        if (!DropDomain(LinuxDomain)) return SyncFailure;
        if (dir>=0 && !atomicWrite(dir,cursorFile,@{@"epoch":@"disabled",@"after":@0})) return SyncFailure;
        _disabled=YES;_invalid=NO;
        fprintf(stderr,"SPOTLIGHT_LINUX enabled=0 purged=1\n");
    }
    return SyncDisabled;
}
- (SyncResult)lockedPoll:(int)dir {
    if (!enabledAt(dir) || !LinuxMounted()) return [self disable:dir];
    _disabled=NO;
    NSDictionary *state=_invalid ? nil : dictionary(readFile(dir,cursorFile,1024,NO));
    if (!validCursor(state)) state=@{@"epoch":@"",@"after":@0};
    NSDictionary *batch=fetch(dir,state);
    if (!enabledAt(dir)) return [self disable:dir];
    if (!batch) return SyncFailure;
    if (![batch[@"enabled"] boolValue]) return [self disable:dir];
    NSMutableDictionary *last=[NSMutableDictionary dictionary];
    for (id r in batch[@"items"]) {
        if (![r isKindOfClass:NSDictionary.class] || !IsProjected(r[@"path"])) return SyncFailure;
        if (![r[@"deleted"] isEqual:@YES] &&
            (![r[@"dir"] isKindOfClass:NSNumber.class] || ![r[@"size"] isKindOfClass:NSNumber.class] ||
             [r[@"size"] longLongValue]<0 || ![r[@"mtime"] isKindOfClass:NSNumber.class] ||
             ![r[@"text"] isKindOfClass:NSString.class] ||
             [r[@"text"] lengthOfBytesUsingEncoding:NSUTF8StringEncoding]>feedTextBytes)) return SyncFailure;
        last[r[@"path"]]=r;
    }
    NSMutableArray *remove=[NSMutableArray array],*upsert=[NSMutableArray array];
    for (NSString *path in last) {
        NSDictionary *r=last[path];
        if ([r[@"deleted"] isEqual:@YES]) [remove addObject:path];
        else [upsert addObject:SearchItem(path,[r[@"dir"] boolValue],r)];
    }
    if (!enabledAt(dir)) return [self disable:dir];
    BOOL reset=[batch[@"reset"] boolValue] || _invalid;
    if (reset && !DropDomain(LinuxDomain)) return SyncFailure;
    if (!ChangeItems(remove,NO) || !ChangeItems(upsert,YES)) return SyncFailure;
    if (!enabledAt(dir)) return [self disable:dir];
    // Replay is safe. Never move the cursor until every corresponding
    // Core Spotlight operation has acknowledged success.
    NSDictionary *next=@{@"epoch":batch[@"epoch"],@"after":batch[@"after"]};
    if ((reset || ![state isEqual:next]) && !atomicWrite(dir,cursorFile,next)) return SyncFailure;
    _invalid=NO;
    if (reset || (last.count && (++_published%32==0 || ![batch[@"more"] boolValue]))) fprintf(stderr,"SPOTLIGHT_LINUX enabled=1 reset=%d upsert=%lu delete=%lu more=%d\n",reset,upsert.count,remove.count,[batch[@"more"] boolValue]);
    if ([batch[@"more"] boolValue]) return SyncMore;
    return [batch[@"indexing"] boolValue] ? SyncIndexing : SyncIdle;
}
- (SyncResult)poll {
    int dir=inbox();
    if (dir<0) {
        if (!_absent) {
            if (!DropDomain(LinuxDomain)) return SyncFailure;
            _absent=YES;_invalid=YES;
        }
        return SyncDisabled;
    }
    _absent=NO;
    int lock=openat(dir,"TuxIndex.lock",O_CREAT|O_WRONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK,0600);
    struct stat st;
    SyncResult result=SyncFailure;
    if (lock>=0 && !fstat(lock,&st) && st.st_uid==geteuid() && S_ISREG(st.st_mode) && st.st_nlink==1 &&
        !flock(lock,LOCK_EX|LOCK_NB)) result=[self lockedPoll:dir];
    if (lock>=0) close(lock);
    close(dir);
    return result;
}
@end

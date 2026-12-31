// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise real scanning and upload preparation with CPU-backed test storage.
// A nil drawable stops submission before any Metal operation is needed.
#import <unistd.h>
#import <errno.h>
#import <assert.h>
#import <stdint.h>
#import <limits.h>
#import <stdio.h>
#import <sys/uio.h>

enum Failure { Normal, Interrupt, Short, EarlyEOF, BadMap, Stale, IOError, Unsupported, BadAfterPartial, ReplaceOnFallback };
static enum Failure failure;
static unsigned directReads, vectorReads, submitted;
static unsigned char *region;
static char json[PATH_MAX],replacement[PATH_MAX],bgra[PATH_MAX];
static ssize_t probeRead(int fd,void *dst,size_t count) {
    if(region && dst==region+13 && failure==EarlyEOF){failure=Normal;return 0;}
    if(dst!=region)return read(fd,dst,count);
    ++directReads;
    switch(failure){
        case Interrupt:failure=Normal;errno=EINTR;return -1;
        case BadMap:failure=Normal;errno=EFAULT;return -1;
        case IOError:failure=Normal;errno=EIO;return -1;
        case Short:failure=Normal;return read(fd,dst,13);
        case EarlyEOF:return read(fd,dst,13);
        case Stale:failure=Normal;assert(!rename(replacement,json));break;
        case Unsupported:case BadAfterPartial:case ReplaceOnFallback:assert(0);break;
        case Normal:break;
    }
    return read(fd,dst,count);
}
static ssize_t probeReadv(int fd,const struct iovec *rows,int count) {
    ++vectorReads;
    assert(count>=1 && count<=128);
    if(rows[0].iov_base!=region){
        if(failure==EarlyEOF){failure=Normal;return 0;}
        if(failure==BadAfterPartial){failure=Normal;errno=EFAULT;return -1;}
        return readv(fd,rows,count);
    }
    switch(failure){
        case Interrupt:failure=Normal;errno=EINTR;return -1;
        case BadMap:failure=Normal;errno=EFAULT;return -1;
        case Unsupported:failure=Normal;errno=EINVAL;return -1;
        case ReplaceOnFallback:
            failure=Normal;assert(!rename(replacement,bgra));errno=EFAULT;return -1;
        case IOError:failure=Normal;errno=EIO;return -1;
        case Stale:failure=Normal;assert(!rename(replacement,json));break;
        case Short:case EarlyEOF:case BadAfterPartial:{
            assert(count>1 && rows[1].iov_len>13);
            struct iovec part[2]={rows[0],rows[1]};
            part[1].iov_len=13;
            if(failure==Short)failure=Normal;
            return readv(fd,part,2);
        }
        case Normal:break;
    }
    return readv(fd,rows,count);
}
#define read probeRead
#define readv probeReadv
#define main unusedPortalMain
#include "../mac/SurfaceHost.m"
#undef main
#undef readv
#undef read

@interface TestStorage : NSObject
@property(nonatomic,strong) NSMutableData *data;
@end
@implementation TestStorage
- (NSUInteger)length {return _data.length;}
- (void *)contents {return _data.mutableBytes;}
@end

static NSData *expected;
static BOOL borrowed;
@interface TestSurface : Surface
- (void)stage:(TestStorage *)buffer size:(NSSize)size;
@end
@implementation TestSurface
- (void)stage:(TestStorage *)buffer size:(NSSize)size {
    staging=(id)buffer;
    extent=size;
    frames=3;
}
- (void)apply:(NSDictionary *)d parent:(Surface *)owner {
    assert(!owner && [d[@"id"] isEqual:@42]);
}
- (id<MTLCommandBuffer>)submit:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token {
    assert(!token && !self.pending);
    assert((pixels.bytes==region)==borrowed);
    NSUInteger stride=(4*(NSUInteger)size.width+255)&~(NSUInteger)255;
    assert(pixels.length==(borrowed ? stride*(NSUInteger)size.height : expected.length));
    if(!borrowed)assert([pixels isEqualToData:expected]);
    // Exercise the production contiguous and padded-row staging branches.
    assert(!metal && !gpu && !queue && ![super submit:pixels size:size dmaSequence:token]);
    for(NSUInteger row=0;row<(NSUInteger)size.height;++row)
        assert(!memcmp(region+row*stride,(const char*)expected.bytes+row*4*(NSUInteger)size.width,4*(NSUInteger)size.width));
    ++submitted;
    return nil;
}
@end

@interface TestHost : Host
- (void)install:(TestSurface *)surface;
@end
@implementation TestHost
- (void)watch {}
- (void)install:(TestSurface *)surface {windows=[@{@42:surface} mutableCopy];}
@end
static void put(const char *path,NSData *data) {
    int fd=open(path,O_CREAT|O_WRONLY|O_TRUNC|O_NOFOLLOW,0600);
    assert(fd>=0 && write(fd,data.bytes,data.length)==(ssize_t)data.length && !close(fd));
}
static void meta(const char *path,unsigned seq,unsigned w){
    NSDictionary *d=@{@"id":@42,@"session":@53,@"transport":@"shm",@"seq":@(seq),@"height":@4,@"width":@(w)};
    put(path,[NSJSONSerialization dataWithJSONObject:d options:0 error:nil]);
}
static void paired(unsigned seq,unsigned w) {
    struct stat st;
    assert(!stat(bgra,&st));
    NSString *inode=[NSString stringWithFormat:@"%llu",(unsigned long long)st.st_ino];
    NSDictionary *d=@{@"id":@42,@"session":@53,@"transport":@"shm",@"seq":@(seq),
                      @"height":@4,@"width":@(w),@"shm_inode":inode};
    put(json,[NSJSONSerialization dataWithJSONObject:d options:0 error:nil]);
}
static NSData *pattern(unsigned seq,unsigned w) {
    NSMutableData *data=[NSMutableData dataWithLength:w*4*4];
    for(NSUInteger i=0;i<data.length;++i)((unsigned char *)data.mutableBytes)[i]=(unsigned char)(seq+i*57+i/23);
    return data;
}
int main(void) {
    @autoreleasepool {
        setvbuf(stdout,NULL,_IONBF,0);
        char folder[]="/tmp/tux-shm-XXXXXX";
        assert(mkdtemp(folder));
        root=[NSString stringWithUTF8String:folder];
        sessionWindows=YES;
        snprintf(json,sizeof json,"%s/win-42.json",folder);
        snprintf(replacement,sizeof replacement,"%s/.pending",folder);
        snprintf(bgra,sizeof bgra,"%s/win-42.bgra",folder);
        NSSize size=NSMakeSize(128,4);
        TestHost *host=[TestHost new];
        TestStorage *buffer=[TestStorage new];
        buffer.data=[NSMutableData dataWithLength:8192];
        region=buffer.data.mutableBytes;
        TestSurface *surface=[[TestSurface alloc]initWithFrame:NSMakeRect(0,0,128,4)];
        surface.key=42;surface.session=53;
        assert(![surface packedStorage:size]);
        [surface stage:buffer size:NSMakeSize(121,4)];
        assert(![surface packedStorage:NSMakeSize(121,4)]);
        [surface stage:buffer size:size];
        [host install:surface];
        meta(json,1,128);expected=pattern(1,128);put(bgra,expected);borrowed=YES;
        [host tick:nil];
        assert(submitted==1 && directReads==1);
        surface.pending=1;
        meta(json,2,128);put(bgra,pattern(2,128));
        [host tick:nil];
        assert(![surface packedStorage:size] && surface.newest==2 && submitted==1 && directReads==1);
        assert(!memcmp(region,expected.bytes,expected.length));
        surface.pending=0;surface.sequence=1;
        puts("PASS aligned read used the same storage and a pending frame blocked writes");
        expected=pattern(2,128);
        failure=IOError;[host tick:nil];
        assert(submitted==1 && !memcmp(region,pattern(1,128).bytes,expected.length));
        failure=EarlyEOF;[host tick:nil];
        assert(submitted==1 && !memcmp(region,expected.bytes,13) && memcmp(region,expected.bytes,expected.length));
        put(bgra,[NSMutableData dataWithLength:expected.length-1]);[host tick:nil];
        put(bgra,[NSMutableData dataWithLength:expected.length+1]);[host tick:nil];
        assert(submitted==1 && directReads==3);
        put(bgra,expected);
        meta(replacement,3,128);
        failure=Stale;[host tick:nil];
        assert(submitted==1 && directReads==4);
        puts("PASS I/O error, partial EOF, wrong lengths and same-size sequence replacement did not submit stale data");
        expected=pattern(3,128);put(bgra,expected);
        failure=Interrupt;[host tick:nil];
        assert(submitted==2 && directReads==6);
        failure=Short;[host tick:nil];
        assert(submitted==3 && directReads==7);
        borrowed=NO;failure=BadMap;[host tick:nil];
        assert(submitted==4 && directReads==8);
        puts("PASS interrupted read, split read, full replacement and mapped-memory fallback");
        meta(json,4,64);expected=pattern(4,64);put(bgra,expected);
        [host tick:nil];assert(submitted==5 && directReads==8);
        meta(json,5,421);expected=pattern(5,421);put(bgra,expected);
        [host tick:nil];assert(submitted==6 && !vectorReads);
        memset(region,0x7b,8192);
        borrowed=YES;
        [host tick:nil];assert(submitted==7 && directReads==8 && vectorReads==1);
        assert(![surface packedStorage:NSMakeSize(421,5)]);
        surface.pending=4;
        [host tick:nil];assert(submitted==7 && vectorReads==1);
        surface.pending=0;
        failure=EarlyEOF;[host tick:nil];assert(submitted==7 && vectorReads==3);
        failure=IOError;[host tick:nil];assert(submitted==7 && vectorReads==4);
        meta(replacement,6,421);
        failure=Stale;[host tick:nil];assert(submitted==7 && vectorReads==5);
        expected=pattern(6,421);put(bgra,expected);
        failure=Short;[host tick:nil];assert(submitted==8 && vectorReads==7);
        failure=Interrupt;[host tick:nil];assert(submitted==9 && vectorReads==9);
        borrowed=NO;
        failure=BadMap;[host tick:nil];assert(submitted==10 && vectorReads==10);
        failure=Unsupported;[host tick:nil];assert(submitted==11 && vectorReads==11);
        memset(region,0x7b,8192);
        failure=BadAfterPartial;[host tick:nil];assert(submitted==12 && vectorReads==13);
        assert(directReads==8);
        for(unsigned y=0;y<4;++y)
            for(unsigned i=421*4;i<1792;++i)assert(region[y*1792+i]==0x7b);
        for(unsigned i=4*1792;i<8192;++i)assert(region[i]==0x7b);
        puts("PASS padded vector reads, short row, interrupted, stale, pending, errors, fallback and untouched padding");
        assert(matchesInode(nil,1) && matchesInode(@"18446744073709551615",UINT64_MAX));
        assert(!matchesInode(@"18446744073709551614",UINT64_MAX));
        assert(!matchesInode(@1,1) && !matchesInode(NSNull.null,1) && !matchesInode(@"01",1));
        // Freeze the producer between its two renames. The JSON is still
        // identical and the replacement pixels have the same byte count.
        paired(7,421);
        expected=pattern(8,421);
        put(replacement,expected);assert(!rename(replacement,bgra));
        [host tick:nil];assert(submitted==12 && vectorReads==13);
        paired(8,421);borrowed=YES;
        [host tick:nil];assert(submitted==13 && vectorReads==14);
        // If the map fails after opening the right inode, the fallback must
        // recheck the new fd rather than consuming the next frame's pixels.
        paired(9,421);expected=pattern(10,421);put(replacement,expected);
        failure=ReplaceOnFallback;[host tick:nil];
        assert(submitted==13 && vectorReads==15 && failure==Normal);
        paired(10,421);borrowed=NO;
        failure=BadMap;[host tick:nil];assert(submitted==14 && vectorReads==16);
        // Same-sized replacement is also rejected on the packed fast path.
        put(bgra,pattern(11,128));paired(11,128);
        [surface stage:buffer size:size];
        expected=pattern(12,128);put(replacement,expected);assert(!rename(replacement,bgra));
        [host tick:nil];assert(submitted==14 && directReads==8);
        paired(12,128);borrowed=YES;
        [host tick:nil];assert(submitted==15 && directReads==9);
        puts("PASS exact inode pairing, equal-size replacement, fallback reopen and recovery");
        [surface stage:buffer size:NSMakeSize(421,4)];
        buffer.data.length=421*4*4;
        assert(![surface packedStorage:NSMakeSize(421,4)]);
        assert(!rename(bgra,replacement) && !symlink(replacement,bgra));[host tick:nil];
        assert(submitted==15 && !unlink(bgra) && !unlink(replacement) && !unlink(json) && !rmdir(folder));
        puts("PASS first-use, resized and undersized storage fallbacks, symlink refusal");
        puts("probe passed");
    }
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
// One instance per Linux application, one AppKit window per xdg_toplevel.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/hidsystem/IOLLEvent.h>
#import "../../guest/files/TuxBrand.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <stdarg.h>
#include <errno.h>
#include <string.h>
#include <math.h>
#include <dispatch/dispatch.h>
#include "../../guest/Speaker.h"
#include "../../guest/Playback.inc"
#include "AppPlayback.h"

static int blur;
static uint32_t portalID;
static NSString *root = @"/Library/app-surfaces";
static NSString *requestDir;
static NSString *name, *fixedTitle;
static NSNumber *left, *top;
static BOOL foreground=YES;
static BOOL sessionWindows=NO;
static BOOL appPlayback=NO;
static double nextAudioCheck;
static void checkAppAudio(void){
    if(!appPlayback || atomic_load(&txAppPlaying))return;
    double now=CACurrentMediaTime();
    if(now<nextAudioCheck)return;
    nextAudioCheck=now+2;
    txAppStartPlayback(root.fileSystemRepresentation);
}

// Bridge paths are macOS paths, not paths in the outer Linux mount namespace.
// An invalid explicit path must never connect this app to the default bridge.
static NSString *pathSetting(id value) {
    if(![value isKindOfClass:NSString.class])return nil;
    NSString *path=[value copy];
    if(![path hasPrefix:@"/"] || [path rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound)return nil;
    while(path.length>1 && [path hasSuffix:@"/"])path=[path substringToIndex:path.length-1];
    if(path.length<2 || [path containsString:@"//"] || [path.pathComponents containsObject:@".."] ||
       [path.pathComponents containsObject:@"."] || !path.fileSystemRepresentation ||
       strlen(path.fileSystemRepresentation)>PATH_MAX-48)return nil;
    return path;
}
// Read the original Info.plist fields only for previously installed wrappers.
static id bridgeField(NSBundle *bundle, NSString *field) {
    return [bundle objectForInfoDictionaryKey:[@"Tuxintosh" stringByAppendingString:field]]
        ?: [bundle objectForInfoDictionaryKey:[@"Apfelkern" stringByAppendingString:field]];
}
static BOOL configure(NSBundle *bundle) {
    sessionWindows=[[bundle objectForInfoDictionaryKey:@"TuxintoshSessionWindows"] boolValue];
    id surface=bridgeField(bundle, @"SurfaceDirectory");
    if(surface) {
        NSString *path=pathSetting(surface);
        if(!path)return NO;
        root=path;
    }
    id requests=bridgeField(bundle, @"RequestDirectory");
    if(requests) {
        NSString *path=pathSetting(requests);
        if(!path)return NO;
        requestDir=path;
    }
    portalID=[bridgeField(bundle, @"ClientIndex") unsignedIntValue];
    left=bridgeField(bundle, @"Left");
    top=bridgeField(bundle, @"Top");
    for(id value in @[left ?: @0,top ?: @0]) {
        if(![value isKindOfClass:NSNumber.class] || !strchr("sSiIlLqQ",[(NSNumber *)value objCType][0]) ||
           [value doubleValue]<INT_MIN || [value doubleValue]>INT_MAX)return NO;
    }
    NSNumber *front=bridgeField(bundle, @"Foreground");
    NSNumber *back=bridgeField(bundle, @"Background");
    if((front && ![front isKindOfClass:NSNumber.class]) || (back && ![back isKindOfClass:NSNumber.class]))return NO;
    foreground=(!front || front.boolValue) && !back.boolValue;
    fixedTitle=bridgeField(bundle, @"Title");
    if(fixedTitle && ![fixedTitle isKindOfClass:NSString.class])return NO;
    if(!fixedTitle.length)fixedTitle=nil;
    return YES;
}
static void surfaceLog(const char *fmt, ...) {
    char path[PATH_MAX], message[1024];
    va_list ap;
    va_start(ap,fmt);
    int n=vsnprintf(message,sizeof message,fmt,ap);
    va_end(ap);
    if(n<0)return;
    if(n>=(int)sizeof message)n=(int)sizeof message-1;
    fwrite(message,1,(size_t)n,stderr);
    if(portalID) {
        snprintf(path,sizeof path,"/Users/darwin/Library/Logs/Tuxintosh/LinuxApps/%u-surface.log",portalID);
        int fd=open(path,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0644);
        if(fd>=0) {
            ssize_t written=write(fd,message,(size_t)n);
            (void)written;
            close(fd);
        }
    }
}
static BOOL postRequest(const char *kind) {
    // The session owns this display across many independent service calls.
    if(sessionWindows)return YES;
    if(!requestDir.length || !portalID) {
        surfaceLog("request %s failed: missing request directory or app id\n",kind);
        return NO;
    }
    char tmp[PATH_MAX],dst[PATH_MAX],stop[PATH_MAX];
    int n=snprintf(tmp,sizeof tmp,"%s/.req-%d-%s",requestDir.fileSystemRepresentation,getpid(),kind);
    if(n<0 || n>=(int)sizeof tmp)return NO;
    int d=snprintf(dst,sizeof dst,"%s/%u.%s",requestDir.fileSystemRepresentation,portalID,kind);
    if(d<0 || d>=(int)sizeof dst)return NO;
    int s=snprintf(stop,sizeof stop,"%s/%u.stop",requestDir.fileSystemRepresentation,portalID);
    if(s<0 || s>=(int)sizeof stop)return NO;
    int fd=open(tmp,O_CREAT|O_TRUNC|O_NOFOLLOW|O_WRONLY,0600);
    if(fd<0) {
        surfaceLog("request %s failed: open %s: %s\n",kind,tmp,strerror(errno));
        return NO;
    }
    char body[64];
    int len=snprintf(body,sizeof body,"%d\n",getpid());
    ssize_t sent=len>0 ? write(fd,body,(size_t)len) : -1;
    int writeErr=sent==len ? 0 : errno;
    int closed=close(fd);
    if(sent!=len || closed!=0) {
        surfaceLog("request %s failed: write %s: %s\n",kind,tmp,strerror(writeErr ? writeErr : errno));
        unlink(tmp);
        return NO;
    }
    if(!strcmp(kind,"start"))unlink(stop);
    if(rename(tmp,dst)!=0) {
        surfaceLog("request %s failed: rename %s to %s: %s\n",kind,tmp,dst,strerror(errno));
        unlink(tmp);
        return NO;
    }
    return YES;
}
static id<MTLDevice> gpu;
static id<MTLCommandQueue> queue;

// The guest driver may rely on a waiter to pump completion. Keep one waiter
// for the shared Metal queue, in commit order, away from AppKit and input.
static double displayRefreshRate(void) {
    CGDisplayModeRef mode=CGDisplayCopyDisplayMode(CGMainDisplayID());
    double hz=mode ? CGDisplayModeGetRefreshRate(mode) : 0;
    if(mode)CGDisplayModeRelease(mode);
    if(!isfinite(hz) || hz<30 || hz>300)hz=72;
    return hz;
}
static void waitForFrame(id<MTLCommandBuffer> cmd,dispatch_block_t completed) {
    static dispatch_queue_t waits;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        waits=dispatch_queue_create("org.tuxintosh.portal.frame-waits",DISPATCH_QUEUE_SERIAL);
    });
    dispatch_async(waits,^{
        @autoreleasepool {
            [cmd waitUntilCompleted];
            dispatch_async(dispatch_get_main_queue(),completed);
        }
    });
}
#include "draw.inc"
#include "WindowState.h"
#include "CursorState.h"
static unsigned packet;
// Physical key positions. The compositor supplies its xkb keymap to the client.
static const unsigned short codes[128] = {
    30,31,32,33,35,34,44,45,46,47,86,48,16,17,18,19,
    21,20,2,3,4,5,7,6,13,10,8,12,9,11,27,24,
    22,26,23,25,28,38,36,40,37,39,43,51,53,49,50,52,
    15,57,41,14,0,1,126,125,42,58,56,29,54,100,97,0,
    0,83,0,55,0,78,0,69,0,0,0,98,96,0,74,0,
    0,117,82,79,80,81,75,76,77,71,0,72,73,0,0,0,
    63,64,65,61,66,67,0,87,0,99,0,70,0,68,0,88,
    0,119,110,102,104,111,62,107,60,109,59,105,106,108,103,0
};
static void input(unsigned key, const char *fmt, ...) {
    char tmp[PATH_MAX],dst[PATH_MAX],line[160];
    int n=snprintf(line,sizeof line,"%u ",key);
    va_list ap; va_start(ap,fmt);
    n+=vsnprintf(line+n,sizeof(line)-n,fmt,ap); va_end(ap);
    if(n<3 || n>=(int)sizeof(line)-1)return;
    line[n++]='\n';
    // A single small write preserves packet order and wakes the compositor
    // immediately. Keep the original file queue for kernels without FIFO I/O.
    static int pipefd=-1;
    static double checkAt;
    static unsigned queued;
    double now=CACurrentMediaTime();
    if(now>=checkAt){
        // The service display can be restarted while its Mac accessory
        // stays open. Never keep writing to an unlinked predecessor.
        checkAt=now+.25;
        if(pipefd>=0){
            struct stat current,path;
            snprintf(tmp,sizeof tmp,"%s/input/events",root.fileSystemRepresentation);
            if(fstat(pipefd,&current) || lstat(tmp,&path) || !S_ISFIFO(path.st_mode) ||
               current.st_dev!=path.st_dev || current.st_ino!=path.st_ino) {
                close(pipefd);pipefd=-1;
            }
        }
        if(pipefd<0){
            // Drain fallback packets before switching transports. The
            // compositor reads files in sequence after earlier FIFO data.
            struct stat st;
            snprintf(dst,sizeof dst,"%s/input/in-%010u",root.fileSystemRepresentation,queued);
            if(!queued || (lstat(dst,&st) && errno==ENOENT))pipefd=-1;
            else pipefd=-2;
        }
    }
    if(pipefd==-1){
        snprintf(tmp,sizeof tmp,"%s/input/events",root.fileSystemRepresentation);
        int fd=open(tmp,O_WRONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
        struct stat st;
        if(fd>=0 && fstat(fd,&st)==0 && S_ISFIFO(st.st_mode))pipefd=fd;
        else {if(fd>=0)close(fd);pipefd=-2;}
    }
    if(pipefd>=0){
        ssize_t sent;
        do{sent=write(pipefd,line,n);}while(sent<0 && errno==EINTR);
        if(sent==n){++packet;return;}
        close(pipefd);pipefd=-2;
    }
    snprintf(tmp,sizeof tmp,"%s/input/.event-%d",root.fileSystemRepresentation,getpid());
    snprintf(dst,sizeof dst,"%s/input/in-%010u",root.fileSystemRepresentation,++packet);
    int fd=open(tmp,O_CREAT|O_TRUNC|O_NOFOLLOW|O_WRONLY,0600);
    if(fd<0){ if(packet<8) perror("event open"); return; }
    ssize_t sent=write(fd,line,n);close(fd);
    if(sent!=n || rename(tmp,dst)){ if(packet<8)perror("event queue");unlink(tmp); }
    else queued=packet;
}
// The Wayland bridge uses 120 units per detent, or ten surface points.
static void forwardScroll(unsigned key, NSEvent *e, NSPoint p, NSSize extent, double carry[2], BOOL grabbed) {
    if(!isfinite(p.x) || !isfinite(p.y) || !(extent.width>=1 && extent.width<=16384) ||
       !(extent.height>=1 && extent.height<=16384))return;
    double x=e.scrollingDeltaX,y=e.scrollingDeltaY;
    if(!x && !y && !e.hasPreciseScrollingDeltas){x=e.deltaX;y=e.deltaY;}
    if(!isfinite(x) || !isfinite(y) || (!x && !y))return;
    BOOL single=grabbed || (e.modifierFlags & (NSEventModifierFlagControl|NSEventModifierFlagCommand|NSEventModifierFlagOption));
    int dx=txScrollUnits(x,e.hasPreciseScrollingDeltas,single,carry);
    int dy=txScrollUnits(y,e.hasPreciseScrollingDeltas,single,carry+1);
    if(!dx && !dy)return;
    // A flipped AppKit origin can round the first row to height. That
    // otherwise puts this event outside the compositor's hit rectangle.
    int px=(int)fmax(0.,fmin(p.x,extent.width-1));
    int py=(int)fmax(0.,fmin(p.y,extent.height-1));
    if(!e.hasPreciseScrollingDeltas && dx%120==0 && dy%120==0)
        input(key,"scroll %d %d %d %d",dx/120,dy/120,px,py);
    else
        input(key,"scroll120 %d %d %d %d",dx,dy,px,py);
}
#include "selection.inc"
static NSUInteger uploadPitch(NSUInteger width) {
    return (4*width+255)&~(NSUInteger)255;
}
// Scatter a packed file into a padded Metal allocation. Recompute the first
// row and offset after each read, including short reads in the middle of a row.
static ssize_t readRows(int fd,void *dst,NSUInteger w,NSUInteger h,NSUInteger done) {
    struct iovec rows[128];
    NSUInteger bytes=4*w,pitch=uploadPitch(w);
    NSUInteger y=done/bytes,x=done%bytes;
    int count=0;
    for(;y<h && count<128;++y,x=0)
        rows[count++]=(struct iovec){(char*)dst+y*pitch+x,bytes-x};
    return readv(fd,rows,count);
}
// A producer can replace the pixels before publishing their description.
// Older publishers have no token. Compare a supplied token losslessly.
static BOOL matchesInode(id token,ino_t inode) {
    return !token || ([token isKindOfClass:NSString.class] &&
        [token isEqualToString:[NSString stringWithFormat:@"%llu",(unsigned long long)inode]]);
}
// Set width only for a packed BGRA file of exactly limit bytes. An upload
// borrowed from Metal includes the row padding in the returned byte length.
static NSData *loadFile(NSString *path, NSUInteger limit, id<MTLBuffer> storage, NSUInteger width, id inode) {
    if(width && (width>4096 || limit%(4*width) || limit/(4*width)>4096))return nil;
    int fd=open(path.fileSystemRepresentation,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return nil;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<=0||(NSUInteger)st.st_size>limit){close(fd);return nil;}
    if(width && ((NSUInteger)st.st_size!=limit || !matchesInode(inode,st.st_ino))){close(fd);return nil;}
    NSUInteger height=width ? limit/(4*width) : 0;
    NSUInteger span=uploadPitch(width)*height;
    if(storage && (!width || storage.length<span)){close(fd);return nil;}
    void *dst=storage.contents;
    BOOL padded=dst && span>limit;
    NSMutableData *data=dst ? nil : [NSMutableData dataWithLength:st.st_size];
    if(!dst)dst=data.mutableBytes;
    if(!dst){close(fd);return nil;}
    for(ssize_t n=0;n<st.st_size;) {
        ssize_t k=padded ? readRows(fd,dst,width,height,n) : read(fd,(char*)dst+n,st.st_size-n);
        if(k<0&&errno==EINTR)continue;
        // A driver may support CPU writes but reject a read into mapped pages.
        if(k<0 && storage && (errno==EFAULT || (padded &&
            (errno==EINVAL || errno==ENOSYS || errno==ENOTSUP)))){
            close(fd);return loadFile(path,limit,nil,width,inode);
        }
        if(k<=0){close(fd);return nil;}
        n+=k;
    }
    close(fd);
    if(data)return data;
    // Borrow this buffer only for the current synchronous scan and submission.
    return [[NSData alloc] initWithBytesNoCopy:dst length:span deallocator:^(void *p,NSUInteger len){
        (void)p;(void)len;(void)storage;
    }];
}
static NSData *load(NSString *path, NSUInteger limit) {
    return loadFile(path,limit,nil,0,nil);
}
static NSSize logicalSize(NSDictionary *d){
    CGFloat scale=MAX(1,[d[@"scale"] integerValue]);
    CGFloat w=[d[@"logical_width"] doubleValue],h=[d[@"logical_height"] doubleValue];
    if(w<=0 || w>16384)w=[d[@"width"] doubleValue]/scale;
    if(h<=0 || h>16384)h=[d[@"height"] doubleValue]/scale;
    return NSMakeSize(w,h);
}
@interface PortalWindow : NSWindow
@property(nonatomic) BOOL popup;
@end
@implementation PortalWindow
- (BOOL)canBecomeKeyWindow {return !self.popup;}
- (BOOL)canBecomeMainWindow {return !self.popup;}
@end
@interface Surface : NSView <NSWindowDelegate> {
    BOOL mods[128];
    id<MTLBuffer> staging;
    id<MTLTexture> source;
    CAMetalLayer *metal;
    NSSize extent,lastLogical;
    NSRect crop;
    BOOL forceOpaque,passThrough;
    NSInteger stackRevision;
    NSUInteger frames;
    uint32_t failedToken;
    BOOL refreshSent;
    NSTrackingArea *tracking;
    NSEvent *downEvent;
    TXWindowState mode;
    BOOL adjusting,queuedAction,sentMini;
    NSInteger dragged,resized,resizeEdges;
    NSRect initialFrame;
    NSPoint initialPointer;
    double scrollCarry[2];
}
- (void)raiseWindow;
@property(nonatomic) unsigned key, session;
@property(nonatomic,strong) NSCursor *pointerShape;
@property(nonatomic) long long sequence, pending, newest;
@property(nonatomic) double pendingSince, drawableBackoff;
@property(nonatomic) BOOL popup,clientFrame,subsurface,awaitingParent,grabbed;
@property(nonatomic,strong) NSData *lastMetadata;
@property(nonatomic) BOOL metadataPresented;
- (void)apply:(NSDictionary *)d parent:(Surface *)owner;
- (id<MTLBuffer>)packedStorage:(NSSize)size;
@property(nonatomic,strong) NSWindow *shell;
- (void)open:(NSSize)size index:(int)index;
- (id<MTLCommandBuffer>)submit:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token;
@end
// The pointer image of the Linux client under the mouse, nil for the arrow.

static NSCursor *cursorShape(NSDictionary *d) {
    for(NSString *field in @[@"x",@"y",@"width",@"height"])
        if(![d[field] isKindOfClass:NSNumber.class])return nil;
    double x=[d[@"x"] doubleValue],y=[d[@"y"] doubleValue];
    double w=[d[@"width"] doubleValue],h=[d[@"height"] doubleValue];
    if(![d[@"png"] isKindOfClass:NSString.class] || !(w>=1 && w<=128 && h>=1 && h<=128))return nil;
    NSData *png=[[NSData alloc] initWithBase64EncodedString:d[@"png"] options:0];
    NSImage *image=png ? [[NSImage alloc] initWithData:png] : nil;
    if(!image)return nil;
    image.size=NSMakeSize(w,h);
    return [[NSCursor alloc] initWithImage:image hotSpot:NSMakePoint(fmin(w-1,fmax(0,x)),fmin(h-1,fmax(0,y)))];
}
@implementation Surface
// Physical left/right information is present for ordinary hardware events.
// Synthesized events sometimes provide only the aggregate AppKit flag.
static unsigned modifierBits(NSUInteger flags,unsigned edge,unsigned previous) {
    static const struct {unsigned left,right,maskLeft,maskRight;NSUInteger group;} pairs[]={
        {56,60,NX_DEVICELSHIFTKEYMASK,NX_DEVICERSHIFTKEYMASK,NSEventModifierFlagShift},
        {59,62,NX_DEVICELCTLKEYMASK,NX_DEVICERCTLKEYMASK,NSEventModifierFlagControl},
        {58,61,NX_DEVICELALTKEYMASK,NX_DEVICERALTKEYMASK,NSEventModifierFlagOption},
        {55,54,NX_DEVICELCMDKEYMASK,NX_DEVICERCMDKEYMASK,NSEventModifierFlagCommand},
    };
    unsigned result=0;
    for(unsigned i=0;i<sizeof pairs/sizeof pairs[0];++i){
        if(!(flags & pairs[i].group))continue;
        unsigned left=1u<<(pairs[i].left-54),right=1u<<(pairs[i].right-54);
        if(flags & (pairs[i].maskLeft|pairs[i].maskRight)){
            if(flags & pairs[i].maskLeft)result|=left;
            if(flags & pairs[i].maskRight)result|=right;
        }else if(edge==pairs[i].left || edge==pairs[i].right){
            unsigned bit=1u<<(edge-54);
            unsigned next=(previous & (left|right))^bit;
            result|=next ? next : bit;
        }else{
            unsigned existing=previous & (left|right);
            result|=existing ? existing : left;
        }
    }
    return result;
}
- (void)syncModifiers:(NSUInteger)flags edge:(unsigned)edge {
    if(_subsurface || _popup || !_shell.keyWindow || !NSApp.isActive)return;
    unsigned previous=0;
    for(unsigned k=54;k<=62;++k)if(k!=57 && mods[k])previous|=1u<<(k-54);
    unsigned next=modifierBits(flags,edge,previous);
    for(unsigned k=54;k<=62;++k)if(k!=57 && ((previous^next)&(1u<<(k-54)))){
        mods[k]=!!(next&(1u<<(k-54)));
        input(_key,"key %d %d",codes[k],mods[k]);
    }
}
- (void)editShortcut:(NSInteger)code {
    if(!NSApp.isActive || !_shell.keyWindow || _subsurface || _popup)return;
    // Temporarily release prior Super presses so the Linux client gets Ctrl
    // rather than Super+Ctrl. Keep physical modifier state intact afterwards.
    for(unsigned k=54;k<=55;++k)if(mods[k])input(_key,"key %d 0",codes[k]);
    if(code==47){
        if(!pasteText(_key))NSBeep();
    }else{
        if(!beginCopy(_key,NO)){
            NSBeep();
            for(unsigned k=54;k<=55;++k)if(mods[k])input(_key,"key %d 1",codes[k]);
            return;
        }
        BOOL ctrl=mods[59] || mods[62],shift=mods[56] || mods[60];
        if(!ctrl)input(_key,"key 29 1");
        if(terminal && !shift)input(_key,"key 42 1");
        input(_key,"key %ld 1",(long)code);input(_key,"key %ld 0",(long)code);
        if(terminal && !shift)input(_key,"key 42 0");
        if(!ctrl)input(_key,"key 29 0");
    }
    for(unsigned k=54;k<=55;++k)if(mods[k])input(_key,"key %d 1",codes[k]);
}
- (void)copy:(id)sender {(void)sender;[self editShortcut:46];}
- (void)cut:(id)sender {(void)sender;if(!terminal)[self editShortcut:45];}
- (void)paste:(id)sender {(void)sender;[self editShortcut:47];}
- (BOOL)acceptsFirstResponder {return !_subsurface && !_popup;}
- (NSView *)hitTest:(NSPoint)p {return passThrough ? nil : [super hitTest:p];}
- (BOOL)acceptsFirstMouse:(NSEvent *)event {(void)event; return YES;}
- (void)keyDown:(NSEvent *)e {
    [self syncModifiers:e.modifierFlags edge:0];
    if(e.keyCode>=128 || !codes[e.keyCode] || e.isARepeat)return;
    int code=codes[e.keyCode];
    NSEventModifierFlags editFlags=NSEventModifierFlagControl | (terminal?NSEventModifierFlagShift:0);
    NSEventModifierFlags mask=NSEventModifierFlagCommand|NSEventModifierFlagControl|
        NSEventModifierFlagOption|NSEventModifierFlagShift;
    // Keep Control-C as SIGINT in terminals and pass raw controls to games.
    if(!self.grabbed && !_popup && !_subsurface && _shell.keyWindow && NSApp.active &&
       (e.modifierFlags&mask)==editFlags && (code==46 || code==47 || (code==45 && !terminal))){
        [self editShortcut:code];return;
    }
    input(_key,"key %d 1",code);
}
- (void)keyUp:(NSEvent *)e {
    if(e.keyCode<128 && codes[e.keyCode])input(_key,"key %d 0",codes[e.keyCode]);
}
- (void)flagsChanged:(NSEvent *)e {
    unsigned k=e.keyCode;
    if(k==57){
        // Caps Lock is a latched flag. xkb toggles it once per press.
        input(_key,"key 58 1");input(_key,"key 58 0");
    }else [self syncModifiers:e.modifierFlags edge:k];
}
- (NSPoint)bufferPoint:(NSPoint)location {
    NSPoint p=[self convertPoint:location fromView:nil];
    NSRect bounds=self.bounds;
    NSPoint result=NSMakePoint((p.x-NSMinX(bounds))*extent.width/MAX(1,NSWidth(bounds)),
        (NSMaxY(bounds)-p.y)*extent.height/MAX(1,NSHeight(bounds)));
    // A pixel on the bottom row must not look like a release outside a grab.
    // Keep real out-of-bounds drags unclamped for the compositor.
    if(NSPointInRect(p,bounds)) {
        result.x=MIN(extent.width-1,MAX(0,result.x));
        result.y=MIN(extent.height-1,MAX(0,result.y));
    }
    return result;
}
- (NSPoint)point:(NSEvent *)e {
    return [self bufferPoint:e.locationInWindow];
}
- (void)button:(NSEvent *)e down:(int)d {
    if(d)[self syncModifiers:e.modifierFlags edge:0];
    NSPoint p=[self point:e]; input(_key,"button %d %d %d %d",272+(int)MIN(4,e.buttonNumber),d,(int)p.x,(int)p.y);
}
- (void)mouseDown:(NSEvent *)e {
    downEvent=e;initialFrame=self.window.frame;initialPointer=NSEvent.mouseLocation;
    [self button:e down:1];
}
- (void)mouseUp:(NSEvent *)e {downEvent=nil;resizeEdges=0;[self button:e down:0];}
- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if(tracking)[self removeTrackingArea:tracking];
    tracking=[[NSTrackingArea alloc] initWithRect:NSZeroRect options:NSTrackingInVisibleRect|
        NSTrackingMouseEnteredAndExited|NSTrackingActiveInActiveApp|NSTrackingMouseMoved|NSTrackingCursorUpdate owner:self userInfo:nil];
    [self addTrackingArea:tracking];
}
- (void)cursorUpdate:(NSEvent *)e {(void)e;[(self.pointerShape ?: NSCursor.arrowCursor) set];}
- (void)mouseEntered:(NSEvent *)e {[self mouseMoved:e];}
- (void)mouseExited:(NSEvent *)e {(void)e;input(_key,"leave");}
- (void)rightMouseDown:(NSEvent *)e {
    if(!self.grabbed && !_popup && !_subsurface && NSApp.active && _shell.keyWindow)
        beginCopy(_key,YES);
    [self button:e down:1];
}
- (void)rightMouseUp:(NSEvent *)e {[self button:e down:0];}
- (void)otherMouseDown:(NSEvent *)e {[self button:e down:1];}
- (void)otherMouseUp:(NSEvent *)e {[self button:e down:0];}
- (void)mouseMoved:(NSEvent *)e {NSPoint p=[self point:e];input(_key,"move %d %d",(int)p.x,(int)p.y);}
- (void)mouseDragged:(NSEvent *)e {
    if(!resizeEdges){[self mouseMoved:e];return;}
    NSRect f=initialFrame;
    NSPoint p=NSEvent.mouseLocation;CGFloat dx=p.x-initialPointer.x,dy=p.y-initialPointer.y;
    // Qt::TopEdge=1, Left=2, Right=4, Bottom=8. Keep the opposite edge fixed.
    if(resizeEdges&1)f.size.height+=dy;
    if(resizeEdges&2)f.size.width-=dx;
    if(resizeEdges&4)f.size.width+=dx;
    if(resizeEdges&8)f.size.height-=dy;
    f.size.width=MIN(_shell.maxSize.width,MAX(_shell.minSize.width,f.size.width));
    f.size.height=MIN(_shell.maxSize.height,MAX(_shell.minSize.height,f.size.height));
    if(resizeEdges&2)f.origin.x=NSMaxX(initialFrame)-f.size.width;
    if(resizeEdges&8)f.origin.y=NSMaxY(initialFrame)-f.size.height;
    [_shell setFrame:f display:YES];
}
- (void)rightMouseDragged:(NSEvent *)e {[self mouseMoved:e];}
- (void)otherMouseDragged:(NSEvent *)e {[self mouseMoved:e];}
- (void)scrollWheel:(NSEvent *)e {
    [self syncModifiers:e.modifierFlags edge:0];
    if(!(NSEvent.pressedMouseButtons&31))input(_key,"buttons-up");
    forwardScroll(_key,e,[self point:e],extent,scrollCarry,self.grabbed);
}
- (void)windowDidBecomeKey:(NSNotification *)n {
    (void)n;input(_key,"focus 1");
    activeCopySurface=_key;
    ensureClipOutReader();
    // A picker or Cmd-Tab can return keyboard focus to a stationary pointer.
    // The seat cleared the old pointer focus on resign. Restore the actual
    // hit view without moving the system cursor or activating another window.
    if(!_shell || _popup || _subsurface || !_shell.keyWindow)return;
    [self syncModifiers:NSEvent.modifierFlags edge:0];
    NSPoint p=_shell.mouseLocationOutsideOfEventStream;
    NSView *hit=[self hitTest:[self.superview convertPoint:p fromView:nil]];
    if([hit isKindOfClass:Surface.class]){
        Surface *surface=(Surface *)hit;
        NSPoint q=[surface bufferPoint:p];
        input(surface.key,"move %d %d",(int)q.x,(int)q.y);
    }
}
- (void)windowDidResignKey:(NSNotification *)n {
    resignCopy(_key);
    (void)n;memset(mods,0,sizeof mods);downEvent=nil;resizeEdges=0;input(_key,"focus 0");
}
- (void)publishMode:(const char *)kind value:(BOOL)value {
    if(mode.revision)input(_key,"%s %d %d",kind,!!value,mode.revision);
    else input(_key,"%s %d",kind,!!value);
}
- (void)resized {
    NSSize s=self.bounds.size;
    if(!_popup && !adjusting && s.width>0 && s.height>0)
        input(_key,"resize %d %d",(int)s.width,(int)s.height);
}
- (void)queueActions {
    // Wait for mapping and the current AppKit delegate call to finish.
    if(queuedAction || !_shell || _popup)return;
    queuedAction=YES;
    __weak Surface *weakSelf=self;
    dispatch_async(dispatch_get_main_queue(),^{[weakSelf applyActions];});
}
- (void)finishFull:(BOOL)full {
    if(!_shell)return;
    BOOL wasBusy=(mode.busy==TXEnter || mode.busy==TXLeave);
    if(wasBusy ? txEndFull(&mode,full) : txSyncFull(&mode,full))
        [self publishMode:"fullscreen" value:full];
    // A temporary exit solely to reach Dock must not reconfigure
    // a still-fullscreen Linux game to the restored window's size.
    if(full || !mode.full)[self resized];
    [self queueActions];
}
- (void)finishMini:(BOOL)mini {
    if(!_shell)return;
    if(mode.busy==TXMinimize || mode.busy==TXRaise)mode.busy=TXNothing;
    if(mini!=sentMini){
        sentMini=mini;
        input(_key,"minimized %d",!!mini);
    }
    [self queueActions];
}
- (void)begin:(TXAction)action native:(BOOL)local {
    txBeginWindowAction(&mode,action,local);
    // A refused transition may not deliver a completion notification (for
    // instance a window that ceased to be fullscreen-capable mid-animation).
    unsigned ticket=mode.ticket;
    __weak Surface *weakSelf=self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,6*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        Surface *view=weakSelf;
        if(!view.shell || view->mode.ticket!=ticket || view->mode.busy!=action)return;
        if(action==TXEnter || action==TXLeave)
            [view finishFull:(view.shell.styleMask&NSWindowStyleMaskFullScreen)!=0];
        else [view finishMini:view.shell.miniaturized];
    });
}
- (void)applyActions {
    queuedAction=NO;
    if(!_shell || _popup || _subsurface)return;
    BOOL full=(_shell.styleMask&NSWindowStyleMaskFullScreen)!=0;
    TXAction op=txNextWindowAction(&mode,full,_shell.miniaturized,_shell.zoomed);
    switch(op){
        case TXLeave:
        case TXEnter:
            [self begin:op native:NO];
            [_shell toggleFullScreen:nil];
            break;
        case TXMinimize:
            [self begin:op native:NO];
            [_shell miniaturize:nil];
            break;
        case TXRaise:
            [NSApp unhideWithoutActivation];
            if(_shell.miniaturized){
                [self begin:op native:NO];
                [_shell deminiaturize:nil];
            }
            [_shell makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
            [self queueActions];
            break;
        case TXZoom:
            adjusting=YES;
            [_shell zoom:nil];
            adjusting=NO;
            [self resized];
            if(mode.zoom!=_shell.zoomed){
                mode.zoom=_shell.zoomed;
                [self publishMode:"maximized" value:mode.zoom];
            }
            break;
        case TXNothing:break;
    }
}
- (void)raiseWindow {
    mode.visibility=TXRaise;
    [self queueActions];
}
- (void)windowWillEnterFullScreen:(NSNotification *)n {
    (void)n;if(!mode.busy)[self begin:TXEnter native:YES];
}
- (void)windowWillExitFullScreen:(NSNotification *)n {
    (void)n;if(!mode.busy)[self begin:TXLeave native:YES];
}
- (void)windowDidEnterFullScreen:(NSNotification *)n {(void)n;[self finishFull:YES];}
- (void)windowDidExitFullScreen:(NSNotification *)n {(void)n;[self finishFull:NO];}
- (void)windowDidFailToEnterFullScreen:(NSWindow *)w {(void)w;[self finishFull:NO];}
- (void)windowDidFailToExitFullScreen:(NSWindow *)w {(void)w;[self finishFull:YES];}
- (void)windowWillMiniaturize:(NSNotification *)n {
    (void)n;if(!mode.busy)[self begin:TXMinimize native:YES];
}
- (void)windowDidMiniaturize:(NSNotification *)n {(void)n;[self finishMini:YES];}
- (void)windowDidDeminiaturize:(NSNotification *)n {(void)n;[self finishMini:NO];}
- (void)sendZoomIfNeeded {
    if(_shell && !_popup && !mode.busy && !mode.zoomPending && !mode.full && mode.zoom!=_shell.zoomed){
        mode.zoom=_shell.zoomed;
        [self publishMode:"maximized" value:mode.zoom];
    }
}
- (BOOL)windowShouldZoom:(NSWindow *)window toFrame:(NSRect)frame {
    (void)window;(void)frame;
    if(!adjusting){
        __weak Surface *weakSelf=self;
        dispatch_async(dispatch_get_main_queue(),^{[weakSelf sendZoomIfNeeded];});
    }
    return YES;
}
- (void)windowDidEndLiveResize:(NSNotification *)n {(void)n;[self sendZoomIfNeeded];}
- (BOOL)windowShouldClose:(NSWindow *)win {(void)win;input(_key,"close");return NO;}
- (void)windowDidResize:(NSNotification *)n {
    (void)n;
    if(mode.busy!=TXEnter && mode.busy!=TXLeave)[self resized];
}
- (void)open:(NSSize)size index:(int)index {
    extent=size;lastLogical=size;
    metal=[CAMetalLayer layer];metal.device=gpu;metal.pixelFormat=MTLPixelFormatBGRA8Unorm;
    metal.framebufferOnly=NO;metal.opaque=NO;metal.contentsScale=1;metal.drawableSize=size;
    metal.displaySyncEnabled=NO;metal.maximumDrawableCount=3;
    self.layer=metal;self.wantsLayer=YES;
    if(_subsurface){self.autoresizingMask=NSViewMinYMargin;return;}
    NSRect f=NSMakeRect(0,0,size.width,size.height);
    NSWindowStyleMask style=(_popup || _clientFrame) ? NSWindowStyleMaskBorderless : NSWindowStyleMaskTitled;
    // Client-decorated top levels still need the AppKit capabilities.
    if(!_popup)style|=NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable|NSWindowStyleMaskResizable;
    PortalWindow *window=[[PortalWindow alloc] initWithContentRect:f styleMask:style backing:NSBackingStoreBuffered defer:NO];
    window.popup=_popup;
    _shell=window;
    if(_popup)window.collectionBehavior=NSWindowCollectionBehaviorFullScreenAuxiliary;
    else window.collectionBehavior=NSWindowCollectionBehaviorFullScreenPrimary;
    if([bridgeField(NSBundle.mainBundle, @"Dark") boolValue])
        _shell.appearance=[NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    _shell.opaque=(blur==0 && !_popup && !_clientFrame);
    _shell.backgroundColor=(blur>0?[NSColor colorWithCalibratedWhite:0.12 alpha:0.08]:NSColor.windowBackgroundColor);
    if(_popup || _clientFrame){
        _shell.backgroundColor=NSColor.clearColor;_shell.hasShadow=NO;
    }else _shell.titlebarSeparatorStyle=NSTitlebarSeparatorStyleNone;
    _shell.releasedWhenClosed=NO; _shell.title=fixedTitle ?: name; _shell.acceptsMouseMovedEvents=YES;
    _shell.contentMinSize=NSMakeSize(1,1);_shell.contentMaxSize=NSMakeSize(4096,4096);
    _shell.contentView=self; _shell.delegate=self;
    NSScreen *display=(left || top) ? NSScreen.screens.firstObject : _shell.screen;
    if(!display)display=NSScreen.mainScreen;
    NSRect screen=display.visibleFrame, desktop=display.frame, outer=_shell.frame;
    // Explicit coordinates apply to the outer frame. Preserve centering on
    // unspecified axes and the existing cascade for additional top levels.
    CGFloat x=left ? NSMinX(desktop)+left.integerValue : round(NSMidX(screen)-NSWidth(outer)*.5);
    CGFloat y=top ? NSMaxY(desktop)-top.integerValue-NSHeight(outer) : round(NSMidY(screen)-NSHeight(outer)*.5);
    [_shell setFrameOrigin:NSMakePoint(x+index*18,y-index*18)];
    [_shell makeFirstResponder:self];
    if(_popup)return;
    if(foreground && (sessionWindows || index==0 || NSApp.active)) {
        [_shell makeKeyAndOrderFront:nil];[NSApp activateIgnoringOtherApps:YES];
    } else {
        [_shell orderFront:nil];
    }
    fprintf(stderr,"outer id=%u left=%.0f top=%.0f width=%.0f height=%.0f foreground=%d\n",_key,
            NSMinX(_shell.frame)-NSMinX(desktop),NSMaxY(desktop)-NSMaxY(_shell.frame),
            NSWidth(_shell.frame),NSHeight(_shell.frame),foreground);
    if(blur>0 && !_clientFrame) {
        typedef int (*MainConnection)(void);
        typedef int (*SetBlur)(int,int,int);
        MainConnection conn=(MainConnection)dlsym(RTLD_DEFAULT,"CGSMainConnectionID");
        SetBlur setBlur=(SetBlur)dlsym(RTLD_DEFAULT,"CGSSetWindowBackgroundBlurRadius");
        int result=(conn && setBlur) ? setBlur(conn(),(int)_shell.windowNumber,blur) : -1;
        fprintf(stderr,"background radius=%d result=%d\n",blur,result);
    }
    fprintf(stderr,"mapped id=%u %.0fx%.0f\n",_key,size.width,size.height);
}
- (void)apply:(NSDictionary *)d parent:(Surface *)owner {
    forceOpaque=[d[@"opaque"] boolValue] || (!_popup && !_subsurface &&
        [bridgeField(NSBundle.mainBundle, @"OpaqueSurface") boolValue]);
    CGFloat scale=MAX(1,[d[@"scale"] integerValue]);
    crop=NSMakeRect([d[@"source_x"] doubleValue]*scale,[d[@"source_y"] doubleValue]*scale,
                    [d[@"source_width"] doubleValue]*scale,[d[@"source_height"] doubleValue]*scale);
    NSSize size=logicalSize(d);
    if(_subsurface){
        if(!owner || owner==self)return;
        passThrough=[d[@"pass_through"] boolValue];
        NSInteger revision=[d[@"stack_revision"] integerValue];
        if(self.superview!=owner || revision!=stackRevision){
            [self removeFromSuperview];
            Surface *sibling=nil;
            for(NSView *v in owner.subviews)
                if([v isKindOfClass:Surface.class] && ((Surface *)v).key==[d[@"sibling"] unsignedIntValue])sibling=(Surface *)v;
            [owner addSubview:self positioned:([d[@"above"] boolValue]?NSWindowAbove:NSWindowBelow) relativeTo:sibling];
            stackRevision=revision;
        }
        self.frame=NSMakeRect([d[@"x"] doubleValue],NSHeight(owner.bounds)-[d[@"y"] doubleValue]-size.height,size.width,size.height);
        return;
    }
    _awaitingParent=!owner && [d[@"parent"] unsignedIntValue]!=0;
    if(owner && owner!=self && _shell.parentWindow!=owner.shell){
        [_shell.parentWindow removeChildWindow:_shell];
        [owner.shell addChildWindow:_shell ordered:NSWindowAbove];
    }else if(!owner && _shell.parentWindow)[_shell.parentWindow removeChildWindow:_shell];
    if(_popup){
        if(!owner)return;
        // A Wayland tooltip with an empty input region is a separate
        // AppKit window. Returning nil from hitTest alone blocks the owner.
        _shell.ignoresMouseEvents=[d[@"pass_through"] boolValue];
        NSRect parent=[owner.shell contentRectForFrameRect:owner.shell.frame];
        NSRect frame=NSMakeRect(NSMinX(parent)+[d[@"x"] doubleValue],
            NSMaxY(parent)-[d[@"y"] doubleValue]-size.height,size.width,size.height);
        NSScreen *scr=owner.shell.screen ?: NSScreen.mainScreen;
        if(scr){
            NSRect bounds=scr.visibleFrame;
            frame.origin.x=MAX(NSMinX(bounds),MIN(frame.origin.x,NSMaxX(bounds)-size.width));
            frame.origin.y=MAX(NSMinY(bounds),MIN(frame.origin.y,NSMaxY(bounds)-size.height));
        }
        if(!NSEqualRects(frame,_shell.frame))[_shell setFrame:frame display:YES];
        if(!_shell.visible)[_shell orderFront:nil];
        return;
    }
    if(!NSEqualSizes(lastLogical,size) && !self.inLiveResize && !resizeEdges && !mode.busy && !mode.full && !mode.zoom &&
       ![d[@"fullscreen"] boolValue] && ![d[@"maximized"] boolValue] && !NSEqualSizes(size,self.bounds.size)){
        adjusting=YES;
        NSRect old=_shell.frame;
        [_shell setContentSize:size];
        [_shell setFrameTopLeftPoint:NSMakePoint(NSMinX(old),NSMaxY(old))];
        adjusting=NO;
    }
    lastLogical=size;
    NSString *title=fixedTitle ?: d[@"title"];
    if([title isKindOfClass:NSString.class] && title.length && ![_shell.title isEqual:title])_shell.title=title;
    NSSize min=NSMakeSize(MAX(1,[d[@"min_width"] intValue]),MAX(1,[d[@"min_height"] intValue]));
    NSSize max=NSMakeSize([d[@"max_width"] intValue],[d[@"max_height"] intValue]);
    if(max.width<min.width)max.width=4096;
    if(max.height<min.height)max.height=4096;
    if(!NSEqualSizes(min,_shell.contentMinSize))_shell.contentMinSize=min;
    if(!NSEqualSizes(max,_shell.contentMaxSize))_shell.contentMaxSize=max;
    BOOL wasFull=mode.full,wasZoom=mode.zoom;
    if(txReadMode(&mode,[d[@"mode_revision"] intValue],[d[@"fullscreen"] boolValue],
                  [d[@"maximized"] boolValue],[d[@"minimize"] intValue],[d[@"raise"] intValue])){
        if(_shell.miniaturized && !mode.visibility && ((!wasFull && mode.full) || (!wasZoom && mode.zoom)))
            mode.visibility=TXRaise;
        [self queueActions];
    }
    if([d[@"move"] integerValue]>dragged){
        dragged=[d[@"move"] integerValue];
        if(downEvent && (NSEvent.pressedMouseButtons&1)){
            [_shell performWindowDragWithEvent:downEvent];
            input(_key,"button 272 0 -1 -1");downEvent=nil;
        }
    }
    if([d[@"resize"] integerValue]>resized){
        resized=[d[@"resize"] integerValue];
        if(downEvent && (NSEvent.pressedMouseButtons&1))resizeEdges=[d[@"edges"] integerValue];
    }
}
// Direct GPU frame tokens are single-use. On a failed command, ask the
// compositor to publish a fresh token once. A later successful frame rearms
// recovery. SHM uploads can safely use their existing bytes again.
- (BOOL)finish:(id<MTLCommandBuffer>)cmd token:(uint32_t)token {
    if(frames<3)fprintf(stderr,"frame id=%u status=%ld\n",_key,(long)cmd.status);
    if(cmd.status==MTLCommandBufferStatusCompleted){
        failedToken=0;refreshSent=NO;frames++;return YES;
    }
    if(token){
        failedToken=token;
        if(!refreshSent){
            refreshSent=YES;
            input(_key,"refresh %u %u",token>>16,token&65535);
        }
    }
    return NO;
}
// Only a completed, same-size SHM upload has reusable CPU storage. First
// frames and resizes retain the ordinary packed-file path.
- (id<MTLBuffer>)packedStorage:(NSSize)size {
    if(_pending || !NSEqualSizes(size,extent))return nil;
    // For short rows the extra vector work costs more than the saved copy.
    if((NSUInteger)size.width%64 && size.width<384)return nil;
    return staging.length>=uploadPitch(size.width)*(NSUInteger)size.height ? staging : nil;
}
- (id<MTLCommandBuffer>)submit:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token {
    NSUInteger w=size.width,h=size.height,row=uploadPitch(w);
    if(token && (!portalID || w<16 || token==failedToken))return nil;
    BOOL staged=!token && staging && pixels.bytes==staging.contents;
    if(!token && pixels.length!=(staged?row*h:4UL*w*h))return nil;
    if(staged && staging.length<row*h)return nil;
    extent=size;
    if(!CGSizeEqualToSize(metal.drawableSize,size))metal.drawableSize=size;
    if(!token && !staged) {
        if(!staging || staging.length<row*h)staging=[gpu newBufferWithLength:row*h options:MTLResourceStorageModeShared];
        void *dst=staging.contents;
        const void *src=pixels.bytes;
        if(!dst || !src)return nil;
        if(row==4*w)memcpy(dst,src,row*h);
        else for(NSUInteger y=0;y<h;y++)memcpy((char*)dst+y*row,(const char*)src+y*4*w,4*w);
    }
    if(_drawableBackoff>0 && CACurrentMediaTime()<_drawableBackoff)return nil;
    id<CAMetalDrawable> drawable=[metal nextDrawable];
    id<MTLTexture> target=drawable.texture;
    if(!target||target.width!=w||target.height!=h){
        // Back off briefly when WindowServer withholds drawables (background/occluded
        // window) so nextDrawable cannot trap the AppKit main loop in 1-second stalls.
        _drawableBackoff=CACurrentMediaTime()+0.05;
        if(!frames)fprintf(stderr,"missing or mismatched drawable\n");
        return nil;
    }
    _drawableBackoff=0;
    // An exact BGRA upload or uncropped GPU frame can land in the drawable
    // directly via blit when alpha does not need forcing. Cropped and
    // alpha-corrected surfaces still use the full texture render pass.
    BOOL full=(crop.size.width<=0 || crop.size.height<=0 ||
              NSEqualRects(crop,NSMakeRect(0,0,w,h)));
    BOOL directBlit=(token!=0 && full && (!forceOpaque || metal.opaque));
    BOOL sample=pipeline && !directBlit && (token || forceOpaque || !full);
    if((sample||token) && (source.width!=w || source.height!=h)) {
        MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        // On unified-memory GPUs (AMD/Intel iGPUs), single-mip Managed
        // textures can alias CPU memory directly and bypass vkCmdCopyBufferToImage
        // interception in libportal_layer.so. Two mip levels force a device-local
        // image with explicit staging blit so DMA-BUF import always triggers.
        desc.mipmapLevelCount=(token && gpu.hasUnifiedMemory) ? 2 : 1;
        desc.storageMode=MTLStorageModeManaged;desc.usage=MTLTextureUsageShaderRead;
        source=[gpu newTextureWithDescriptor:desc];
    }
    if(sample && !source)return nil;
    id<MTLCommandBuffer> cmd=[queue commandBuffer];
    if(!cmd)return nil;
    if(token) {
        if(!source)return nil;
        uint32_t pid=portalID,x=(uint32_t)w,y=(uint32_t)h;
        // The private GPU service replaces this control message with a copy
        // from a shared GPU allocation. No Linux frame pixels pass through AppKit.
        uint32_t msg[16]={0x50464b41,0x324c5452,0x524b524d,2,pid,token,x,y,~pid,~token,~x,~y,
                   0xbfb32ca1,0x90d91277,_session,_key};
        [source replaceRegion:MTLRegionMake2D(0,0,16,1) mipmapLevel:0 withBytes:msg bytesPerRow:sizeof msg];
        if(frames<3)fprintf(stderr,"gpu texture app=%u seq=%u\n",pid,token);
        if(!sample) {
            id<MTLBlitCommandEncoder> blit=[cmd blitCommandEncoder];
            [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                       sourceSize:MTLSizeMake(w,h,1) toTexture:target destinationSlice:0
                 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
            [blit endEncoding];
        }
    } else {
    id<MTLBlitCommandEncoder> enc=[cmd blitCommandEncoder];
    [enc copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row*h sourceSize:MTLSizeMake(w,h,1) toTexture:(sample ? source : target) destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [enc endEncoding];
    }
    if(sample)drawSurface(cmd,source,target,forceOpaque,crop);
    if(frames<2)[drawable addPresentedHandler:^(id<MTLDrawable> d) {
        fprintf(stderr,"drawable presented=%.4f\n",d.presentedTime);
    }];
    [cmd presentDrawable:drawable];[cmd commit];
    return cmd;
}
@end
@interface Host : NSObject <NSApplicationDelegate> {
    NSMutableDictionary<NSNumber *, Surface *> *windows;
    NSTimer *timer;
    dispatch_source_t changes;
    BOOL scanning, notified, retry;
    struct timespec lastChange;
    double nextWatch, nextScan;
    NSWindow *splash;
    BOOL mapped, failed, linuxExited;
    NSData *lastRaise;
    TXCursorState cursor;
    __weak Surface *cursorView, *shapeView;
    NSData *lastCursor;
    double launchTime, emptySince;
}
- (void)fail:(NSString *)message;
@end
@implementation Host
- (void)setPointerHidden:(BOOL)hide {
    int change=txCursorVisibility(&cursor,hide);
    if(change<0)[NSCursor hide];
    if(change>0)[NSCursor unhide];
}
- (void)releasePointer {
    cursorView.grabbed=NO;
    cursorView=nil;
    cursor.positioned=false;
    [self setPointerHidden:NO];
}
- (void)lostKeyWindow:(NSNotification *)note {
    if(note.object==cursorView.window)[self releasePointer];
}
- (BOOL)ownsPointer:(Surface *)view {
    NSWindow *w=view.window;
    return NSApp.active && w.keyWindow && w.visible && !w.miniaturized &&
        !view.hiddenOrHasHiddenAncestor && windows[@(view.key)]==view;
}
- (void)showShape:(NSCursor *)shape forView:(Surface *)view {
    if(!shapeView && !shape)return;
    Surface *old=shapeView;
    old.pointerShape=nil;
    shapeView=shape ? view : nil;
    shapeView.pointerShape=shape;
    // A late cursor update must not change another window or its title bar.
    NSWindow *w=[NSApp windowWithWindowNumber:[NSWindow windowNumberAtPoint:NSEvent.mouseLocation
                                              belowWindowWithWindowNumber:0]];
    if(!NSApp.active || !w)return;
    NSView *content=w.contentView;
    NSPoint p=[content.superview convertPoint:w.mouseLocationOutsideOfEventStream fromView:nil];
    NSView *hit=[content hitTest:p];
    if(hit && (hit==shapeView || hit==old))
        [(((Surface *)hit).pointerShape ?: NSCursor.arrowCursor) set];
}
- (void)readPointer:(BOOL)available {
    NSData *data=available ? load([root stringByAppendingPathComponent:@"cursor.json"],131072) : nil;
    if(!data){
        [self showShape:nil forView:nil];
        if(lastCursor){lastCursor=nil;[self releasePointer];}
        return;
    }
    if([data isEqualToData:lastCursor])return;
    NSDictionary *d=[NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if(![d isKindOfClass:NSDictionary.class] || ![d[@"id"] isKindOfClass:NSNumber.class] ||
       ![d[@"session"] isKindOfClass:NSNumber.class] || ![d[@"revision"] isKindOfClass:NSNumber.class]){
        [self showShape:nil forView:nil];[self releasePointer];lastCursor=nil;return;
    }
    Surface *view=windows[d[@"id"]];
    if(!view || ![d[@"session"] isEqual:@(view.session)]){
        [self showShape:nil forView:nil];[self releasePointer];lastCursor=nil;return;
    }
    lastCursor=data;
    if(!txCursorAccept(&cursor,view.session,[d[@"revision"] unsignedIntValue],CACurrentMediaTime()))return;
    if([d[@"mode"] isEqual:@"image"]){
        [self releasePointer];[self showShape:cursorShape(d) forView:view];return;
    }
    [self showShape:nil forView:nil];
    if(![self ownsPointer:view]){[self releasePointer];return;}
    if(cursorView!=view){
        cursorView.grabbed=NO;
        cursor.positioned=false;
        cursorView=view;
        view.grabbed=YES;
    }
    id kind=d[@"mode"];
    if([kind isEqual:@"camera"] || [kind isEqual:@"hidden"]){
        [self setPointerHidden:YES];return;
    }
    [self setPointerHidden:NO];
    if(![kind isEqual:@"confined"]){[self releasePointer];return;}
    for(NSString *field in @[@"x",@"y",@"width",@"height"])
        if(![d[field] isKindOfClass:NSNumber.class]){[self releasePointer];return;}
    NSRect bounds=view.bounds;
    double x,y;
    if(!txCursorPoint([d[@"x"] doubleValue],[d[@"y"] doubleValue],
                      [d[@"width"] doubleValue],[d[@"height"] doubleValue],
                      NSWidth(bounds),NSHeight(bounds),&x,&y))return;
    NSPoint p=NSMakePoint(NSMinX(bounds)+x,NSMinY(bounds)+y);
    if(!NSPointInRect(p,view.visibleRect))return;
    p=[view.window convertPointToScreen:[view convertPoint:p toView:nil]];
    NSArray<NSScreen *> *screens=NSScreen.screens;
    for(NSScreen *screen in screens)if(NSPointInRect(p,screen.frame)){
        // Quartz has one origin at the top of the primary display, even on
        // secondary displays. Warping here produces no extra pointer event.
        double topY=NSMaxY(screens.firstObject.frame)-p.y;
        if(txCursorMoved(&cursor,p.x,topY) &&
           CGWarpMouseCursorPosition(CGPointMake(p.x,topY))!=kCGErrorSuccess)
            cursor.positioned=false;
        return;
    }
}
- (void)fail:(NSString *)message {
    if(failed)return;
    [self releasePointer];
    failed=YES;[timer invalidate];timer=nil;
    [self stopWatching];
    surfaceLog("fatal: %s\n",message.UTF8String ?: "unknown error");
    if(splash){splash.delegate=nil;[splash close];splash=nil;}
    NSAlert *alert=[NSAlert new];
    alert.alertStyle=NSAlertStyleCritical;
    if(TuxintoshIcon())alert.icon=TuxintoshIcon();
    alert.messageText=[NSString stringWithFormat:@"Cannot open %@", name.length ? name : @"application"];
    alert.informativeText=message.length ? message : @"The Linux application could not start.";
    [alert addButtonWithTitle:@"OK"];
    [alert runModal];
    [NSApp terminate:nil];
}
- (void)stopWatching {
    notified=NO;
    if(changes){dispatch_source_cancel(changes);changes=nil;}
}
- (void)watch {
    // The producer atomically renames completed metadata into this directory.
    // Vnode notifications coalesce bursts. A timer still covers older kernels,
    // clipboard polling, incomplete sibling surfaces and lost notifications.
    if(changes || CACurrentMediaTime()<nextWatch)return;
    nextWatch=CACurrentMediaTime()+0.5;
    int fd=open(root.fileSystemRepresentation,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return;
    unsigned long gone=DISPATCH_VNODE_DELETE|DISPATCH_VNODE_RENAME|DISPATCH_VNODE_REVOKE;
    changes=dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE,fd,DISPATCH_VNODE_WRITE|gone,dispatch_get_main_queue());
    if(!changes){close(fd);return;}
    __weak Host *weakHost=self;
    dispatch_source_set_cancel_handler(changes,^{close(fd);});
    dispatch_source_set_event_handler(changes,^{
        Host *owner=weakHost;
        if(!owner || !owner->changes)return;
        if(dispatch_source_get_data(owner->changes)&gone)[owner stopWatching];
        else owner->notified=YES;
        [owner tick:nil];
    });
    dispatch_resume(changes);
}
- (void)tick:(NSTimer *)sender {
    if(failed || scanning)return;
    scanning=YES;
    @autoreleasepool {
        [self watch];
        [self scan:sender];
        if((cursor.hidden || cursor.positioned) &&
           (CACurrentMediaTime()>=cursor.deadline || ![self ownsPointer:cursorView]))
            [self releasePointer];
    }
    scanning=NO;
}
- (Surface *)reopenTarget {
    Surface *candidate=nil;
    for(NSNumber *key in [windows.allKeys sortedArrayUsingSelector:@selector(compare:)]){
        Surface *v=windows[key];
        if(!v.shell || v.popup || v.subsurface)continue;
        if(v.shell.keyWindow)return v;
        if(!candidate || (candidate.shell.parentWindow && !v.shell.parentWindow))candidate=v;
    }
    return candidate;
}
- (void)scan:(NSTimer *)sender {
    unsigned focusedKey=0;
    if(NSApp.active){
        for(Surface *v in windows.allValues)
            if(!v.popup && !v.subsurface && v.shell.keyWindow){focusedKey=v.key;break;}
    }
    pollCopy(focusedKey);
    // Avoid a directory walk per refresh for an idle window. The timer
    // still polls the clipboard, retries partial frames and checks for
    // missed directory changes. Never assume notifications are available.
    if(notified && windows.count){
        struct stat st;
        if(!stat(root.fileSystemRepresentation,&st)){
            double now=CACurrentMediaTime();
            if(sender && !retry && now<nextScan &&
               st.st_mtimespec.tv_sec==lastChange.tv_sec &&
               st.st_mtimespec.tv_nsec==lastChange.tv_nsec)return;
            lastChange=st.st_mtimespec;
            nextScan=now+0.1;
        }
    }
    retry=NO;
    NSData *error=load([root stringByAppendingPathComponent:@"error"],8192);
    if(error && !windows.count && !sessionWindows) {
        NSString *message=[[NSString alloc] initWithData:error encoding:NSUTF8StringEncoding];
        if(!message)message=@"The Linux application could not start.";
        [self fail:message];
        return;
    }
    NSArray *files=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:nil];
    if(!files){
        // A missing portal is a real teardown. Transient directory read
        // errors must not discard the user's windows or trigger an exit.
        struct stat info;
        if(lstat(root.fileSystemRepresentation,&info) && errno==ENOENT)files=@[];
        else {retry=YES;return;}
    }
    if(!sessionWindows && [files containsObject:@"exited"] && ![files containsObject:@"tray-active"]){
        // Only the launch request that actually ended may quit this app.
        NSData *tag=load([root stringByAppendingPathComponent:@"exited"],64);
        NSData *mine=[[NSString stringWithFormat:@"%d\n",getpid()] dataUsingEncoding:NSUTF8StringEncoding];
        if([mine isEqualToData:tag]){
            linuxExited=YES;
            [timer invalidate];timer=nil;[self stopWatching];
            [NSApp terminate:nil];
            return;
        }
    }
    if(files) {
        if(appPlayback && [files containsObject:@"audio"])checkAppAudio();
        NSMutableSet *gone=[NSMutableSet setWithArray:windows.allKeys];
        for(NSString *file in files) @autoreleasepool {
            if(![file hasPrefix:@"win-"]||![file hasSuffix:@".json"])continue;
            unsigned key=(unsigned)[[file substringFromIndex:4] intValue];
            if(!key || ![file isEqualToString:[NSString stringWithFormat:@"win-%u.json",key]])continue;
            NSNumber *identifier=@(key); [gone removeObject:identifier];
            NSString *path=[root stringByAppendingPathComponent:file];
            NSData *json=load(path,16384);
            if(!json){retry=YES;continue;}
            Surface *view=windows[identifier];
            if(view.metadataPresented && !view.subsurface && !view.popup &&
               !view.shell.parentWindow && [json isEqualToData:view.lastMetadata] && !view.awaitingParent)continue;
            NSDictionary *d=[NSJSONSerialization JSONObjectWithData:json options:0 error:nil];
            if(![d isKindOfClass:NSDictionary.class]||![d[@"id"] isEqual:identifier])continue;
            int w=[d[@"width"] intValue],h=[d[@"height"] intValue];
            long long seq=[d[@"seq"] longLongValue];
            unsigned session=[d[@"session"] unsignedIntValue];
            if(!session || w<1||h<1||w>4096||h>4096||seq<1||seq>UINT32_MAX)continue;
            if(view && view.session==session && seq<view.sequence)continue;
            if(view && view.session!=session){
                if(view.subsurface)[view removeFromSuperview];
                view.shell.delegate=nil;[view.shell.parentWindow removeChildWindow:view.shell];[view.shell close];view.shell=nil;
                [windows removeObjectForKey:identifier];view=nil;
            }
            Surface *parent=windows[d[@"parent"]];
            if(parent.session!=session)parent=nil;
            if(([d[@"popup"] boolValue] || [d[@"subsurface"] boolValue]) && !parent){retry=YES;continue;}
            if(view && (![json isEqualToData:view.lastMetadata] || (view.subsurface && view.superview!=parent)
              || (!view.subsurface && view.shell.parentWindow!=parent.shell))){
                [view apply:d parent:parent];view.lastMetadata=json;view.metadataPresented=(seq==view.sequence);
            }
            if(seq<=view.sequence)continue;
            // Process window state even under GPU pressure, but leave newer
            // pixels with the producer until our staging resources are free.
            view.newest=seq;
            if(view.pending){
                // Watchdog: if a background/occluded Metal command buffer stalls >3s,
                // release the wedge and ask the compositor for a fresh token.
                if(view.pendingSince>0 && CACurrentMediaTime()-view.pendingSince>3.0){
                    uint32_t stuck=(uint32_t)view.pending;
                    view.pending=0;view.pendingSince=0;
                    if([d[@"transport"] isEqual:@"dma"])
                        input(view.key,"refresh %u %u",stuck>>16,stuck&65535);
                }else continue;
            }
            NSSize size=NSMakeSize(w,h);
            BOOL dma=[d[@"transport"] isEqual:@"dma"];
            NSData *pixels=dma ? nil : loadFile([path.stringByDeletingPathExtension stringByAppendingPathExtension:@"bgra"],
                                                 4UL*w*h,[view packedStorage:size],w,d[@"shm_inode"]);
            if((!dma && !pixels) || ![json isEqualToData:load(path,16384)]){retry=YES;continue;}
            if(!view) {
                if(windows.count>=64)continue;
                if(splash){splash.delegate=nil;[splash close];splash=nil;}
                view=[[Surface alloc] initWithFrame:NSMakeRect(0,0,w,h)];
                windows[identifier]=view; view.key=key;view.session=session;
                view.popup=[d[@"popup"] boolValue];view.clientFrame=[d[@"client_frame"] boolValue];
                view.subsurface=[d[@"subsurface"] boolValue];
                if(timer && windows.count==1)
                    timer.fireDate=[NSDate dateWithTimeIntervalSinceNow:1./displayRefreshRate()];
                [view open:logicalSize(d) index:(int)windows.count-1];
                [view apply:d parent:parent];view.lastMetadata=json;
                mapped=YES;emptySince=0;
            }
            uint32_t token=dma?(uint32_t)seq:0;
            id<MTLCommandBuffer> cmd=[view submit:pixels size:size dmaSequence:token];
            if(!cmd){retry=YES;continue;}
            view.pending=view.newest=seq;
            view.pendingSince=CACurrentMediaTime();
            waitForFrame(cmd,^{
                // A relaunch can reuse an ID before an old command finishes.
                if(self->windows[identifier]!=view || self->failed || self->linuxExited)return;
                if(view.pending!=seq)return;
                view.pending=0;view.pendingSince=0;
                BOOL ok=[view finish:cmd token:token];
                if(ok)view.sequence=seq;
                view.metadataPresented=ok && view.newest==seq;
                if(!view.metadataPresented)self->retry=YES;
                // Consume only the latest replacement. A failed frame with
                // no successor uses the normal timer/refresh recovery path.
                if(view.newest>seq)[self tick:nil];
            });
        }
        for(NSNumber *k in gone) {
            // Confirm the metadata file is actually absent (ENOENT) before
            // tearing down the window. Concurrent atomic renameat() on Linux
            // filesystems can transiently omit a live entry from readdir().
            NSString *metaPath=[root stringByAppendingPathComponent:[NSString stringWithFormat:@"win-%@.json",k]];
            struct stat st;
            if(lstat(metaPath.fileSystemRepresentation,&st)==0 || errno!=ENOENT){
                retry=YES;
                continue;
            }
            Surface *view=windows[k];
            if(view.subsurface)[view removeFromSuperview];
            view.shell.delegate=nil;[view.shell.parentWindow removeChildWindow:view.shell];[view.shell close];view.shell=nil;
            [windows removeObjectForKey:k];
        }
        [self readPointer:[files containsObject:@"cursor.json"]];
        // A read-only bridge can request foreground without stealing focus every
        // frame. The producer atomically replaces "raise" with a fresh short token.
        if(windows.count && [files containsObject:@"raise"]) {
            NSData *token=load([root stringByAppendingPathComponent:@"raise"],128);
            if(token && ![token isEqualToData:lastRaise]) {
                Surface *target=[self reopenTarget];
                if(target){
                    lastRaise=[token copy];
                    [target raiseWindow];
                }
            }
        }
    }
    double now=[NSDate timeIntervalSinceReferenceDate];
    if(windows.count){emptySince=0;return;}
    if(sessionWindows || [files containsObject:@"tray-active"]) {
        // Closing the last window of a tray app hides it. Leave its client
        // alive for the next status item click, Dock reopen or explicit Quit.
        if (!sessionWindows) {
            if(splash){splash.delegate=nil;[splash close];splash=nil;}
            mapped=YES;
            emptySince=0;
        }
        // Directory notifications deliver new windows immediately even if
        // the fallback timer is asleep. Do not spin at 72 Hz between dialogs.
        if(timer)timer.fireDate=[NSDate dateWithTimeIntervalSinceNow:0.20];
        return;
    }
    if(mapped) {
        if(!emptySince)emptySince=now;
        if(now-emptySince>=1.2) {
            [timer invalidate];timer=nil;[self stopWatching];
            [NSApp terminate:nil];
        }
        return;
    }
    if(now-launchTime>=60) {
        [self fail:@"The Linux application did not open a window within 60 seconds. Check its log in /Users/darwin/Library/Logs/Tuxintosh/LinuxApps."];
    }
}
- (void)showSplash {
    splash=[[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,380,104)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    splash.title=name;splash.releasedWhenClosed=NO;
    NSTextField *label=[NSTextField labelWithString:[NSString stringWithFormat:@"Starting %@...",name]];
    label.frame=NSMakeRect(16,36,348,28);
    label.alignment=NSTextAlignmentCenter;
    label.font=[NSFont systemFontOfSize:15 weight:NSFontWeightMedium];
    [splash.contentView addSubview:label];
    [splash center];
    [splash makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;(void)flag;
    Surface *target=[self reopenTarget];
    if(target) {
        [target raiseWindow];
        return NO;
    } else if(splash && !failed) {
        [splash makeKeyAndOrderFront:nil];
    } else if(!sessionWindows && !failed && mapped) {
        postRequest("start");
    }
    return YES;
}
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    windows=[NSMutableDictionary new];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(lostKeyWindow:)
        name:NSWindowDidResignKeyNotification object:nil];
    NSBundle *bundle=NSBundle.mainBundle;
    blur=MIN(100,MAX(0,[bridgeField(bundle, @"BackgroundBlur") intValue]));
    name=[bundle objectForInfoDictionaryKey:@"CFBundleName"] ?: @"Linux Application";
    launchTime=[NSDate timeIntervalSinceReferenceDate];
    // Send the start request before AppKit, icon or Metal setup. The request is
    // what starts the Linux app; a later failure must not hide that work.
    if(!postRequest("start"))
        surfaceLog("could not write start request to %s\n",requestDir.UTF8String ?: "(null)");
    else {
        surfaceLog("started app=%s id=%u\n",name.UTF8String,portalID);
        appPlayback=!sessionWindows && portalID && portalID!=2147483646 && geteuid()==501;
        checkAppAudio();
    }
    // Let AppKit and IconServices display the bundle as Finder does, with
    // the system mask, sizing and any custom Finder icon. Assigning the raw
    // Linux artwork to applicationIconImage overrides that representation.
    NSImage *icon=NSApp.applicationIconImage;
    if(!icon){
        icon=[NSWorkspace.sharedWorkspace iconForFile:bundle.bundlePath];
        if(icon)NSApp.applicationIconImage=icon;
    }
    NSMenu *main=[NSMenu new],*app=[[NSMenu alloc] initWithTitle:name];
    NSMenuItem *item=[main addItemWithTitle:name action:NULL keyEquivalent:@""];
    item.submenu=app;
    [app addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    [app addItem:NSMenuItem.separatorItem];
    if(sessionWindows)
        [app addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"q"];
    else
        [app addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
    NSString *appID=bridgeField(bundle, @"AppID");
    terminal=[name.lowercaseString isEqual:@"kitty"] || [appID.lowercaseString isEqual:@"kitty"] ||
        [appID hasPrefix:@"file-"] || [bridgeField(bundle, @"Terminal") boolValue];
    NSMenu *edit=[[NSMenu alloc] initWithTitle:@"Edit"];
    [main addItemWithTitle:@"Edit" action:NULL keyEquivalent:@""].submenu=edit;
    NSEventModifierFlags flags=NSEventModifierFlagCommand|(terminal?NSEventModifierFlagShift:0);
    if(!terminal)[edit addItemWithTitle:@"Cut" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"Copy" action:@selector(copy:) keyEquivalent:@"c"].keyEquivalentModifierMask=flags;
    [edit addItemWithTitle:@"Paste" action:@selector(paste:) keyEquivalent:@"v"].keyEquivalentModifierMask=flags;
    NSMenu *win=[[NSMenu alloc] initWithTitle:@"Window"];
    [main addItemWithTitle:@"Window" action:NULL keyEquivalent:@""].submenu=win;
    [win addItemWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"];
    [win addItemWithTitle:@"Zoom" action:@selector(performZoom:) keyEquivalent:@""];
    [win addItemWithTitle:@"Toggle Full Screen" action:@selector(toggleFullScreen:) keyEquivalent:@"f"]
        .keyEquivalentModifierMask=NSEventModifierFlagControl|NSEventModifierFlagCommand;
    [win addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu=main;NSApp.windowsMenu=win;
    gpu=MTLCreateSystemDefaultDevice();queue=[gpu newCommandQueue];
    surfaceLog("app=%s icon=%d device=%s kind=%s portal=%u\n",name.UTF8String,icon!=nil,gpu.name.UTF8String ?: "(none)",NSStringFromClass([gpu class]).UTF8String ?: "(none)",portalID);
    if(!queue){[self fail:@"Metal is unavailable."];return;}
    if(!sessionWindows)[self showSplash];
    makePipeline();
    [self tick:nil];
    if(failed)return;
    timer=[NSTimer timerWithTimeInterval:1./displayRefreshRate() target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}
- (void)applicationDidBecomeActive:(NSNotification *)note {
    // Key-window and application notifications may be delivered in either
    // order. Reconcile a stationary cursor when the key window never changed.
    for(Surface *v in windows.allValues)
        if(v.shell.isKeyWindow && !v.popup)[v windowDidBecomeKey:note];
}
- (void)applicationDidResignActive:(NSNotification *)note {
    [self releasePointer];
    resignCopy(0);
    for(NSNumber *k in [[windows.allKeys sortedArrayUsingSelector:@selector(compare:)] reverseObjectEnumerator]){
        Surface *v=windows[k];
        if(v.popup)input(k.unsignedIntValue,"close");
        else if(!v.subsurface)[v windowDidResignKey:note];
    }
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    txAppStopPlayback();
    if(!atomic_load(&txAppPlaying))return NSTerminateNow;
    // Let the worker release the FIFO and IOProc. A stalled HAL must never
    // block AppKit or prevent the app from exiting.
    double deadline=CACurrentMediaTime()+0.75;
    NSTimer *check=[NSTimer timerWithTimeInterval:0.02 repeats:YES block:^(NSTimer *t) {
        if(atomic_load(&txAppPlaying) && CACurrentMediaTime()<deadline)return;
        [t invalidate];
        [app replyToApplicationShouldTerminate:YES];
    }];
    [[NSRunLoop mainRunLoop] addTimer:check forMode:NSRunLoopCommonModes];
    [[NSRunLoop mainRunLoop] addTimer:check forMode:NSModalPanelRunLoopMode];
    return NSTerminateLater;
}
- (void)applicationWillTerminate:(NSNotification *)note {
    txAppStopPlayback();
    [self releasePointer];
    (void)note;endCopy();stopClipOutReader();[timer invalidate];[self stopWatching];
    if(!linuxExited){
        for(Surface *v in windows.allValues)if(!v.subsurface)input(v.key,"close");
        postRequest("stop");
    }
    fprintf(stderr,"quit surfaces=%lu events=%u\n",(unsigned long)windows.count,packet);
}
@end
int main(void) {
    @autoreleasepool {
        setbuf(stderr,NULL);
        if(!configure(NSBundle.mainBundle)) {
            fprintf(stderr,"invalid SurfaceHost bundle settings\n");
            return 64;
        }
        signal(SIGPIPE,SIG_IGN);
        // Prevent macOS App Nap from throttling or suspending backgrounded
        // portal apps (which otherwise starves Wayland DMA-BUF buffer releases).
        id activity=[NSProcessInfo.processInfo beginActivityWithOptions:
            NSActivityUserInitiatedAllowingIdleSystemSleep|NSActivityLatencyCritical
            reason:@"Linux Wayland application portal"];
        (void)activity;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:sessionWindows ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyRegular];
        Host *host=[Host new];NSApp.delegate=host;[NSApp run];NSApp.delegate=nil;
    }
    return 0;
}

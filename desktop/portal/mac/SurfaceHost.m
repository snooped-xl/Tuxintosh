// SPDX-License-Identifier: GPL-3.0-or-later
// One instance per Linux application, one AppKit window per xdg_toplevel.
#import <AppKit/AppKit.h>
#import "../../guest/files/TuxBrand.h"
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <unistd.h>
#include <signal.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <errno.h>
#include <string.h>

static int blur;
static uint32_t portalID;
static NSString *root = @"/Library/app-surfaces";
static NSString *requestDir;
static NSString *name, *fixedTitle;
static NSNumber *left, *top;
static BOOL foreground=YES;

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
static BOOL configure(NSBundle *bundle) {
    id surface=[bundle objectForInfoDictionaryKey:@"ApfelkernSurfaceDirectory"];
    if(surface) {
        NSString *path=pathSetting(surface);
        if(!path)return NO;
        root=path;
    }
    id requests=[bundle objectForInfoDictionaryKey:@"ApfelkernRequestDirectory"];
    if(requests) {
        NSString *path=pathSetting(requests);
        if(!path)return NO;
        requestDir=path;
    }
    portalID=[[bundle objectForInfoDictionaryKey:@"ApfelkernClientIndex"] unsignedIntValue];
    left=[bundle objectForInfoDictionaryKey:@"ApfelkernLeft"];
    top=[bundle objectForInfoDictionaryKey:@"ApfelkernTop"];
    for(id value in @[left ?: @0,top ?: @0]) {
        if(![value isKindOfClass:NSNumber.class] || !strchr("sSiIlLqQ",[(NSNumber *)value objCType][0]) ||
           [value doubleValue]<INT_MIN || [value doubleValue]>INT_MAX)return NO;
    }
    NSNumber *front=[bundle objectForInfoDictionaryKey:@"ApfelkernForeground"];
    NSNumber *back=[bundle objectForInfoDictionaryKey:@"ApfelkernBackground"];
    if((front && ![front isKindOfClass:NSNumber.class]) || (back && ![back isKindOfClass:NSNumber.class]))return NO;
    foreground=(!front || front.boolValue) && !back.boolValue;
    fixedTitle=[bundle objectForInfoDictionaryKey:@"ApfelkernTitle"];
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
        snprintf(path,sizeof path,"/Users/darwin/Library/Logs/Apfelkern/LinuxApps/%u-surface.log",portalID);
        int fd=open(path,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0644);
        if(fd>=0) {
            ssize_t written=write(fd,message,(size_t)n);
            (void)written;
            close(fd);
        }
    }
}
static BOOL postRequest(const char *kind) {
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
#include "draw.inc"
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
}
#include "selection.inc"
static NSData *load(NSString *path, NSUInteger limit) {
    int fd=open(path.fileSystemRepresentation,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)return nil;
    struct stat st;
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<=0||(NSUInteger)st.st_size>limit){close(fd);return nil;}
    NSMutableData *data=[NSMutableData dataWithLength:st.st_size];
    for (ssize_t n=0;n<st.st_size;) {
        ssize_t k=read(fd,(char*)data.mutableBytes+n,st.st_size-n);
        if(k<0&&errno==EINTR)continue;
        if(k<=0){close(fd);return nil;}
        n+=k;
    }
    close(fd);return data;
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
    NSTrackingArea *tracking;
    NSEvent *downEvent;
    BOOL desiredFull,desiredZoom,adjusting;
    NSInteger minimized,dragged,resized,resizeEdges,raised;
    NSRect initialFrame;
    NSPoint initialPointer;
}
@property(nonatomic) unsigned key, session;
@property(nonatomic) long long sequence;
@property(nonatomic) BOOL popup,clientFrame,subsurface;
@property(nonatomic,strong) NSData *lastMetadata;
- (void)apply:(NSDictionary *)d parent:(Surface *)owner;
@property(nonatomic,strong) NSWindow *shell;
- (void)open:(NSSize)size index:(int)index;
- (BOOL)present:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token;
@end
@implementation Surface
- (void)editShortcut:(NSInteger)code {
    if(!NSApp.isActive || !_shell.keyWindow || _subsurface || _popup)return;
    // Temporarily release prior Super presses so the Linux client gets Ctrl
    // rather than Super+Ctrl. Keep physical modifier state intact afterwards.
    for(unsigned k=54;k<=55;++k)if(mods[k])input(_key,"key %d 0",codes[k]);
    if(code==47){
        if(!pasteText(_key))NSBeep();
    }else{
        if(!beginCopy(_key)){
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
    if(e.keyCode<128 && codes[e.keyCode] && !e.isARepeat)input(_key,"key %d 1",codes[e.keyCode]);
}
- (void)keyUp:(NSEvent *)e {
    if(e.keyCode<128 && codes[e.keyCode])input(_key,"key %d 0",codes[e.keyCode]);
}
- (void)flagsChanged:(NSEvent *)e {
    unsigned k=e.keyCode;
    if(k<128 && codes[k]){mods[k]=!mods[k];input(_key,"key %d %d",codes[k],mods[k]);}
}
- (NSPoint)point:(NSEvent *)e {
    NSPoint p=[self convertPoint:e.locationInWindow fromView:nil];
    return NSMakePoint(p.x*extent.width/MAX(1,self.bounds.size.width),
        (self.bounds.size.height-p.y)*extent.height/MAX(1,self.bounds.size.height));
}
- (void)button:(NSEvent *)e down:(int)d {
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
        NSTrackingMouseEnteredAndExited|NSTrackingActiveInActiveApp|NSTrackingMouseMoved owner:self userInfo:nil];
    [self addTrackingArea:tracking];
}
- (void)mouseExited:(NSEvent *)e {(void)e;input(_key,"leave");}
- (void)rightMouseDown:(NSEvent *)e {[self button:e down:1];}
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
    NSPoint p=[self point:e];
    double x=e.scrollingDeltaX,y=e.scrollingDeltaY;
    input(_key,"scroll %d %d %d %d",(x>0)-(x<0),(y>0)-(y<0),(int)p.x,(int)p.y);
}
- (void)windowDidBecomeKey:(NSNotification *)n {(void)n;input(_key,"focus 1");}
- (void)windowDidResignKey:(NSNotification *)n {
    (void)n;memset(mods,0,sizeof mods);downEvent=nil;resizeEdges=0;input(_key,"focus 0");
}
- (void)windowDidEnterFullScreen:(NSNotification *)n {(void)n;desiredFull=YES;input(_key,"fullscreen 1");}
- (void)windowDidExitFullScreen:(NSNotification *)n {(void)n;desiredFull=NO;input(_key,"fullscreen 0");}
- (void)windowDidFailToEnterFullScreen:(NSWindow *)w {(void)w;desiredFull=NO;input(_key,"fullscreen 0");}
- (void)windowDidEndLiveResize:(NSNotification *)n {
    (void)n;
    if(!_popup && !desiredFull && desiredZoom!=_shell.zoomed){
        desiredZoom=_shell.zoomed;input(_key,"maximized %d",desiredZoom);
    }
}
- (BOOL)windowShouldClose:(NSWindow *)win {(void)win;input(_key,"close");return NO;}
- (void)windowDidResize:(NSNotification *)n {
    (void)n;NSSize s=self.bounds.size;
    if(!_popup && !adjusting && s.width>0 && s.height>0)input(_key,"resize %d %d",(int)s.width,(int)s.height);
}
- (void)open:(NSSize)size index:(int)index {
    extent=size;lastLogical=size;
    metal=[CAMetalLayer layer];metal.device=gpu;metal.pixelFormat=MTLPixelFormatBGRA8Unorm;
    metal.framebufferOnly=NO;metal.opaque=NO;metal.contentsScale=1;metal.drawableSize=size;
    self.layer=metal;self.wantsLayer=YES;
    if(_subsurface){self.autoresizingMask=NSViewMinYMargin;return;}
    NSRect f=NSMakeRect(0,0,size.width,size.height);
    NSWindowStyleMask style=(_popup || _clientFrame) ? NSWindowStyleMaskBorderless :
         NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable|NSWindowStyleMaskResizable;
    PortalWindow *window=[[PortalWindow alloc] initWithContentRect:f styleMask:style backing:NSBackingStoreBuffered defer:NO];
    window.popup=_popup;
    _shell=window;
    if(_popup)window.collectionBehavior=NSWindowCollectionBehaviorFullScreenAuxiliary;
    else window.collectionBehavior=NSWindowCollectionBehaviorFullScreenPrimary;
    if([[NSBundle.mainBundle objectForInfoDictionaryKey:@"ApfelkernDark"] boolValue])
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
    if(foreground && (index==0 || NSApp.active)) {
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
        [[NSBundle.mainBundle objectForInfoDictionaryKey:@"ApfelkernOpaqueSurface"] boolValue]);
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
    if(owner && owner!=self && _shell.parentWindow!=owner.shell){
        [_shell.parentWindow removeChildWindow:_shell];
        [owner.shell addChildWindow:_shell ordered:NSWindowAbove];
    }else if(!owner && _shell.parentWindow)[_shell.parentWindow removeChildWindow:_shell];
    if(_popup){
        if(!owner)return;
        NSRect parent=[owner.shell contentRectForFrameRect:owner.shell.frame];
        NSRect frame=NSMakeRect(NSMinX(parent)+[d[@"x"] doubleValue],
            NSMaxY(parent)-[d[@"y"] doubleValue]-size.height,size.width,size.height);
        NSRect bounds=owner.shell.screen.visibleFrame;
        frame.origin.x=MAX(NSMinX(bounds),MIN(frame.origin.x,NSMaxX(bounds)-size.width));
        frame.origin.y=MAX(NSMinY(bounds),MIN(frame.origin.y,NSMaxY(bounds)-size.height));
        if(!NSEqualRects(frame,_shell.frame))[_shell setFrame:frame display:YES];
        if(!_shell.visible)[_shell orderFront:nil];
        return;
    }
    if(!NSEqualSizes(lastLogical,size) && !self.inLiveResize && !resizeEdges && !desiredFull && !desiredZoom &&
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
    if([d[@"raise"] integerValue]>raised){
        raised=[d[@"raise"] integerValue];
        if(NSApp.active){
            if(_shell.miniaturized)[_shell deminiaturize:nil];
            [_shell makeKeyAndOrderFront:nil];
        }
    }
    if([d[@"minimize"] integerValue]>minimized){
        minimized=[d[@"minimize"] integerValue];[_shell miniaturize:nil];
    }
    if([d[@"fullscreen"] boolValue]!=desiredFull){
        desiredFull=!desiredFull;
        if(((_shell.styleMask&NSWindowStyleMaskFullScreen)!=0)!=desiredFull)[_shell toggleFullScreen:nil];
    }
    if(!desiredFull && [d[@"maximized"] boolValue]!=desiredZoom){
        desiredZoom=!desiredZoom;
        if(_shell.zoomed!=desiredZoom)[_shell zoom:nil];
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
- (BOOL)present:(NSData *)pixels size:(NSSize)size dmaSequence:(uint32_t)token {
    NSUInteger w=size.width,h=size.height,row=(4*w+255)&~(NSUInteger)255;
    if(token && (!portalID || w<16))return NO;
    if(!token && pixels.length!=4UL*w*h)return NO;
    extent=size;
    if(!CGSizeEqualToSize(metal.drawableSize,size))metal.drawableSize=size;
    if(!token) {
    if(!staging || staging.length<row*h)staging=[gpu newBufferWithLength:row*h options:MTLResourceStorageModeShared];
    if(!staging.contents)return NO;
    for(NSUInteger y=0;y<h;y++)memcpy((char*)staging.contents+y*row,(const char*)pixels.bytes+y*4*w,4*w);
    }
    id<CAMetalDrawable> drawable=[metal nextDrawable];
    id<MTLTexture> target=drawable.texture;
    if(!target||target.width!=w||target.height!=h){if(!frames)fprintf(stderr,"missing or mismatched drawable\n");return NO;}
    if((pipeline||token) && (source.width!=w || source.height!=h)) {
        MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        desc.storageMode=MTLStorageModeManaged;desc.usage=MTLTextureUsageShaderRead;
        source=[gpu newTextureWithDescriptor:desc];
    }
    id<MTLCommandBuffer> cmd=[queue commandBuffer];
    if(token) {
        if(!source)return NO;
        uint32_t pid=portalID,x=(uint32_t)w,y=(uint32_t)h;
        // The private GPU service replaces this control message with a copy
        // from a shared GPU allocation. No Linux frame pixels pass through AppKit.
        uint32_t msg[16]={0x50464b41,0x324c5452,0x524b524d,2,pid,token,x,y,~pid,~token,~x,~y,
                   0xbfb32ca1,0x90d91277,_session,_key};
        [source replaceRegion:MTLRegionMake2D(0,0,16,1) mipmapLevel:0 withBytes:msg bytesPerRow:sizeof msg];
        if(frames<3)fprintf(stderr,"gpu texture app=%u seq=%u\n",pid,token);
        if(!pipeline) {
            id<MTLBlitCommandEncoder> fallback=[cmd blitCommandEncoder];
            [fallback copyFromTexture:source toTexture:target];
            [fallback endEncoding];
        }
    } else {
    id<MTLBlitCommandEncoder> enc=[cmd blitCommandEncoder];
    [enc copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:row*h sourceSize:MTLSizeMake(w,h,1) toTexture:(source && pipeline ? source : target) destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [enc endEncoding];
    }
    if(pipeline && source)drawSurface(cmd,source,target,forceOpaque,crop);
    if(frames<2)[drawable addPresentedHandler:^(id<MTLDrawable> d) {
        fprintf(stderr,"drawable presented=%.4f\n",d.presentedTime);
    }];
    [cmd presentDrawable:drawable];[cmd commit];[cmd waitUntilCompleted];
    if(frames<3)fprintf(stderr,"frame id=%u status=%ld presented=%.3f\n",_key,(long)cmd.status,drawable.presentedTime);
    if(cmd.status!=MTLCommandBufferStatusCompleted)return NO;
    frames++;return YES;
}
@end
@interface Host : NSObject <NSApplicationDelegate> {
    NSMutableDictionary<NSNumber *, Surface *> *windows;
    NSTimer *timer;
    NSWindow *splash;
    BOOL mapped, failed;
    NSData *lastRaise;
    double launchTime, emptySince;
}
- (void)fail:(NSString *)message;
@end
@implementation Host
- (void)fail:(NSString *)message {
    if(failed)return;
    failed=YES;[timer invalidate];timer=nil;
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
- (void)tick:(NSTimer *)sender {
    (void)sender;
    if(failed)return;
    if(clipRead>=0){
        Surface *owner=windows[@(clipTarget)];
        pollCopy(NSApp.active && owner.shell.keyWindow?owner.key:0);
    }
    NSData *error=load([root stringByAppendingPathComponent:@"error"],8192);
    if(error && !windows.count) {
        NSString *message=[[NSString alloc] initWithData:error encoding:NSUTF8StringEncoding];
        if(!message)message=@"The Linux application could not start.";
        [self fail:message];
        return;
    }
    NSArray *files=[[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:nil];
    if(files) {
        NSMutableSet *gone=[NSMutableSet setWithArray:windows.allKeys];
        for(NSString *file in files) @autoreleasepool {
            if(![file hasPrefix:@"win-"]||![file hasSuffix:@".json"])continue;
            unsigned key=(unsigned)[[file substringFromIndex:4] intValue];
            if(!key || ![file isEqualToString:[NSString stringWithFormat:@"win-%u.json",key]])continue;
            NSNumber *identifier=@(key); [gone removeObject:identifier];
            NSString *path=[root stringByAppendingPathComponent:file];
            NSData *json=load(path,16384);
            if(!json)continue;
            NSDictionary *d=[NSJSONSerialization JSONObjectWithData:json options:0 error:nil];
            if(![d isKindOfClass:NSDictionary.class]||![d[@"id"] isEqual:identifier])continue;
            int w=[d[@"width"] intValue],h=[d[@"height"] intValue];
            long long seq=[d[@"seq"] longLongValue];
            Surface *view=windows[identifier];
            unsigned session=[d[@"session"] unsignedIntValue];
            if(!session || w<1||h<1||w>4096||h>4096||seq<1||seq>UINT32_MAX)continue;
            if(view && view.session!=session){
                if(view.subsurface)[view removeFromSuperview];
                view.shell.delegate=nil;[view.shell.parentWindow removeChildWindow:view.shell];[view.shell close];view.shell=nil;
                [windows removeObjectForKey:identifier];view=nil;
            }
            Surface *parent=windows[d[@"parent"]];
            if(([d[@"popup"] boolValue] || [d[@"subsurface"] boolValue]) && !parent)continue;
            if(view && (![json isEqualToData:view.lastMetadata] || (view.subsurface && view.superview!=parent)
              || (view.popup && view.shell.parentWindow!=parent.shell))){
                [view apply:d parent:parent];view.lastMetadata=json;
            }
            if(seq<=view.sequence)continue;
            NSSize size=NSMakeSize(w,h);
            BOOL dma=[d[@"transport"] isEqual:@"dma"];
            NSData *pixels=dma ? nil : load([path.stringByDeletingPathExtension stringByAppendingPathExtension:@"bgra"],4*w*h);
            if((!dma && pixels.length!=4UL*w*h) || ![json isEqualToData:load(path,16384)])continue;
            if(!view) {
                if(windows.count>=64)continue;
                if(splash){splash.delegate=nil;[splash close];splash=nil;}
                view=[[Surface alloc] initWithFrame:NSMakeRect(0,0,w,h)];
                windows[identifier]=view; view.key=key;view.session=session;
                view.popup=[d[@"popup"] boolValue];view.clientFrame=[d[@"client_frame"] boolValue];
                view.subsurface=[d[@"subsurface"] boolValue];
                [view open:logicalSize(d) index:(int)windows.count-1];
                [view apply:d parent:parent];view.lastMetadata=json;
                mapped=YES;emptySince=0;
            }
            if([view present:pixels size:size dmaSequence:(dma?(uint32_t)seq:0)])view.sequence=seq;
        }
        for(NSNumber *k in gone) {
            Surface *view=windows[k];
            if(view.subsurface)[view removeFromSuperview];
            view.shell.delegate=nil;[view.shell.parentWindow removeChildWindow:view.shell];[view.shell close];view.shell=nil;
            [windows removeObjectForKey:k];
        }
        // A read-only bridge can request foreground without stealing focus every
        // frame. The producer atomically replaces "raise" with a fresh short token.
        if(windows.count && [files containsObject:@"raise"]) {
            NSData *token=load([root stringByAppendingPathComponent:@"raise"],128);
            if(token && ![token isEqualToData:lastRaise]) {
                NSNumber *first=[windows.allKeys sortedArrayUsingSelector:@selector(compare:)].firstObject;
                NSWindow *win=windows[first].shell;
                lastRaise=[token copy];
                [NSApp unhideWithoutActivation];
                if(win.miniaturized)[win deminiaturize:nil];
                [win makeKeyAndOrderFront:nil];[NSApp activateIgnoringOtherApps:YES];
                fprintf(stderr,"raised id=%u\n",first.unsignedIntValue);
            }
        }
    }
    double now=[NSDate timeIntervalSinceReferenceDate];
    if(windows.count){emptySince=0;return;}
    if(mapped) {
        if(!emptySince)emptySince=now;
        if(now-emptySince>=1.2) {
            [timer invalidate];timer=nil;
            postRequest("stop");
            [NSApp terminate:nil];
        }
        return;
    }
    if(now-launchTime>=60) {
        [self fail:@"The Linux application did not open a window within 60 seconds. Check its log in /Users/darwin/Library/Logs/Apfelkern/LinuxApps."];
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
- (BOOL)applicationShouldHandleReopen:(NSWindow *)sender hasVisibleWindows:(BOOL)flag {
    (void)sender;(void)flag;
    if(windows.count) {
        NSNumber *first=[windows.allKeys sortedArrayUsingSelector:@selector(compare:)].firstObject;
        NSWindow *win=windows[first].shell;
        [NSApp unhideWithoutActivation];
        if(win.miniaturized)[win deminiaturize:nil];
        [win makeKeyAndOrderFront:nil];
    } else if(splash && !failed) {
        [splash makeKeyAndOrderFront:nil];
    }
    return YES;
}
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    windows=[NSMutableDictionary new];
    NSBundle *bundle=NSBundle.mainBundle;
    blur=MIN(100,MAX(0,[[bundle objectForInfoDictionaryKey:@"ApfelkernBackgroundBlur"] intValue]));
    name=[bundle objectForInfoDictionaryKey:@"CFBundleName"] ?: @"Linux Application";
    launchTime=[NSDate timeIntervalSinceReferenceDate];
    // Send the start request before AppKit, icon or Metal setup. The request is
    // what starts the Linux app; a later failure must not hide that work.
    if(!postRequest("start"))
        surfaceLog("could not write start request to %s\n",requestDir.UTF8String ?: "(null)");
    else
        surfaceLog("started app=%s id=%u\n",name.UTF8String,portalID);
    NSImage *icon=[[NSImage alloc] initWithContentsOfFile:[bundle pathForResource:@"AppIcon" ofType:@"icns"]];
    if(icon) NSApp.applicationIconImage=icon;
    NSMenu *main=[NSMenu new],*app=[[NSMenu alloc] initWithTitle:name];
    NSMenuItem *item=[main addItemWithTitle:name action:NULL keyEquivalent:@""];
    item.submenu=app;
    [app addItemWithTitle:[@"Hide " stringByAppendingString:name] action:@selector(hide:) keyEquivalent:@"h"];
    [app addItem:NSMenuItem.separatorItem];
    [app addItemWithTitle:[@"Quit " stringByAppendingString:name] action:@selector(terminate:) keyEquivalent:@"q"];
    NSString *appID=[bundle objectForInfoDictionaryKey:@"ApfelkernAppID"];
    terminal=[name.lowercaseString isEqual:@"kitty"] || [appID.lowercaseString isEqual:@"kitty"] ||
        [appID hasPrefix:@"file-"] || [[bundle objectForInfoDictionaryKey:@"ApfelkernTerminal"] boolValue];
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
    [win addItemWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"];
    NSApp.mainMenu=main;NSApp.windowsMenu=win;
    gpu=MTLCreateSystemDefaultDevice();queue=[gpu newCommandQueue];
    surfaceLog("app=%s icon=%d device=%s kind=%s portal=%u\n",name.UTF8String,icon!=nil,gpu.name.UTF8String ?: "(none)",NSStringFromClass([gpu class]).UTF8String ?: "(none)",portalID);
    if(!queue){[self fail:@"Metal is unavailable."];return;}
    [self showSplash];
    makePipeline();
    [self tick:nil];
    if(failed)return;
    timer=[NSTimer timerWithTimeInterval:1./72 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}
- (void)applicationDidResignActive:(NSNotification *)note {
    (void)note;endCopy();
    for(NSNumber *k in [[windows.allKeys sortedArrayUsingSelector:@selector(compare:)] reverseObjectEnumerator])
        if(windows[k].popup)input(k.unsignedIntValue,"close");
}
- (void)applicationWillTerminate:(NSNotification *)note {
    (void)note;endCopy();[timer invalidate];
    postRequest("stop");
    for(NSNumber *k in windows)input(k.unsignedIntValue,"close");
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
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        Host *host=[Host new];NSApp.delegate=host;[NSApp run];NSApp.delegate=nil;
    }
    return 0;
}

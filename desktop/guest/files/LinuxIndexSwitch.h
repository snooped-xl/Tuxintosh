// SPDX-License-Identifier: GPL-3.0-or-later
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>

// Keep this bit separate from the Core Spotlight cursors. Disabling must
// also reach the host walker when the guest indexer is temporarily down.
static int switchDirectory(void) {
    int flags=O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW;
    int fd=open(NSHomeDirectory().fileSystemRepresentation,flags);
    for(NSString *name in @[@"Library",@"Caches",@"Apfelkern",@"LinuxSearch"]) {
        if(fd<0)return -1;
        int next=openat(fd,name.UTF8String,flags);close(fd);fd=next;
    }
    struct stat st;
    if(fd>=0 && (fstat(fd,&st)||st.st_uid!=getuid()||(st.st_mode&0077))){close(fd);return -1;}
    return fd;
}
static BOOL indexingEnabled(void){
    int dir=switchDirectory();if(dir<0)return NO;
    int fd=openat(dir,"enabled",O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    BOOL missing=fd<0 && errno==ENOENT;close(dir);if(fd<0)return missing;
    struct stat st;char state[3];
    ssize_t n=(!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_uid==getuid()&&st.st_nlink==1)?read(fd,state,3):-1;
    close(fd);return (n==1||(n==2&&state[1]=='\n'))&&state[0]=='1';
}
static BOOL setIndexing(BOOL enabled){
    int dir=switchDirectory();if(dir<0)return NO;
    NSString *tmp=[@".switch-" stringByAppendingString:NSUUID.UUID.UUIDString];
    int fd=openat(dir,tmp.fileSystemRepresentation,O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    BOOL ok=NO;
    if(fd>=0){
        ssize_t n=write(fd,enabled?"1":"0",1);
        ok=close(fd)==0 && n==1 && !renameat(dir,tmp.fileSystemRepresentation,dir,"enabled");
        if(!ok)unlinkat(dir,tmp.fileSystemRepresentation,0);
    }
    close(dir);return ok;
}

#import "SelectedText.h"
// Spotlight retains the search field, keyboard and result list.
@interface LinuxIndexSwitch : NSObject
@property(strong) NSPanel *panel;
@property(strong) NSSwitch *control;
@property(strong) NSMenuItem *entry;
@property(strong) NSRunningApplication *apple;
@property(strong) NSTimer *timer;
@end
@implementation LinuxIndexSwitch
- (void)refresh {
    NSControlStateValue state=indexingEnabled()?NSControlStateValueOn:NSControlStateValueOff;
    self.entry.state=state;self.control.state=state;
}
- (void)flip:(id)sender {
    BOOL next=sender==self.control?self.control.state==NSControlStateValueOn:!indexingEnabled();
    if(!setIndexing(next))NSBeep();
    [self refresh];
}
- (void)makePanel {
    NSRect box=NSMakeRect(0,0,170,34);
    NSPanel *p=[[NSPanel alloc]initWithContentRect:box styleMask:NSWindowStyleMaskBorderless|NSWindowStyleMaskNonactivatingPanel backing:NSBackingStoreBuffered defer:NO];
    p.opaque=NO;p.backgroundColor=NSColor.clearColor;p.hasShadow=YES;p.hidesOnDeactivate=NO;
    p.collectionBehavior=NSWindowCollectionBehaviorFullScreenAuxiliary|NSWindowCollectionBehaviorCanJoinAllSpaces;
    p.animationBehavior=NSWindowAnimationBehaviorNone;p.releasedWhenClosed=NO;
    p.becomesKeyOnlyIfNeeded=YES;p.excludedFromWindowsMenu=YES;
    LinuxSelection *bg=[[LinuxSelection alloc]initWithFrame:box];
    [bg registerForDraggedTypes:@[NSPasteboardTypeString]];
    bg.toolTip=@"Drop selected text to find Linux files in Finder, or click for more options.";
    bg.material=NSVisualEffectMaterialPopover;bg.blendingMode=NSVisualEffectBlendingModeBehindWindow;
    bg.state=NSVisualEffectStateActive;bg.wantsLayer=YES;bg.layer.cornerRadius=17;bg.layer.masksToBounds=YES;
    p.contentView=bg;
    NSButton *label=[NSButton buttonWithTitle:@"Linux indexing" target:bg action:@selector(showOptions:)];
    label.bordered=NO;label.refusesFirstResponder=YES;label.toolTip=bg.toolTip;
    label.font=[NSFont systemFontOfSize:12 weight:NSFontWeightMedium];[label sizeToFit];
    [label setFrameOrigin:NSMakePoint(13,round((34-label.frame.size.height)/2))];[bg addSubview:label];
    NSSwitch *sw=[NSSwitch new];sw.controlSize=NSControlSizeSmall;[sw sizeToFit];
    [sw setFrameOrigin:NSMakePoint(160-sw.frame.size.width,round((34-sw.frame.size.height)/2))];
    sw.target=self;sw.action=@selector(flip:);sw.refusesFirstResponder=YES;
    sw.toolTip=@"Index Linux files in Spotlight. Turning this off removes Linux search results.";
    [sw setAccessibilityLabel:@"Linux indexing"];[bg addSubview:sw];
    self.panel=p;self.control=sw;[self refresh];
}
- (void)track {
    static NSTimeInterval nextCheck;
    NSTimeInterval now=NSDate.timeIntervalSinceReferenceDate;
    if(now>nextCheck || self.apple.terminated){
        self.apple=[NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.Spotlight"].firstObject;
        nextCheck=now+8;
    }
    pid_t pid=self.apple.processIdentifier;
    CGRect best=CGRectZero;int level=0;
    {
        NSArray *info=CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly|kCGWindowListExcludeDesktopElements,kCGNullWindowID));
        for(NSDictionary *item in info){
            // Some launchd-owned agents are absent from NSWorkspace's running list.
            if(pid>0 ? [item[(id)kCGWindowOwnerPID] intValue]!=pid :
               ![item[(id)kCGWindowOwnerName] isEqual:@"Spotlight"])continue;
            if([item[(id)kCGWindowAlpha] doubleValue]<.1 || [item[(id)kCGWindowLayer] intValue]<NSFloatingWindowLevel)continue;
            CGRect r;
            if(!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)item[(id)kCGWindowBounds],&r))continue;
            if(r.size.width<400||r.size.width>1200||r.size.height<44||r.size.height>1050)continue;
            if(r.size.width*r.size.height>best.size.width*best.size.height){
                best=r;level=[item[(id)kCGWindowLayer] intValue];
            }
        }
    }
    if(CGRectIsEmpty(best)){if(self.panel.visible)[self.panel orderOut:nil];return;}
    if(!self.panel)[self makePanel];
    NSRect r=NSRectFromCGRect(best);
    r.origin.y=NSMaxY(NSScreen.screens.firstObject.frame)-NSMaxY(r);
    NSScreen *screen=nil;
    for(NSScreen *s in NSScreen.screens)if(NSPointInRect(NSMakePoint(NSMidX(r),NSMidY(r)),s.frame)){screen=s;break;}
    NSRect safe=screen.visibleFrame,frame=NSMakeRect(NSMaxX(r)-170,NSMaxY(r)+7,170,34);
    if(NSMaxY(frame)>NSMaxY(safe))frame.origin.y=NSMinY(r)-41;
    if(!screen||!NSContainsRect(safe,frame)){if(self.panel.visible)[self.panel orderOut:nil];return;}
    NSInteger target=MIN(NSPopUpMenuWindowLevel,MAX(NSFloatingWindowLevel,level+1));
    if(self.panel.level!=target)self.panel.level=target;
    if(!NSEqualRects(self.panel.frame,frame))[self.panel setFrame:frame display:YES];
    if(!self.panel.visible){[self refresh];[self.panel orderFront:nil];[self.panel orderFrontRegardless];}
}
- (void)install:(NSMenu *)menu {
    [menu addItem:NSMenuItem.separatorItem];
    self.entry=[menu addItemWithTitle:@"Linux indexing in Spotlight" action:@selector(flip:) keyEquivalent:@""];
    self.entry.target=self;[self refresh];
    __weak LinuxIndexSwitch *weak=self;
    self.timer=[NSTimer scheduledTimerWithTimeInterval:.28 repeats:YES block:^(NSTimer *t){(void)t;[weak track];}];
    self.timer.tolerance=.06;
}
@end

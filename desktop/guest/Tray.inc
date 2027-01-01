// SPDX-License-Identifier: GPL-3.0-or-later
// Linked into TuxBridge but run as a separate Aqua accessory. A menu's modal
// event loop must never suspend the screenshot or clipboard helpers.
#include <signal.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { TXTrayMaxBytes=1024*1024, TXTrayMaxItems=24, TXTrayMaxNodes=160, TXTrayMaxDepth=6 };

// The trusted directory is already open. Only consume atomic snapshots, never
// a symlink, FIFO, or device. Keep the previous descriptor to avoid inode reuse
// while detecting changes with a single stat per idle tick.
static int txTraySnapshot(int d,int *held,void **bytes) {
    struct stat name,old,st;
    *bytes=NULL;
    if (fstatat(d,"tray.json",&name,AT_SYMLINK_NOFOLLOW) || !S_ISREG(name.st_mode) ||
        name.st_size<=0 || name.st_size>TXTrayMaxBytes) {
        if (*held<0) return 0;
        close(*held);*held=-1;
        return -1;
    }
    if (*held>=0 && !fstat(*held,&old) && old.st_dev==name.st_dev && old.st_ino==name.st_ino)
        return 0;
    int fd=openat(d,"tray.json",O_RDONLY|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
    if (fd<0) return 0;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<=0 || st.st_size>TXTrayMaxBytes) {
        close(fd);return 0;
    }
    size_t size=(size_t)st.st_size,off=0;
    uint8_t *data=malloc(size);
    if (!data) {close(fd);return 0;}
    while (off<size) {
        ssize_t n=read(fd,data+off,size-off);
        if (n<0 && errno==EINTR) continue;
        if (n<=0) {close(fd);free(data);return 0;}
        off+=(size_t)n;
    }
    if (*held>=0) close(*held);
    *held=fd;*bytes=data;
    return (int)size;
}

// Nonblocking atomic writes, even if the host exits during tracking. Do not
// create event files or queue commands for a future registration.
static int txTrayWrite(int d,const void *bytes,size_t count) {
    struct stat st;
    if (!bytes || !count || count>=512 || memchr(bytes,'\n',count) ||
        fstatat(d,"tray-events",&st,AT_SYMLINK_NOFOLLOW) || !S_ISFIFO(st.st_mode)) return 0;
    int fd=openat(d,"tray-events",O_WRONLY|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return 0;
    ssize_t n=-1;
    if (!fstat(fd,&st) && S_ISFIFO(st.st_mode)) {
        uint8_t line[512];
        memcpy(line,bytes,count);line[count]='\n';
        do n=write(fd,line,count+1);while(n<0 && errno==EINTR);
    }
    close(fd);
    return n==(ssize_t)(count+1);
}

static int txTrayPNG(const uint8_t *bytes,size_t count) {
    // Do not hand oversized or non-PNG data to an image decoder.
    if (!bytes || count<33 || count>131072 ||
        memcmp(bytes,"\x89PNG\r\n\x1a\n\0\0\0\rIHDR",16)) return 0;
    for (size_t i=16;i<=20;i+=4) {
        uint32_t n=0;
        for (size_t k=i;k<i+4;k++) n=(n<<8)|bytes[k];
        if (!n || n>256) return 0;
    }
    return 1;
}

static NSString *txTrayText(id value,NSUInteger limit) {
    if (![value isKindOfClass:NSString.class] || [value length]>limit) return @"";
    NSCharacterSet *controls=NSCharacterSet.controlCharacterSet;
    return [[value componentsSeparatedByCharactersInSet:controls] componentsJoinedByString:@" "];
}
static BOOL txTrayFlag(id value,BOOL missing) {
    return [value isKindOfClass:NSNumber.class] ? [value boolValue] : missing;
}
static NSImage *txTrayIcon(id encoded,NSString *title) {
    if ([encoded isKindOfClass:NSString.class] && [encoded length]<=180000) {
        NSData *png=[[NSData alloc] initWithBase64EncodedString:encoded options:0];
        if (txTrayPNG(png.bytes,png.length)) {
            NSBitmapImageRep *rep=[[NSBitmapImageRep alloc] initWithData:png];
            if (rep.pixelsWide>0 && rep.pixelsHigh>0 && rep.pixelsWide<=256 && rep.pixelsHigh<=256) {
                CGFloat scale=18.0/MAX(rep.pixelsWide,rep.pixelsHigh);
                NSImage *icon=[[NSImage alloc] initWithSize:NSMakeSize(rep.pixelsWide*scale,rep.pixelsHigh*scale)];
                [icon addRepresentation:rep];
                return icon;
            }
        }
    }
    return [NSImage imageWithSystemSymbolName:@"app" accessibilityDescription:title];
}

// No executable paths, D-Bus names or commands are accepted from AppKit.
// A short-lived registration ID binds each action to its original owner.
@interface TXTrayMenu : NSMenu
@property(nonatomic,copy) NSString *registration;
@property(nonatomic,strong) NSNumber *node;
@end
@implementation TXTrayMenu
@end

@interface TXMenuBar : NSObject <NSMenuDelegate>
@property(nonatomic) int directory;
@property(nonatomic) int snapshot;
@property(nonatomic,strong) NSMutableDictionary<NSString*,NSStatusItem*> *icons;
@property(nonatomic,copy) NSDictionary<NSString*,NSDictionary*> *model;
@property(nonatomic,copy) NSString *opening;
@property(nonatomic,strong) id wheel;
@end

@implementation TXMenuBar
- (void)send:(NSString *)action forID:(NSString *)key fields:(NSDictionary *)fields {
    if (!key || !self.model[key]) return;
    NSMutableDictionary *event=[@{@"id":key,@"action":action} mutableCopy];
    [event addEntriesFromDictionary:fields];
    NSData *wire=[NSJSONSerialization dataWithJSONObject:event options:0 error:nil];
    txTrayWrite(self.directory,wire.bytes,wire.length);
}
- (void)choose:(NSMenuItem *)item {
    NSArray *route=item.representedObject;
    if (item.enabled && route.count==2)
        [self send:@"click" forID:route[0] fields:@{@"item":route[1]}];
}
- (void)menuWillOpen:(NSMenu *)menu {
    if (![menu isKindOfClass:TXTrayMenu.class]) return;
    TXTrayMenu *m=(TXTrayMenu *)menu;
    if (m.node.intValue)
        [self send:@"refresh" forID:m.registration fields:@{@"item":m.node}];
}
- (TXTrayMenu *)menuFor:(NSString *)key rows:(id)rows node:(NSNumber *)node
                 depth:(NSUInteger)depth left:(NSUInteger *)left {
    if (![rows isKindOfClass:NSArray.class] || depth>TXTrayMaxDepth || !*left) return nil;
    TXTrayMenu *menu=[[TXTrayMenu alloc] initWithTitle:@""];
    menu.autoenablesItems=NO;
    menu.delegate=self;
    menu.registration=key;
    menu.node=node;
    for (NSDictionary *row in rows) {
        if (!*left) break;
        --*left;
        if (![row isKindOfClass:NSDictionary.class]) continue;
        if (txTrayFlag(row[@"separator"],NO)) {
            if (menu.numberOfItems && !menu.itemArray.lastObject.isSeparatorItem)
                [menu addItem:NSMenuItem.separatorItem];
            continue;
        }
        NSNumber *n=row[@"id"];
        if (![n isKindOfClass:NSNumber.class] || n.longLongValue!=n.intValue || n.doubleValue!=n.intValue) continue;
        NSString *label=txTrayText(row[@"label"],320);
        if (!label.length) continue;
        NSMenuItem *item=[menu addItemWithTitle:label action:@selector(choose:) keyEquivalent:@""];
        item.target=self;
        item.enabled=txTrayFlag(row[@"enabled"],YES);
        item.representedObject=@[key,n];
        TXTrayMenu *sub=[self menuFor:key rows:row[@"children"] node:n depth:depth+1 left:left];
        if (sub) {
            item.action=NULL;item.target=nil;sub.title=label;item.submenu=sub;
        }
        NSString *toggle=txTrayText(row[@"toggle"],16);
        if ([toggle isEqualToString:@"radio"] || [toggle isEqualToString:@"checkmark"]) {
            if ([toggle isEqualToString:@"radio"]) {
                NSImage *radio=[NSImage imageWithSystemSymbolName:@"circle.inset.filled" accessibilityDescription:nil];
                if (radio) item.onStateImage=radio;
            }
            int state=[row[@"state"] isKindOfClass:NSNumber.class] ? [row[@"state"] intValue] : 0;
            item.state=state==1 ? NSControlStateValueOn : state<0 ? NSControlStateValueMixed : NSControlStateValueOff;
        }
    }
    if (menu.itemArray.lastObject.isSeparatorItem) [menu removeItemAtIndex:menu.numberOfItems-1];
    return menu.numberOfItems ? menu : nil;
}
- (void)apply:(id)payload {
    NSMutableDictionary<NSString *,NSDictionary *> *next=[NSMutableDictionary dictionary];
    if ([payload isKindOfClass:NSDictionary.class] && [payload[@"v"] isEqual:@1] &&
        [payload[@"items"] isKindOfClass:NSArray.class]) {
        NSCharacterSet *bad=[[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"] invertedSet];
        NSUInteger remaining=TXTrayMaxItems;
        for (NSDictionary *row in payload[@"items"]) {
            if (!remaining--) break;
            if (![row isKindOfClass:NSDictionary.class]) continue;
            NSString *key=row[@"id"];
            if (![key isKindOfClass:NSString.class] || key.length!=32 ||
                [key rangeOfCharacterFromSet:bad].location!=NSNotFound || next[key]) continue;
            next[key]=row;
            NSStatusItem *icon=self.icons[key];
            NSDictionary *old=self.model[key];
            if (!icon) {
                icon=[NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
                if (!icon) continue;
                self.icons[key]=icon;
                icon.button.target=self;
                icon.button.action=@selector(press:);
                [icon.button sendActionOn:NSEventMaskLeftMouseDown|NSEventMaskRightMouseDown];
            }
            NSString *title=txTrayText(row[@"title"],512);
            if (!title.length) title=@"Linux app";
            NSString *tooltip=txTrayText(row[@"tooltip"],2048);
            // Never attach AppKit NSToolTip windows to background accessory
            // NSStatusBarButtons: macOS NSToolTipManager can miss mouseExited
            // across apps and leave a floating tooltip following the cursor
            // globally across the desktop. Native macOS menu bar items expose
            // labels via accessibility and their menu instead.
            icon.button.toolTip=nil;
            [icon.button setAccessibilityLabel:tooltip.length?tooltip:title];
            if (!old || ![old[@"icon"] isEqual:row[@"icon"]] || ![old[@"title"] isEqual:row[@"title"]]) {
                NSImage *im=txTrayIcon(row[@"icon"],title);
                icon.button.image=im;
                icon.button.title=im?@"":[title substringWithRange:[title rangeOfComposedCharacterSequenceAtIndex:0]];
            }
        }
    }
    for (NSString *key in self.icons.allKeys) if (!next[key]) {
        [NSStatusBar.systemStatusBar removeStatusItem:self.icons[key]];
        [self.icons removeObjectForKey:key];
    }
    self.model=next;
}
- (BOOL)poll {
    struct stat st;
    if (fstatat(self.directory,"active",&st,AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) return NO;
    void *bytes=NULL;
    int n=txTraySnapshot(self.directory,&_snapshot,&bytes);
    if (n) {
        NSData *data=n>0 ? [NSData dataWithBytesNoCopy:bytes length:n freeWhenDone:YES] : nil;
        id payload=data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        @try { [self apply:payload]; }
        @catch (NSException *e) { (void)e; [self apply:nil]; }
    }
    return YES;
}
- (NSString *)keyForButton:(NSStatusBarButton *)button {
    for (NSString *key in self.icons) if (self.icons[key].button==button) return key;
    return nil;
}
- (void)showMenu:(NSString *)key {
    self.opening=nil;
    if (![self poll] || !self.icons[key]) return;
    NSUInteger budget=TXTrayMaxNodes;
    TXTrayMenu *menu=[self menuFor:key rows:self.model[key][@"menu"] node:@0 depth:1 left:&budget];
    if (!menu) {
        [self send:@"activate" forID:key fields:@{}];
        return;
    }
    NSStatusBarButton *button=self.icons[key].button;
    [button highlight:YES];
    @try {
        [menu popUpMenuPositioningItem:nil atLocation:NSMakePoint(0,button.flipped?NSMaxY(button.bounds)+3:-3) inView:button];
    } @finally { [button highlight:NO]; }
}
- (void)press:(NSStatusBarButton *)button {
    NSString *key=[self keyForButton:button];
    if (!key || self.opening) return;
    NSEvent *event=NSApp.currentEvent;
    BOOL menu=event.type==NSEventTypeRightMouseDown || (event.modifierFlags&NSEventModifierFlagControl) ||
              txTrayFlag(self.model[key][@"menuOnly"],NO);
    if (menu) {
        [self send:@"refresh" forID:key fields:@{@"item":@0}];
        self.opening=key;
        // One short, asynchronous chance for AboutToShow to update the model.
        [self performSelector:@selector(showMenu:) withObject:key afterDelay:.055];
    } else {
        [self send:@"activate" forID:key fields:@{}];
    }
}
- (NSEvent *)extraInput:(NSEvent *)event {
    for (NSString *key in self.icons) {
        NSStatusBarButton *button=self.icons[key].button;
        if (!event.window || event.window!=button.window ||
            !NSPointInRect([button convertPoint:event.locationInWindow fromView:nil],button.bounds)) continue;
        if (event.type==NSEventTypeOtherMouseUp && event.buttonNumber==2) {
            [self send:@"secondary" forID:key fields:@{}];
            return nil;
        }
        if (event.type==NSEventTypeScrollWheel) {
            BOOL horizontal=fabs(event.scrollingDeltaX)>fabs(event.scrollingDeltaY);
            CGFloat delta=horizontal?event.scrollingDeltaX:event.scrollingDeltaY;
            if (event.directionInvertedFromDevice) delta=-delta;
            if (delta) [self send:@"scroll" forID:key fields:@{@"horizontal":@(horizontal),@"delta":@(delta>0?120:-120)}];
            return nil;
        }
    }
    return event;
}
- (void)run {
    self.snapshot=-1;
    self.icons=[NSMutableDictionary dictionary];
    __weak TXMenuBar *weakSelf=self;
    self.wheel=[NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskScrollWheel|NSEventMaskOtherMouseUp
        handler:^NSEvent *(NSEvent *event) {return [weakSelf extraInput:event];}];
    NSTimer *timer=[NSTimer scheduledTimerWithTimeInterval:.30 repeats:YES block:^(NSTimer *t){
        if (![weakSelf poll]) {
            [t invalidate];
            [NSApp stop:nil];
            // A timer is not an AppKit event. Wake nextEventMatchingMask
            // immediately so an idle Mac needn't wait for a real user click.
            NSEvent *wake=[NSEvent otherEventWithType:NSEventTypeApplicationDefined
                location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
                context:nil subtype:0 data1:0 data2:0];
            if (wake) [NSApp postEvent:wake atStart:YES];
        }
    }];
    [NSApp run];
    [timer invalidate];
    if (self.wheel) [NSEvent removeMonitor:self.wheel];
    [self apply:nil];
    if (self.snapshot>=0) close(self.snapshot);
}
@end

static int trayMain(int d) {
    @autoreleasepool {
        signal(SIGPIPE,SIG_IGN);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        TXMenuBar *bar=[TXMenuBar new];
        bar.directory=d;
        [bar run];
    }
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Native macOS HUD for hardware keys controlled by the host. Reads one atomic
// JSON file from the trusted TuxBridge directory and draws a liquid-glass panel.
@interface TXHudBar : NSView
@property(nonatomic,strong) NSColor *fillColor;
@property(nonatomic,assign) CGFloat level;
@end
@implementation TXHudBar
- (BOOL)isOpaque { return NO; }
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSRect r=NSInsetRect(self.bounds,0,1);
    CGFloat radius=r.size.height/2;
    [[NSColor colorWithWhite:1 alpha:.22] setFill];
    [[NSBezierPath bezierPathWithRoundedRect:r xRadius:radius yRadius:radius] fill];
    CGFloat level=fmin(1.0,fmax(0.0,self.level));
    if(level>0){
        NSRect fill=r;
        fill.size.width=fmax(r.size.height,r.size.width*level);
        if(fill.size.width>r.size.width)fill.size.width=r.size.width;
        [self.fillColor setFill];
        [[NSBezierPath bezierPathWithRoundedRect:fill xRadius:radius yRadius:radius] fill];
    }
}
@end

@interface TXHudController : NSObject {
    int _directory;
    dev_t _lastDev;
    ino_t _lastIno;
    struct timespec _lastMtime;
    BOOL _hasLast;
}
@property(nonatomic,strong) NSPanel *panel;
@property(nonatomic,strong) NSVisualEffectView *glass;
@property(nonatomic,strong) NSImageView *iconView;
@property(nonatomic,strong) NSTextField *titleLabel;
@property(nonatomic,strong) NSTextField *subtitleLabel;
@property(nonatomic,strong) NSTextField *noteLabel;
@property(nonatomic,strong) TXHudBar *bar;
@property(nonatomic,strong) NSTimer *hideTimer;
- (instancetype)initWithDirectory:(int)d;
- (void)start;
@end

static NSFont *txHudFont(CGFloat size,NSFontWeight weight) {
    return [NSFont systemFontOfSize:size weight:weight];
}

static NSTextField *txHudLabel(NSFont *font,NSColor *color) {
    NSTextField *label=[[NSTextField alloc] initWithFrame:NSZeroRect];
    label.editable=NO;
    label.selectable=NO;
    label.bezeled=NO;
    label.drawsBackground=NO;
    label.bordered=NO;
    label.font=font;
    label.textColor=color;
    label.lineBreakMode=NSLineBreakByTruncatingTail;
    [label setContentCompressionResistancePriority:250 forOrientation:NSLayoutConstraintOrientationHorizontal];
    return label;
}

static NSString *txHudSymbol(NSString *icon,BOOL muted) {
    if([icon isEqualToString:@"volume"] || [icon isEqualToString:@"audio"])
        return muted?@"speaker.slash.fill":@"speaker.wave.2.fill";
    if([icon isEqualToString:@"brightness"]) return @"sun.max.fill";
    if([icon isEqualToString:@"mic"]) return muted?@"mic.slash.fill":@"mic.fill";
    if([icon isEqualToString:@"touchpad"]) return @"hand.tap.fill";
    if([icon isEqualToString:@"kbd"]) return @"keyboard.fill";
    if([icon isEqualToString:@"profile"]) return @"speedometer";
    if([icon isEqualToString:@"aura"]) return @"lightbulb.fill";
    if([icon isEqualToString:@"rog"]) return @"gamecontroller.fill";
    return @"info.circle.fill";
}

static NSColor *txHudColor(NSString *name) {
    if([name isEqualToString:@"red"]) return NSColor.systemRedColor;
    if([name isEqualToString:@"green"]) return NSColor.systemGreenColor;
    if([name isEqualToString:@"orange"]) return NSColor.systemOrangeColor;
    if([name isEqualToString:@"purple"]) return NSColor.systemPurpleColor;
    if([name isEqualToString:@"cyan"]) return NSColor.systemTealColor;
    if([name isEqualToString:@"amber"]) return NSColor.systemYellowColor;
    return NSColor.systemBlueColor;
}

@implementation TXHudController
- (instancetype)initWithDirectory:(int)d {
    self=[super init];
    if(self)_directory=d;
    return self;
}

- (void)buildPanel {
    NSRect frame=NSMakeRect(0,0,328,124);
    NSPanel *panel=[[NSPanel alloc] initWithContentRect:frame
        styleMask:(NSWindowStyleMaskBorderless|NSWindowStyleMaskNonactivatingPanel)
        backing:NSBackingStoreBuffered defer:NO];
    panel.opaque=NO;
    panel.backgroundColor=NSColor.clearColor;
    panel.hasShadow=YES;
    panel.level=NSStatusWindowLevel;
    panel.hidesOnDeactivate=NO;
    panel.releasedWhenClosed=NO;
    panel.collectionBehavior=(NSWindowCollectionBehaviorCanJoinAllSpaces|
        NSWindowCollectionBehaviorStationary|NSWindowCollectionBehaviorIgnoresCycle|
        NSWindowCollectionBehaviorFullScreenAuxiliary);
    panel.ignoresMouseEvents=YES;
    panel.alphaValue=0;
    NSView *content=panel.contentView;
    content.wantsLayer=YES;
    NSVisualEffectView *glass=[[NSVisualEffectView alloc] initWithFrame:frame];
    glass.autoresizingMask=NSViewWidthSizable|NSViewHeightSizable;
    glass.material=NSVisualEffectMaterialHUDWindow;
    glass.blendingMode=NSVisualEffectBlendingModeBehindWindow;
    glass.state=NSVisualEffectStateActive;
    glass.wantsLayer=YES;
    glass.layer.cornerRadius=24;
    glass.layer.masksToBounds=YES;
    [content addSubview:glass];
    NSImageView *icon=[[NSImageView alloc] initWithFrame:NSMakeRect(22,38,58,58)];
    icon.imageScaling=NSImageScaleProportionallyUpOrDown;
    icon.imageAlignment=NSImageAlignCenter;
    [glass addSubview:icon];
    NSTextField *title=txHudLabel(txHudFont(12,NSFontWeightMedium),[NSColor labelColor]);
    title.frame=NSMakeRect(94,84,212,17);
    [glass addSubview:title];
    NSTextField *subtitle=txHudLabel(txHudFont(25,NSFontWeightSemibold),[NSColor labelColor]);
    subtitle.frame=NSMakeRect(94,51,212,32);
    [glass addSubview:subtitle];
    TXHudBar *bar=[[TXHudBar alloc] initWithFrame:NSMakeRect(94,36,212,9)];
    [glass addSubview:bar];
    NSTextField *note=txHudLabel(txHudFont(11,NSFontWeightRegular),[NSColor secondaryLabelColor]);
    note.frame=NSMakeRect(94,15,212,15);
    [glass addSubview:note];
    self.panel=panel;
    self.glass=glass;
    self.iconView=icon;
    self.titleLabel=title;
    self.subtitleLabel=subtitle;
    self.noteLabel=note;
    self.bar=bar;
}

- (void)positionPanel {
    NSScreen *screen=NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if(!screen || !self.panel)return;
    NSRect vf=screen.visibleFrame;
    NSRect frame=self.panel.frame;
    frame.origin.x=NSMidX(vf)-frame.size.width/2;
    frame.origin.y=vf.origin.y+112;
    [self.panel setFrame:frame display:NO];
}

- (void)showPayload:(NSDictionary *)obj {
    if(!self.panel)[self buildPanel];
    NSString *icon=[obj[@"icon"] isKindOfClass:NSString.class] ? obj[@"icon"] : @"";
    NSString *title=[obj[@"title"] isKindOfClass:NSString.class] ? obj[@"title"] : @"";
    NSString *subtitle=[obj[@"subtitle"] isKindOfClass:NSString.class] ? obj[@"subtitle"] : @"";
    NSString *note=[obj[@"note"] isKindOfClass:NSString.class] ? obj[@"note"] : @"";
    NSString *accent=[obj[@"accent"] isKindOfClass:NSString.class] ? obj[@"accent"] : @"blue";
    BOOL muted=[obj[@"muted"] isKindOfClass:NSNumber.class] && [obj[@"muted"] boolValue];
    NSColor *color=txHudColor(accent);
    NSString *symbol=txHudSymbol(icon,muted);
    NSImage *image=[NSImage imageWithSystemSymbolName:symbol accessibilityDescription:title];
    if(image){
        NSImageSymbolConfiguration *cfg=[NSImageSymbolConfiguration configurationWithPointSize:32 weight:NSFontWeightSemibold];
        image=[image imageWithSymbolConfiguration:cfg] ?: image;
    }
    self.iconView.image=image;
    self.iconView.contentTintColor=color;
    self.titleLabel.stringValue=title;
    self.subtitleLabel.stringValue=subtitle.length ? subtitle : title;
    self.subtitleLabel.textColor=color;
    self.noteLabel.stringValue=note;
    if([obj[@"level"] isKindOfClass:NSNumber.class]){
        self.bar.hidden=NO;
        self.bar.level=(CGFloat)[obj[@"level"] doubleValue];
        self.bar.fillColor=color;
        [self.bar setNeedsDisplay:YES];
    }else{
        self.bar.hidden=YES;
    }
    [self positionPanel];
    self.panel.alphaValue=1;
    [self.panel orderFrontRegardless];
    [self.hideTimer invalidate];
    self.hideTimer=[NSTimer scheduledTimerWithTimeInterval:1.8 target:self selector:@selector(hideHud:) userInfo:nil repeats:NO];
}

- (void)hideHud:(NSTimer *)timer {
    (void)timer;
    if(!self.panel)return;
    __weak TXHudController *weakSelf=self;
    [NSAnimationContext runAnimationGroup:^(NSAnimationContext *ctx) {
        ctx.duration=.22;
        weakSelf.panel.animator.alphaValue=0;
    } completionHandler:^{
        TXHudController *strongSelf=weakSelf;
        if(strongSelf && strongSelf.panel.alphaValue<.05)[strongSelf.panel orderOut:nil];
    }];
}

- (void)poll {
    if(_directory<0)return;
    struct stat st;
    if(fstatat(_directory,"host-hud.json",&st,AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode) ||
       st.st_size<=0 || st.st_size>1024) return;
    if(_hasLast && st.st_dev==_lastDev && st.st_ino==_lastIno &&
       st.st_mtimespec.tv_sec==_lastMtime.tv_sec && st.st_mtimespec.tv_nsec==_lastMtime.tv_nsec) return;
    int fd=openat(_directory,"host-hud.json",O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return;
    char buf[1025];
    ssize_t n=read(fd,buf,sizeof buf-1);
    struct stat fst;
    BOOL ok=!fstat(fd,&fst) && S_ISREG(fst.st_mode) && n>0 && n<=1024;
    close(fd);
    if(!ok)return;
    _lastDev=fst.st_dev;
    _lastIno=fst.st_ino;
    _lastMtime=fst.st_mtimespec;
    _hasLast=YES;
    time_t now=time(NULL);
    if(now>0 && fst.st_mtimespec.tv_sec>0 && (now-fst.st_mtimespec.tv_sec)>3)return;
    NSData *raw=[NSData dataWithBytes:buf length:(NSUInteger)n];
    id obj=[NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
    if(![obj isKindOfClass:NSDictionary.class])return;
    [self showPayload:obj];
}

- (void)start {
    if(_directory>=0){
        struct stat st;
        if(!fstatat(_directory,"host-hud.json",&st,AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode)){
            _lastDev=st.st_dev;
            _lastIno=st.st_ino;
            _lastMtime=st.st_mtimespec;
            _hasLast=YES;
        }
    }
    [NSTimer scheduledTimerWithTimeInterval:.08 target:self selector:@selector(poll) userInfo:nil repeats:YES];
}
@end

static TXHudController *gHudController;
static void txStartHud(int d) {
    if(gHudController)return;
    gHudController=[[TXHudController alloc] initWithDirectory:d];
    [gHudController start];
}

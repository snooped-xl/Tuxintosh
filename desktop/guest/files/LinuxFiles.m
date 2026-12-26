// SPDX-License-Identifier: GPL-3.0-or-later
#import <AppKit/AppKit.h>
#import "TuxBrand.h"
#import <sys/mount.h>
#import <sys/stat.h>
#import <unistd.h>
#import <fcntl.h>
#import <time.h>
#import <errno.h>
#import "LinuxIndexSwitch.h"
static NSString *const root=@"/Volumes/Linux";
static NSString *const support=@"/Library/Application Support/Apfelkern";
static NSString *cache(NSString *part) {
    return [[NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/Apfelkern"] stringByAppendingPathComponent:part];
}
static NSString *ipc(NSString *name){return [cache(@"LinuxFiles") stringByAppendingPathComponent:name];}
static BOOL valid(NSString *p) {
    if (![p isKindOfClass:NSString.class] || (![p isEqual:root] && ![p hasPrefix:@"/Volumes/Linux/"]) ||
        ![p.stringByStandardizingPath isEqual:p] || [p containsString:@"//"] ||
        [p rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound) return NO;
    for (NSString *s in p.pathComponents) if ([s isEqual:@".."] || [s isEqual:@"."]) return NO;
    struct statfs fs={0};
    return p.fileSystemRepresentation && !statfs(p.fileSystemRepresentation,&fs) &&
         !strcmp(fs.f_mntonname,"/Volumes/Linux") && !strcmp(fs.f_fstypename,"linuxfs");
}
static NSAlert *prompt(NSString *title,NSString *body,NSString *positive) {
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *a=[NSAlert new];a.messageText=title;a.informativeText=body;
    if(TuxintoshIcon())a.icon=TuxintoshIcon();
    if(positive){[a addButtonWithTitle:positive];[a addButtonWithTitle:@"Cancel"];}
    else [a addButtonWithTitle:@"OK"];
    return a;
}
static BOOL ask(NSString *title,NSString *body,NSString *positive) {
    return [prompt(title,body,positive) runModal]==NSAlertFirstButtonReturn;
}
static NSDictionary *request(NSString *action,NSString *path,NSString *choice) {
    NSString *token=NSUUID.UUID.UUIDString.lowercaseString;
    NSString *inbox=ipc([token stringByAppendingString:@".request"]);
    NSString *reply=ipc([token stringByAppendingString:@".reply"]);
    NSData *msg=[NSJSONSerialization dataWithJSONObject:@{@"action":action,@"path":path,@"handler":choice?:@""} options:0 error:nil];
    if (![msg writeToFile:inbox options:NSDataWritingAtomic error:nil])return nil;
    double end=NSProcessInfo.processInfo.systemUptime+([action isEqual:@"run"]?85:8);
    while (NSProcessInfo.processInfo.systemUptime<end) {
        struct stat st;
        if (!lstat(reply.fileSystemRepresentation,&st) && S_ISREG(st.st_mode) && st.st_size>0 && st.st_size<=65536){
            NSData *bytes=[NSData dataWithContentsOfFile:reply];
            unlink(reply.fileSystemRepresentation);
            id data=bytes?[NSJSONSerialization JSONObjectWithData:bytes options:0 error:nil]:nil;
            if (![data isKindOfClass:NSDictionary.class])return nil;
            return data;
        }
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.045]];
    }
    unlink(inbox.fileSystemRepresentation);
    return nil;
}
static NSDictionary *checked(NSString *action,NSString *path,NSString *choice){
    NSDictionary *r=request(action,path,choice);
    if(!r || r[@"error"]) {
        ask(@"Linux Files",r[@"error"]?:@"The Linux file service did not respond. Check the Linux volume and try again.",nil);
        return nil;
    }
    return r;
}
static NSString *folderOf(NSString *p) {
    BOOL dir=NO;
    return [NSFileManager.defaultManager fileExistsAtPath:p isDirectory:&dir] && dir ? p : p.stringByDeletingLastPathComponent;
}
static void launch(NSString *action,NSString *p,NSString *handler){
    NSDictionary *r=checked(action,p,handler);
    if(!r)return;
    NSString *app=r[@"bundle"];
    if (![app isKindOfClass:NSString.class] || ![app hasPrefix:[support stringByAppendingString:@"/LinuxApps/Launch-"]] ||
        ![app.stringByStandardizingPath isEqual:app] || ![app.pathExtension isEqual:@"app"] ||
        ![NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:app]])
        ask(@"Couldn’t open the Linux window",@"The application helper is unavailable.",nil);
}
static void showProperties(NSString *p, NSDictionary *r){
    unsigned mode=[r[@"mode"] unsignedIntValue]; BOOL file=[r[@"kind"] isEqual:@"file"];
    NSString *s=[NSString stringWithFormat:@"%@\n%@  ·  %@ bytes\nOwner %@  ·  Group %@  ·  Mode %04o\n%@",
        [p substringFromIndex:root.length].length?[p substringFromIndex:root.length]:@"/",
        r[@"mime"],r[@"size"],r[@"uid"],r[@"gid"],mode,
        [r[@"noexec"] boolValue]?@"This Linux location disallows execution.":@"Changes apply to the original Linux file."];
    BOOL deb=[p.pathExtension.lowercaseString isEqual:@"deb"];
    BOOL allowed=file && !deb && [r[@"owned"] boolValue] && !(mode&07000);
    if(deb)s=[s stringByAppendingString:@"\nDebian packages open in COSMIC Store for review."];
    NSAlert *a=prompt(p.lastPathComponent,s,allowed?@"Apply":nil);
    NSButton *box=[NSButton checkboxWithTitle:@"Allow the owner to run this file" target:nil action:NULL];
    if(allowed){box.state=(mode&0100)?NSControlStateValueOn:NSControlStateValueOff;[box sizeToFit];a.accessoryView=box;}
    if([a runModal]==NSAlertFirstButtonReturn && allowed && (!!(mode&0100)!=(box.state==NSControlStateValueOn)))
        checked(box.state==NSControlStateValueOn?@"enable":@"disable",p,r[@"identity"]);
}
static void dispatchFile(NSString *action,NSString *p);
static void chooseAction(NSString *p) {
    NSArray *actions=@[@"open",@"choose",@"reveal",@"terminal",@"copy",@"search",@"properties",@"run",@"package"];
    NSArray *titles=@[@"Open",@"Open With…",@"Show in Finder",@"Open Location in kitty",@"Copy Linux Path",@"Open Spotlight",@"Linux Properties…",@"Run on Linux…",@"Review in COSMIC Store…"];
    BOOL deb=[p.pathExtension.lowercaseString isEqual:@"deb"];
    BOOL dir=[p isEqual:folderOf(p)];
    NSPopUpButton *pop=[[NSPopUpButton alloc]initWithFrame:NSMakeRect(0,0,290,28) pullsDown:NO];
    for(NSUInteger k=0;k<actions.count;k++){
        if((k==7 && (deb||dir)) || (k==8&&!deb) || (k==1&&dir))continue;
        [pop addItemWithTitle:titles[k]];pop.lastItem.representedObject=actions[k];
    }
    NSAlert *a=prompt(@"Linux File Actions",p.lastPathComponent,@"Continue");a.accessoryView=pop;
    if([a runModal]==NSAlertFirstButtonReturn)dispatchFile(pop.selectedItem.representedObject,p);
}
static void openFile(NSString *p,NSDictionary *r,BOOL choose) {
    if([r[@"kind"] isEqual:@"directory"]){[NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:p]];return;}
    NSString *mime=r[@"mime"]?:@"application/octet-stream";
    NSString *key=[@"LinuxHandler." stringByAppendingString:mime];
    NSUserDefaults *defaults=NSUserDefaults.standardUserDefaults;
    NSString *handler=choose?nil:[defaults stringForKey:key];
    NSURL *url=[NSURL fileURLWithPath:p];
    NSWorkspace *ws=NSWorkspace.sharedWorkspace;
    NSMutableDictionary *mac=[NSMutableDictionary dictionary];
    NSMutableArray *options=[NSMutableArray array];
    for(NSURL *u in [ws URLsForApplicationsToOpenURL:url]) {
        NSString *bid=[NSBundle bundleWithURL:u].bundleIdentifier;
        if(!bid || [bid hasPrefix:@"org.apfelkern.portal."] || [bid hasPrefix:@"org.tuxintosh."])continue;
        NSString *v=[@"mac:" stringByAppendingString:bid];mac[v]=u;
        [options addObject:@{@"name":[@"Mac  ·  " stringByAppendingString:u.lastPathComponent.stringByDeletingPathExtension],@"id":v}];
    }
    for(NSDictionary *d in r[@"apps"]) [options addObject:d];
    if(!options.count){ask(@"No compatible app found",@"Use Finder’s Open With menu to select another Mac app.",nil);return;}
    if(![[options valueForKey:@"id"]containsObject:handler?:@""])handler=nil;
    if(!handler){
        NSAlert *a=prompt(@"Open With",p.lastPathComponent,@"Open");
        NSView *box=[[NSView alloc]initWithFrame:NSMakeRect(0,0,314,66)];
        NSPopUpButton *pop=[[NSPopUpButton alloc]initWithFrame:NSMakeRect(0,32,314,30) pullsDown:NO];
        for(NSDictionary *d in options){
            [pop.menu addItemWithTitle:d[@"name"] action:NULL keyEquivalent:@""];pop.lastItem.representedObject=d[@"id"];
        }
        NSButton *remember=[NSButton checkboxWithTitle:@"Remember for this type on Linux" target:nil action:NULL];
        [remember sizeToFit];[box addSubview:pop];[box addSubview:remember];a.accessoryView=box;
        if([a runModal]!=NSAlertFirstButtonReturn)return;
        handler=pop.selectedItem.representedObject;
        if(remember.state==NSControlStateValueOn)[defaults setObject:handler forKey:key];
        else if(choose)[defaults removeObjectForKey:key];
        [defaults synchronize];
    }
    if(mac[handler]){
        [ws openURLs:@[url] withApplicationAtURL:mac[handler] configuration:NSWorkspaceOpenConfiguration.configuration completionHandler:nil];
    }else launch(@"handler",p,handler);
}
static void dispatchFile(NSString *action,NSString *p) {
    if(!valid(p)){ask(@"Choose a file on Linux",@"These actions are available only in the Linux location in Finder.",nil);return;}
    NSWorkspace *ws=NSWorkspace.sharedWorkspace;
    if([action isEqual:@"reveal"]){[ws activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:p]]];return;}
    if([action isEqual:@"copy"]){
        NSPasteboard *pb=NSPasteboard.generalPasteboard;[pb clearContents];
        [pb setString:p.length>root.length?[p substringFromIndex:root.length]:@"/" forType:NSPasteboardTypeString];return;
    }
    if([action isEqual:@"search"]){
        if(![ws openURL:[NSURL URLWithString:@"spotlight://"]])
            ask(@"Couldn’t open Spotlight",@"Press Command–Space to open Spotlight.",nil);
        return;
    }
    if([action isEqual:@"terminal"]){launch(@"terminal",folderOf(p),nil);return;}
    if([action isEqual:@"actions"]){chooseAction(p);return;}
    NSDictionary *r=checked(@"info",p,nil);if(!r)return;
    if([action isEqual:@"properties"]){showProperties(p,r);return;}
    if([p.pathExtension.lowercaseString isEqual:@"deb"] && ![action isEqual:@"choose"]){
        if(ask(@"Review this package on Linux?",[NSString stringWithFormat:@"%@ opens in COSMIC Store. You can inspect it there before installing. If you choose Install, Linux will ask for administrator approval in its own secure dialog.",p.lastPathComponent],@"Review Package"))
            launch(@"package",p,nil);
        return;
    }
    if([action isEqual:@"run"] || ([action isEqual:@"open"] && [p.pathExtension.lowercaseString isEqual:@"appimage"])){
        if(![r[@"runnable"] boolValue]){ask(@"Cannot run this file",@"Check the executable switch in Linux Properties and the mount’s permissions. Only Linux programs and scripts with a valid interpreter can run.",nil);return;}
        if(ask(@"Run this Linux program?",[NSString stringWithFormat:@"%@ will run as your Linux user. Only continue if you trust the file. Linux will confirm the file before launching it.",p.lastPathComponent],@"Continue"))
            launch(@"run",p,r[@"identity"]);
        return;
    }
    if([action isEqual:@"open"] || [action isEqual:@"choose"])openFile(p,r,[action isEqual:@"choose"]);
}
static void pick(void){
    if(!valid(root))return;
    NSOpenPanel *panel=NSOpenPanel.openPanel;
    panel.directoryURL=[NSURL fileURLWithPath:root];panel.canChooseDirectories=YES;panel.canChooseFiles=YES;
    panel.allowsMultipleSelection=NO;panel.prompt=@"Actions";panel.message=@"Choose a file or folder on Linux";
    [NSApp activateIgnoringOtherApps:YES];
    if([panel runModal]==NSModalResponseOK) dispatchFile(@"actions",panel.URL.path);
}
// Only acknowledgements cross this boundary. No password controls.
static void consentTick(void){
    static BOOL busy=NO;
    if(busy || NSApp.modalWindow)return;
    NSArray *items=[NSFileManager.defaultManager contentsOfDirectoryAtPath:ipc(@"") error:nil];
    for(NSString *file in items){
        if(file.length!=48 || ![file hasPrefix:@"consent-"] || ![file hasSuffix:@".request"])continue;
        NSString *tok=[file substringWithRange:NSMakeRange(8,32)];
        if([tok rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdef"].invertedSet].location!=NSNotFound)continue;
        NSString *req=ipc(file),*reply=ipc([file.stringByDeletingPathExtension stringByAppendingString:@".reply"]);
        struct stat st={},check={};char buf[32]={};
        if(!lstat(reply.fileSystemRepresentation,&check))continue;
        int fd=open(req.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
        if(fd<0)continue;
        BOOL ok=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&!(st.st_mode&077)&&
            read(fd,buf,sizeof buf)==16 && !memcmp(buf,"sudo-askpass-v1\n",16);
        close(fd);if(!ok)continue;
        busy=YES;
        NSAlert *notice=prompt(@"Continue on Linux?",@"A Linux app needs administrator access. If you requested this change, continue and enter your password in the Linux system dialog.",@"Continue to Linux");
        notice.alertStyle=NSAlertStyleInformational;
        notice.buttons.firstObject.keyEquivalent=@"";
        notice.buttons.lastObject.keyEquivalent=@"\033";
        NSTimer *expiry=[NSTimer timerWithTimeInterval:.35 repeats:YES block:^(NSTimer *timer){
            struct stat now={};
            if(lstat(req.fileSystemRepresentation,&now) || now.st_ino!=st.st_ino || time(NULL)-st.st_mtime>=43){
                [timer invalidate];if(NSApp.modalWindow==notice.window)[NSApp abortModal];
            }
        }];
        [NSRunLoop.currentRunLoop addTimer:expiry forMode:NSModalPanelRunLoopMode];
        BOOL allow=[notice runModal]==NSAlertFirstButtonReturn;
        [expiry invalidate];
        if(!lstat(req.fileSystemRepresentation,&check) && check.st_ino==st.st_ino){
            NSString *tmp=ipc([@"." stringByAppendingString:NSUUID.UUID.UUIDString]);
            int out=open(tmp.fileSystemRepresentation,O_CREAT|O_EXCL|O_WRONLY|O_NOFOLLOW|O_CLOEXEC,0600);
            if(out>=0){
                const char *v=allow?"yes\n":"no\n";
                BOOL sent=write(out,v,strlen(v))==(ssize_t)strlen(v);close(out);
                if(sent)rename(tmp.fileSystemRepresentation,reply.fileSystemRepresentation);
                unlink(tmp.fileSystemRepresentation);
            }
        }
        busy=NO;break;
    }
}
@interface LinuxFiles : NSObject <NSApplicationDelegate>
@property(strong) NSStatusItem *item;
@property(strong) LinuxIndexSwitch *indexSwitch;
@end
@implementation LinuxFiles
- (void)actionterminal:(NSPasteboard *)pb userData:(NSString *)data error:(NSString **)err{(void)data;[self linuxFile:pb userData:@"terminal" error:err];}
- (void)actionsearch:(NSPasteboard *)pb userData:(NSString *)data error:(NSString **)err{(void)data;[self linuxFile:pb userData:@"search" error:err];}
- (void)actioncopy:(NSPasteboard *)pb userData:(NSString *)data error:(NSString **)err{(void)data;[self linuxFile:pb userData:@"copy" error:err];}
- (void)actionactions:(NSPasteboard *)pb userData:(NSString *)data error:(NSString **)err{(void)data;[self linuxFile:pb userData:@"actions" error:err];}
- (void)actionproperties:(NSPasteboard *)pb userData:(NSString *)data error:(NSString **)err{(void)data;[self linuxFile:pb userData:@"properties" error:err];}
- (void)linuxFile:(NSPasteboard *)pb userData:(NSString *)verb error:(NSString **)err {
    NSArray *urls=[pb readObjectsForClasses:@[NSURL.class] options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
    NSURL *url=urls.firstObject;
    if(!url) {
        id names=[pb propertyListForType:NSFilenamesPboardType];
        if([names isKindOfClass:NSArray.class] && [names count]==1 && [[names firstObject] isKindOfClass:NSString.class])
            url=[NSURL fileURLWithPath:[names firstObject]];
        else {
            NSString *value=[pb stringForType:NSPasteboardTypeFileURL];
            if(value)url=[NSURL URLWithString:value];
        }
    }
    [NSApp activateIgnoringOtherApps:YES];
    if(urls.count>1 || !url.isFileURL || !valid(url.path)){if(err)*err=@"Choose one item on the Linux volume.";return;}
    dispatchFile(verb,url.path);
}
- (void)doMenu:(NSMenuItem *)item {
    if ([item.representedObject isEqual:@"pick"])pick();
    else if ([item.representedObject isEqual:@"home"]) {
        NSString *path=[NSString stringWithContentsOfFile:ipc(@"home") encoding:NSUTF8StringEncoding error:nil];
        [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:(valid(path)?path:root)]];
    } else dispatchFile(item.representedObject,root);
}
- (void)application:(NSApplication*)app openURLs:(NSArray<NSURL*>*)urls{
    (void)app;
    if(urls.count!=1)return;
    if(urls.firstObject.isFileURL) {
        NSString *item=urls.firstObject.path;
        if(valid(item))dispatchFile(@"actions",item);
        return;
    }
    NSURLComponents *c=[NSURLComponents componentsWithURL:urls.firstObject resolvingAgainstBaseURL:NO];
    if(![c.scheme isEqual:@"tuxintosh-files"] || c.user || c.password || c.port || c.path.length || c.queryItems.count!=1 ||
        ![c.queryItems.firstObject.name isEqual:@"path"] || ![@[@"open",@"choose",@"terminal",@"search",@"copy",@"properties",@"run",@"package"] containsObject:c.host?:@""])return;
    NSString *path=c.queryItems.firstObject.value;
    if(valid(path))dispatchFile(c.host,path);
}
- (void)applicationDidFinishLaunching:(NSNotification*)note{
    (void)note;
    if(TuxintoshIcon())NSApp.applicationIconImage=TuxintoshIcon();
    [NSApp setServicesProvider:self];


    if(!valid(root))return;
    self.item=[NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    self.item.button.title=@"Linux";
    NSMenu *menu=[NSMenu new];
    for(NSArray *d in @[@[@"Linux Home",@"home"],@[@"Linux Volume",@"open"],@[@"File Actions…",@"pick"],@[@"Open Spotlight",@"search"]]){
        NSMenuItem *item=[menu addItemWithTitle:d[0] action:@selector(doMenu:) keyEquivalent:@""];
        item.target=self;item.representedObject=d[1];
    }
    self.indexSwitch=[LinuxIndexSwitch new];
    [self.indexSwitch install:menu];
    self.item.menu=menu;
    [NSTimer scheduledTimerWithTimeInterval:.6 repeats:YES block:^(NSTimer *timer){(void)timer;consentTick();}];
}
- (BOOL)applicationShouldHandleReopen:(NSApplication *)app hasVisibleWindows:(BOOL)windows {
    (void)app;(void)windows;pick();return NO;
}
@end
int main(int argc,char **argv) {@autoreleasepool{
    if(argc==3){
        NSString *verb=@(argv[1]),*p=@(argv[2]);
        if([verb isEqual:@"self-test"]){
            BOOL ok=valid(p)&&!valid(@"/Volumes/Linux/../Macintosh HD")&&!valid(@"/Applications") &&
                     !valid(@"/Volumes/LinuxOther") && [folderOf(p) isEqual:p] &&
                     [[NSBundle.mainBundle.infoDictionary objectForKey:@"NSServices"] count]==5;
            printf("LinuxFiles scope=%s services=5\n",ok?"ok":"failed");return ok?0:1;
        }
        if(!valid(p))return 2;
        [NSApplication sharedApplication];[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        dispatchFile(verb,p);
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.35]];return 0;
    }
    [NSApplication sharedApplication];[NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    __attribute__((objc_precise_lifetime)) LinuxFiles *app=[LinuxFiles new];NSApp.delegate=app;[NSApp run];return 0;
}}

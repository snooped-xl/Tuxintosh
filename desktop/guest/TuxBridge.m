// SPDX-License-Identifier: GPL-3.0-or-later
// A logged-in user helper. Only the focused panel forwards capture keys.
// No capture takes place here: Apple owns the tools, consent and save UI.
#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#include <TargetConditionals.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../shell/ClipboardWireV2.h"
extern char **environ;
// On this Mac guest, the embedded authorization sheet fails during
// credential handoff. Prefer Apple's standalone SecurityAgent dialog.
// This changes only the presentation. Authorization still belongs to
// macOS, and any existing user or managed preference takes precedence.
static void preferStandaloneAuthorization(void) {
#if TARGET_OS_OSX
    CFStringRef domain=CFSTR("com.apple.Preferences"), key=CFSTR("UseSheets");
    if(CFPreferencesAppValueIsForced(key,domain))return;
    CFPropertyListRef current=CFPreferencesCopyAppValue(key,domain);
    if(current){
        CFRelease(current);
        return;
    }
    CFPreferencesSetAppValue(key,kCFBooleanFalse,domain);
    if(!CFPreferencesAppSynchronize(domain))
        fprintf(stderr,"TuxBridge: could not save the authorization dialog preference\n");
#endif
}
// The floating preview can stall before Apple moves a finished capture to
// its destination. Default to direct delivery for every toolbar caller.
// Options remains authoritative, including an explicit choice to show it.
static void preferDirectCaptureDelivery(void) {
#if TARGET_OS_OSX
    CFStringRef domain=CFSTR("com.apple.screencapture"), key=CFSTR("show-thumbnail");
    if(CFPreferencesAppValueIsForced(key,domain))return;
    CFPropertyListRef current=CFPreferencesCopyAppValue(key,domain);
    if(current){
        CFRelease(current);
        return;
    }
    CFPreferencesSetAppValue(key,kCFBooleanFalse,domain);
    if(!CFPreferencesAppSynchronize(domain))
        fprintf(stderr,"TuxBridge: could not save the capture preview preference\n");
#endif
}
// Apple owns destination selection. Use the Clipboard as the initial
// target only when the user hasn't chosen a destination or a custom folder.
// Control always means copy. Keep subsequent choices made in Options.
static BOOL prefersClipboard(id target, id location) {
    if(!target)return !location;
    return [target isKindOfClass:NSString.class] && [target isEqualToString:@"clipboard"];
}
static const char *captureArguments(char digit,char ctrl,BOOL clipboard) {
    if(ctrl!='0' && ctrl!='1')return NULL;
    switch(digit){
    case '3':return ctrl=='1'||clipboard ? "-c" : "-up";
    case '4':return ctrl=='1'||clipboard ? "-ic" : "-upi";
    // Screenshot.app exits if SystemUIServer's XPC endpoint is hidden.
    // Use the launcher’s own interactive mode via the same Apple command.
    // No capture or recording starts until a user chooses it in the toolbar.
    case '5':return "-uUpi";
    default:return NULL;
    }
}
static void capture(const char pair[2]){
    if(!captureArguments(pair[0],pair[1],NO))return;
    CFStringRef domain=CFSTR("com.apple.screencapture");
    id target=CFBridgingRelease(CFPreferencesCopyAppValue(CFSTR("target"),domain));
    id location=target ? nil : CFBridgingRelease(CFPreferencesCopyAppValue(CFSTR("location"),domain));
    BOOL clipboard=prefersClipboard(target,location);
    if(pair[0]=='5' && clipboard && !target && !CFPreferencesAppValueIsForced(CFSTR("target"),domain)){
        // The toolbar owns both screenshots and recordings. Do not supply a
        // file, start recording, or override its selected capture mode.
        CFPreferencesSetAppValue(CFSTR("target"),CFSTR("clipboard"),domain);
        if(!CFPreferencesAppSynchronize(domain))
            fprintf(stderr,"TuxBridge: could not persist initial screenshot destination\n");
    }
    const char *args=captureArguments(pair[0],pair[1],clipboard);
    // Keep all modes under one user-approved responsible application,
    // including file saves and Apple's toolbar. Never replay a request.
    char *const argv[]={"/Applications/Tuxintosh Screenshot.app/Contents/MacOS/TuxintoshScreenshot",
                        (char*)args,NULL};
    pid_t pid;
    int err=posix_spawn(&pid,argv[0],NULL,NULL,argv,environ);
    if(err)fprintf(stderr,"TuxBridge: screenshot helper launch failed (%d)\n",err);
}
// A separate AppKit process keeps menu tracking and Core Audio callbacks
// independent of clipboard traffic, screenshot selection and authorization.
static pid_t menuPID;
static void txEnsureMenu(int d) {
    static uint64_t next;
    if(menuPID>0)return;
    uint64_t now=txNow();
    if(now<next)return;
    next=now+10000000;
    struct stat st;
    if(fstatat(d,"tray-events",&st,AT_SYMLINK_NOFOLLOW) || !S_ISFIFO(st.st_mode))return;
    char *args[]={"/Library/Application Support/Apfelkern/TuxBridge","/Users/darwin","--menu",NULL};
    pid_t pid;
    if(!posix_spawn(&pid,args[0],NULL,NULL,args,environ))menuPID=pid;
}
// The accessory observes the same lifetime marker on a slower timer. Keep
// its parent alive to reap it even when the guest is still running.
static void txFinishMenu(void) {
    if(menuPID<=0)return;
    for(int i=0;i<40;++i) {
        pid_t state=waitpid(menuPID,NULL,WNOHANG);
        if(state>0 || (state<0 && errno!=EINTR))break;
        // A modal menu can stall the AppKit timer. Signal only our own
        // unexited child, after allowing a normal shutdown for 1.5 seconds.
        if(i==30 && state==0)kill(menuPID,SIGTERM);
        usleep(50000);
    }
    menuPID=0;
}
static void finishCaptures(void){
    // No retries, including after a permission request or cancellation.
    pid_t pid;
    while((pid=waitpid(-1,NULL,WNOHANG))>0)if(pid==menuPID)menuPID=0;
}
static BOOL transfer(int fd,void *data,size_t len,BOOL sending){
    char *p=data;
    while(len){
        ssize_t n=sending?write(fd,p,len):read(fd,p,len);
        if(n<0 && errno==EINTR)continue;
        if(n<=0)return NO;
        p+=n;len-=n;
    }
    return YES;
}
#include "../portal/mac/ClipboardImage.h"
static NSArray<NSURL*> *fileURLs(NSData *bytes){
    NSString *list=[[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
    if(!list.length)return nil;
    NSMutableArray *result=[NSMutableArray array];
    for(NSString *line in [list componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]){
        if(!line.length)continue;
        NSURL *file=[NSURL URLWithString:line];
        if(!file.isFileURL || file.host.length || file.query || file.fragment || file.user || file.password ||
           ![file.path hasPrefix:@"/"] || [file.path.pathComponents containsObject:@".."] || result.count>=4096)return nil;
        [result addObject:file];
    }
    return result.count?result:nil;
}
static BOOL setBoard(NSPasteboard *board,NSData *const parts[TXCount],NSInteger expected) {
    NSArray *items=nil;
    if(parts[TXURLs].length)items=fileURLs(parts[TXURLs]);
    else {
        NSPasteboardItem *item=[NSPasteboardItem new];
        if(parts[TXText].length){
            NSString *s=[[NSString alloc] initWithData:parts[TXText] encoding:NSUTF8StringEncoding];
            if(!s || ![item setString:s forType:NSPasteboardTypeString])return NO;
        }
        if(parts[TXHTML].length)[item setData:parts[TXHTML] forType:NSPasteboardTypeHTML];
        if(parts[TXRTF].length)[item setData:parts[TXRTF] forType:NSPasteboardTypeRTF];
        if(parts[TXPNG].length){
            NSData *tiff=imageData(parts[TXPNG],NO);
            if(!tiff)return NO;
            [item setData:parts[TXPNG] forType:NSPasteboardTypePNG];
            [item setData:tiff forType:NSPasteboardTypeTIFF];
        }
        if(item.types.count)items=@[item];
    }
    if(!items.count || board.changeCount!=expected)return NO;
    [board clearContents];
    return [board writeObjects:items];
}
static BOOL receive(int d,NSPasteboard *board,uint64_t *last,NSInteger expected){
    if(renameat(d,"to-guest",d,".read-guest"))return NO;
    int fd=openat(d,".read-guest",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    unlinkat(d,".read-guest",0);
    if(fd<0)return NO;
    struct stat st;
    TXHeader h;
    BOOL ok=!fstat(fd,&st) && S_ISREG(st.st_mode) && transfer(fd,&h,sizeof h,NO) &&
            txValid(&h,st.st_size) && h.micros>*last;
    NSData *parts[TXCount]={nil};
    for(int i=0;ok && i<TXCount;i++){
        if(!h.sizes[i])continue;
        NSMutableData *value=[NSMutableData dataWithLength:h.sizes[i]];
        ok=value && transfer(fd,value.mutableBytes,h.sizes[i],NO);
        parts[i]=value;
    }
    close(fd);
    if(!ok || !setBoard(board,parts,expected))return NO;
    *last=h.micros;
    return YES;
}
// Apple can increment changeCount when it clears the board and finish
// declaring the image a moment later, without incrementing it again.
// Retry only that incomplete publication, with the original timestamp.
static BOOL publishPending(int d,NSPasteboard *board,NSInteger expected,uint64_t stamp,unsigned *remaining){
    unsigned retry=*remaining ? *remaining-1 : 0;
    *remaining=0;
    if(board.changeCount!=expected)return NO;
    NSArray *types=board.types;
    if(!types.count){*remaining=retry;return NO;}
    if([types containsObject:@"org.nspasteboard.ConcealedType"] ||
       [types containsObject:@"org.nspasteboard.TransientType"] ||
       [types containsObject:@"org.nspasteboard.AutoGeneratedType"])return NO;
    NSData *parts[TXCount]={nil};
    if([types containsObject:NSPasteboardTypeFileURL] || [types containsObject:NSFilenamesPboardType]){
        NSArray *files=[board readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
        if(!files.count || files.count>4096)return NO;
        NSMutableString *list=[NSMutableString string];
        for(NSURL *url in files){
            NSURL *file=url.filePathURL;
            if(!file.isFileURL || !file.path.length)return NO;
            [list appendFormat:@"%@\r\n",[NSURL fileURLWithPath:file.path].absoluteString];
            if(list.length>txLimit(TXURLs))return NO;
        }
        parts[TXURLs]=[list dataUsingEncoding:NSUTF8StringEncoding];
    }else{
        if([types containsObject:NSPasteboardTypeString])
            parts[TXText]=[[board stringForType:NSPasteboardTypeString] dataUsingEncoding:NSUTF8StringEncoding];
        if([types containsObject:NSPasteboardTypeHTML])parts[TXHTML]=[board dataForType:NSPasteboardTypeHTML];
        if([types containsObject:NSPasteboardTypeRTF])parts[TXRTF]=[board dataForType:NSPasteboardTypeRTF];
        if([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF]){
            NSData *img=[board dataForType:NSPasteboardTypePNG] ?: [board dataForType:NSPasteboardTypeTIFF];
            if(!img.length){*remaining=retry;return NO;}
            parts[TXPNG]=imageData(img,YES);
        }
    }
    TXHeader h={.magic=TXMagic,.micros=stamp};
    uint64_t total=sizeof h;
    for(int i=0;i<TXCount;i++){
        if(parts[i].length>txLimit(i))return NO;
        h.sizes[i]=(uint32_t)parts[i].length;total+=h.sizes[i];
    }
    if(!txValid(&h,total) || board.changeCount!=expected)return NO;
    unlinkat(d,".write-host",0);
    int fd=openat(d,".write-host",O_WRONLY|O_NOFOLLOW|O_CLOEXEC|O_CREAT|O_EXCL,0600);
    if(fd<0)return NO;
    BOOL ok=transfer(fd,&h,sizeof h,YES);
    for(int i=0;ok && i<TXCount;i++)if(h.sizes[i])ok=transfer(fd,(void*)parts[i].bytes,h.sizes[i],YES);
    if(close(fd) || !ok || board.changeCount!=expected || renameat(d,".write-host",d,"to-host")){
        unlinkat(d,".write-host",0);return NO;
    }
    return YES;
}
#include "Cursor.inc"
#include "Sound.inc"
#include "Playback.inc"
#include "Tray.inc"
int main(int argc,char **argv) {
    @autoreleasepool {
        BOOL menu=argc==3 && !strcmp(argv[2],"--menu");
        if((argc!=2 && !menu) || strcmp(argv[1],"/Users/darwin") || getuid()!=501 || geteuid()!=501)return 64;
        int d=open("/Users/darwin/Library/Caches/Apfelkern/TuxBridge",O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW);
        if(d<0)return 65;
        if(menu){
            txWatchOutput(d);
            txStartPlayback(d);
            return trayMain(d);
        }
        txEnsureMenu(d);
        preferStandaloneAuthorization();
        preferDirectCaptureDelivery();
        int fifo=openat(d,"capture",O_RDWR|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
        struct stat st;
        if(fifo<0 || fstat(fifo,&st) || !S_ISFIFO(st.st_mode)){
            fprintf(stderr,"TuxBridge: capture channel unavailable (%d)\n",errno);
            if(fifo>=0)close(fifo);
            fifo=-1;
        }
        TXCursorBridge cursor=txOpenCursor(d);
        BOOL cursorEnabled=cursor.fd>=0;
        uint64_t retryCursor=0;
        NSPasteboard *board=nil;
        NSInteger seen=-1;
        unsigned pending=0;
        uint64_t last=0;
        struct pollfd pollers[2]={{.fd=fifo,.events=POLLIN},{.fd=-1}};
        for(;;)@autoreleasepool {
            // WindowServer can temporarily reject background cursor control
            // during login. Retry only if a panel opted in at startup.
            if(cursorEnabled && cursor.fd<0){
                if(!retryCursor)retryCursor=txNow()+1000000;
                else if(txNow()>=retryCursor){
                    cursor=txOpenCursor(d);
                    retryCursor=0;
                }
            }
            // Preserve clipboard polling cadence while sampling cursor shape.
            int slices=cursor.fd>=0 ? 4 : 1;
            int ready=0;
            for(int i=0;i<slices;++i){
                txUpdateCursor(&cursor);
                pollers[1].fd=cursor.fd;
                ready=poll(pollers,cursor.fd>=0 ? 2 : 1,65/slices);
                if(ready!=0)break;
            }
            if(ready>0 && cursor.fd>=0 && (pollers[1].revents&(POLLERR|POLLHUP|POLLNVAL)))
                txEndCursor(&cursor);
            if(ready>0 && (pollers[0].revents&POLLIN)){
                char key[2];
                for(int i=0;i<8 && read(fifo,key,2)==2;i++)capture(key);
            }
            if(fstatat(d,"active",&st,AT_SYMLINK_NOFOLLOW))break;
            finishCaptures();
            txEnsureMenu(d);
            if(fstatat(d,"share",&st,AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)){
                board=nil;seen=-1;last=0;pending=0;continue;
            }
            @try {
                if(!board){board=NSPasteboard.generalPasteboard;seen=board.changeCount;}
                if(!board)continue;
                NSInteger count=board.changeCount;
                if(count!=seen){
                    seen=count;last=txNow();pending=16;
                }
                if(pending)publishPending(d,board,seen,last,&pending);
                if(receive(d,board,&last,seen)){seen=board.changeCount;pending=0;}
            } @catch(NSException *exception) {
                (void)exception;board=nil;pending=0;usleep(100000);
            }
        }
        txEndCursor(&cursor);
        if(fifo>=0)close(fifo);
        txFinishMenu();
        close(d);
    }
    return 0;
}

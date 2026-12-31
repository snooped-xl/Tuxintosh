// SPDX-License-Identifier: GPL-3.0-or-later
// The named foreground permission request belongs to this user application.
// Only Apple's command reads pixels. Never change TCC or initiate a replay
// when the user returns from Settings.
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreServices/CoreServices.h>
#include <errno.h>
#include <libproc.h>
#include <spawn.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;

static BOOL fromBridge(void) {
    char parent[PROC_PIDPATHINFO_MAXSIZE]={0};
    pid_t pid=getppid();
    return pid>1 && proc_pidpath(pid,parent,sizeof(parent))>0 &&
        !strcmp(parent,"/Library/Application Support/Apfelkern/TuxBridge");
}
// posix_spawn preserves the caller relationship needed by fromBridge().
// Register this actual bundle with LaunchServices, then finish AppKit startup
// as a background accessory before any request. Do not create a window or
// change the foreground application just to capture.
static void registerApplication(void) {
    NSURL *url=NSBundle.mainBundle.bundleURL;
    OSStatus status=LSRegisterURL((__bridge CFURLRef)url,false);
    if(status!=noErr)fprintf(stderr,"Tuxintosh Screenshot: registration failed (%d)\n",(int)status);
    NSApplication *app=NSApplication.sharedApplication;
    [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [app finishLaunching];
}
static void serviceEvents(void) {
    NSEvent *event=[NSApp nextEventMatchingMask:NSEventMaskAny
        untilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]
        inMode:NSDefaultRunLoopMode dequeue:YES];
    if(event)[NSApp sendEvent:event];
}
static int runAppleTool(const char *mode) {
    // Wait for the CLI so this application remains alive for ordinary
    // responsible-parent attribution, also while selecting a rectangle.
    char *const args[]={"/usr/sbin/screencapture",(char*)mode,NULL};
    pid_t child;
    int err=posix_spawn(&child,args[0],NULL,NULL,args,environ);
    if(err)return 71;
    int status;
    // Keep the main queue, WindowServer and XPC responsive during long
    // selections and recordings. Reap only the command we started.
    for(;;)@autoreleasepool {
        pid_t result=waitpid(child,&status,WNOHANG);
        if(result==child)break;
        if(result<0 && errno!=EINTR)return 71;
        serviceEvents();
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}
int main(int argc,char **argv) {
    @autoreleasepool {
        if(getuid()!=501 || geteuid()!=501)return 77;
        BOOL toolbar=argc==2 && !strcmp(argv[1],"-uUpi");
        BOOL command=toolbar || (argc==2 && (!strcmp(argv[1],"-c") || !strcmp(argv[1],"-ic") ||
                                            !strcmp(argv[1],"-up") || !strcmp(argv[1],"-upi")));
        if(argc>1 && (!command || !fromBridge()))return 64;
        NSString *bid=NSBundle.mainBundle.bundleIdentifier;
        if([bid isEqualToString:@"com.apple.screenshot.launcher"]) {
            // Official Screenshot.app redirected here because SystemUIServer is absent:
            // re-launch via Tuxintosh Screenshot.app so TCC attributes capture cleanly.
            char *const openArgs[]={"/usr/bin/open","-a","/Applications/Tuxintosh Screenshot.app",NULL};
            pid_t child;
            if(posix_spawn(&child,openArgs[0],NULL,NULL,openArgs,environ)==0) {
                int st=0;
                waitpid(child,&st,0);
                return 0;
            }
            return runAppleTool("-uUpi");
        }
        if(![bid isEqualToString:@"org.tuxintosh.Screenshot"])return 78;
        registerApplication();
        // Apple owns the toolbar and checks permission when the user
        // chooses Capture or Record. Showing controls is always available,
        // both for Shift-Command-5 and when opening Screenshot directly.
        if(toolbar || !command)return runAppleTool("-uUpi");
        BOOL allowed=CGPreflightScreenCaptureAccess();
        if(!allowed){
            // CGRequestScreenCaptureAccess() displays macOS's single native
            // Screen Recording prompt (with Open System Settings). Do not
            // stack a second duplicate NSAlert window on top of it, and
            // never capture the permission UI on the same shortcut press.
            allowed=CGRequestScreenCaptureAccess();
            return allowed ? 0 : 77;
        }
        return runAppleTool(argv[1]);
    }
}

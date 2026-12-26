// SPDX-License-Identifier: GPL-3.0-or-later
// On this Intel desktop a completed selection can leave Spotlight's results
// bound to the previous search. Its next queries succeed but Return opens the
// old selection. Retire only an already-hidden search UI after an apparent
// handoff. The user's apps, metadata service and indexes stay alive.
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <libproc.h>
#include <signal.h>
#include <unistd.h>
#include <time.h>

static dispatch_queue_t lifecycle;
static pid_t tracking;
static CGWindowID original;
static BOOL observed;
static uint64_t deadline,hidden;
static BOOL valid(pid_t pid){
    char name[PROC_PIDPATHINFO_MAXSIZE]={0};
    return pid>1 && pid!=getpid() && geteuid()==501 &&
        proc_pidpath(pid,name,sizeof name)>0 &&
        !strcmp(name,"/System/Library/CoreServices/Spotlight.app/Contents/MacOS/Spotlight");
}
// Only public window geometry and IDs are used. No screenshots, window
// titles, typed text, pasteboard or accessibility access.
static BOOL inspect(pid_t pid,BOOL *visible,BOOL *expanded,CGWindowID *front){
    NSArray *info=CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly|kCGWindowListExcludeDesktopElements,kCGNullWindowID));
    if(!info.count)return NO;
    *visible=*expanded=NO;*front=0;
    for(NSDictionary *win in info){
        if([win[(id)kCGWindowAlpha] doubleValue]<.05)continue;
        CGRect r;
        if(!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)win[(id)kCGWindowBounds],&r))continue;
        if(r.size.width<40||r.size.height<35)continue;
        NSInteger layer=[win[(id)kCGWindowLayer] integerValue];
        if([win[(id)kCGWindowOwnerPID] intValue]==pid){
            *visible=YES;
            if(layer>=3 && r.size.width>=400 && r.size.height>=120)*expanded=YES;
        }else if(!*front && layer==0 && r.size.width>=110 && r.size.height>=60)
            *front=[win[(id)kCGWindowNumber] unsignedIntValue];
    }
    return YES;
}
static void restartAfterExit(pid_t pid){
    // A normal termination request only. Never escalate if the guest won't quit.
    if(!valid(pid)||kill(pid,SIGTERM))return;
    for(unsigned i=0;i<32&&valid(pid);i++)usleep(50000);
    if(valid(pid))return;
    NSTask *t=[NSTask new];
    t.executableURL=[NSURL fileURLWithPath:@"/bin/launchctl"];
    t.arguments=@[@"kickstart",@"gui/501/com.apple.Spotlight"];
    t.standardInput=NSFileHandle.fileHandleWithNullDevice;
    t.standardOutput=NSFileHandle.fileHandleWithNullDevice;
    t.standardError=NSFileHandle.fileHandleWithNullDevice;
    [t launchAndReturnError:nil];
}
static void sample(void){
    @autoreleasepool{
        pid_t pid=tracking;uint64_t now=clock_gettime_nsec_np(CLOCK_MONOTONIC);
        BOOL visible,expanded;CGWindowID front;
        if(now>deadline||!valid(pid)||!inspect(pid,&visible,&expanded,&front)){tracking=0;return;}
        if(visible){
            if(hidden){tracking=0;return;}
            if(expanded&&!observed){observed=YES;original=front;}
        }else if(!observed){tracking=0;return;}
        else{
            if(!hidden)hidden=now;
            if(now-hidden>2900*NSEC_PER_MSEC){tracking=0;return;}
            if(front&&front!=original&&now-hidden>=440*NSEC_PER_MSEC){
                tracking=0;
                if(inspect(pid,&visible,&expanded,&front)&&!visible&&front&&front!=original)
                    restartAfterExit(pid);
                return;
            }
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,240*NSEC_PER_MSEC),lifecycle,^{sample();});
    }
}
void ObserveSearchPanel(pid_t pid){
    if(pid<=1)return;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        if(![NSUserDefaults.standardUserDefaults boolForKey:@"TuxKeepSpotlightAlive"])
            lifecycle=dispatch_queue_create("org.tuxintosh.panel-lifecycle",DISPATCH_QUEUE_SERIAL);
    });
    if(!lifecycle)return;
    dispatch_async(lifecycle,^{
        deadline=clock_gettime_nsec_np(CLOCK_MONOTONIC)+55*NSEC_PER_SEC;
        if(tracking==pid&&!hidden)return;
        BOOL start=tracking==0;
        tracking=pid;observed=NO;original=0;hidden=0;
        if(start)sample();
    });
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Only focused key-window edit, menu and spontaneous focused selection events
// access the pasteboard. All FIFO transfers run on background workers, never on
// AppKit's run loop.
#include "../ClipboardWire.h"
#include "ClipboardImage.h"
_Static_assert(sizeof(ClipPacket)==4096,"clipboard wire");
static BOOL terminal;
static int clipRead=-1;
static unsigned clipTarget;
static double clipExpiry;
static unsigned activeCopySurface;
static NSInteger activeCopyRevision;
static double activeCopyGraceUntil;
@interface TuxClipJob : NSObject
@property(atomic) BOOL cancelled;
@property(nonatomic,weak) NSWindow *owner;
@property(nonatomic) unsigned surface,token,kind;
@property(nonatomic) int fd;
@property(nonatomic) BOOL menu,paste,resigned,requested;
@property(nonatomic) NSInteger revision;
@property(nonatomic) unsigned menuKind;
@property(nonatomic,strong) NSMutableData *buffer;
@property(nonatomic) uint32_t total;
@property(nonatomic,strong) NSData *completed;
@end
@implementation TuxClipJob
@end
static TuxClipJob *currentClip;
static dispatch_source_t clipOutSource;
static int clipOutFd=-1;
static unsigned spontSurface,spontKind;
static uint32_t spontTotal;
static NSMutableData *spontData;
static void applyCopy(NSData *bytes,unsigned kind);
static void answerMenu(TuxClipJob *job);

static dispatch_queue_t clipQueue(void){
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once,^{queue=dispatch_queue_create("org.tuxintosh.clipboard",DISPATCH_QUEUE_SERIAL);});
    return queue;
}

static int clipboardPipe(const char *file,int mode){
    char path[PATH_MAX];
    int n=snprintf(path,sizeof path,"%s/input/%s",root.fileSystemRepresentation,file);
    if(n<0 || n>=(int)sizeof path)return -1;
    int fd=open(path,mode|O_NONBLOCK|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    struct stat st;
    if(fstat(fd,&st)!=0 || !S_ISFIFO(st.st_mode)){close(fd);return -1;}
    return fd;
}

static void endCopy(void){
    TuxClipJob *job=currentClip;
    if(!job)return;
    NSData *completed;
    @synchronized(job){
        job.cancelled=YES;
        completed=job.completed;
        job.completed=nil;
    }
    if(job.menu)input(job.surface,"revoke %u",job.token);
    currentClip=nil;clipRead=-1;clipTarget=0;
    // A window switch can beat the main-queue completion callback. Commit
    // only a complete item received before cancellation, once, and never
    // replace an item copied more recently by a different application.
    if(completed.length && [NSDate timeIntervalSinceReferenceDate]<=clipExpiry &&
       job.revision==NSPasteboard.generalPasteboard.changeCount)applyCopy(completed,job.kind);
}

// Allow an already-in-flight explicit copy (e.g. Cmd+C followed immediately
// by Cmd+Tab) up to 1.5 seconds to finish draining its FIFO before cancelling.
// Always revoke paste/menu offers immediately on focus loss.
static void resignCopy(unsigned surface){
    double now=[NSDate timeIntervalSinceReferenceDate];
    if(activeCopySurface==surface){
        activeCopyRevision=NSPasteboard.generalPasteboard.changeCount;
        activeCopyGraceUntil=now+1.5;
    }
    TuxClipJob *job=currentClip;
    if(!job || (surface && job.surface!=surface))return;
    if(job.menu || job.paste){endCopy();return;}
    job.resigned=YES;
    if(clipExpiry>now+1.5)clipExpiry=now+1.5;
}

static void stopClipOutReader(void){
    if(clipOutSource){
        dispatch_source_cancel(clipOutSource);
        clipOutSource=nil;
    }
    clipOutFd=-1;
}

static void handleClipOutPacket(const ClipPacket *packet){
    // Explicit gesture (Cmd+C / Ctrl+C / right-click menu).
    if(packet->token!=ClipSpontaneousToken){
        TuxClipJob *job=currentClip;
        if(!job || job.cancelled || packet->token!=job.token || packet->surface!=job.surface)return;
        if(!packet->length && !job.total && job.menu && job.menuKind && !job.requested){
            job.requested=YES;
            dispatch_async(dispatch_get_main_queue(),^{answerMenu(job);});
            return;
        }
        ClipFragment f;
        if(!clipDecode(packet,&f) || f.offset!=job.buffer.length){
            job.buffer=[NSMutableData data];job.total=0;return;
        }
        if(!job.total){job.total=f.total;job.kind=f.kind;}
        if(job.total!=f.total || job.kind!=f.kind){
            job.buffer=[NSMutableData data];job.total=0;return;
        }
        [job.buffer appendBytes:f.data length:f.count];
        if(job.buffer.length==job.total){
            NSData *finished=[job.buffer copy];
            @synchronized(job){if(!job.cancelled)job.completed=finished;}
            dispatch_async(dispatch_get_main_queue(),^{
                if(currentClip==job)endCopy();
            });
        }
        return;
    }
    // Spontaneous focused selection (e.g. in-app Copy button / Ctrl+B).
    ClipFragment f;
    if(!clipDecode(packet,&f)){spontData=nil;spontTotal=0;return;}
    if(!f.offset){
        spontSurface=packet->surface;
        spontKind=f.kind;
        spontTotal=f.total;
        spontData=[NSMutableData dataWithCapacity:MIN(f.total,262144u)];
    }
    if(!spontData || spontSurface!=packet->surface || spontKind!=f.kind ||
       spontTotal!=f.total || spontData.length!=f.offset){
        spontData=nil;spontTotal=0;return;
    }
    [spontData appendBytes:f.data length:f.count];
    if(spontData.length==spontTotal){
        NSData *finished=[spontData copy];
        unsigned surf=spontSurface,kind=spontKind;
        spontData=nil;spontTotal=0;
        dispatch_async(dispatch_get_main_queue(),^{
            double now=[NSDate timeIntervalSinceReferenceDate];
            BOOL focused=(NSApp.active && activeCopySurface==surf && NSApp.keyWindow!=nil);
            BOOL graced=(!focused && activeCopySurface==surf && now<=activeCopyGraceUntil &&
                         activeCopyRevision==NSPasteboard.generalPasteboard.changeCount);
            if(focused || graced)applyCopy(finished,kind);
        });
    }
}

static BOOL ensureClipOutReader(void){
    if(clipOutSource && clipOutFd>=0){
        struct stat cur,pathSt;
        char path[PATH_MAX];
        int n=snprintf(path,sizeof path,"%s/input/clip-out",root.fileSystemRepresentation);
        if(n>0 && n<(int)sizeof path && !fstat(clipOutFd,&cur) && !lstat(path,&pathSt) &&
           S_ISFIFO(pathSt.st_mode) && cur.st_dev==pathSt.st_dev && cur.st_ino==pathSt.st_ino)
            return YES;
        stopClipOutReader();
    }
    // Open O_RDWR on our own side so EOF never spins when no writer is open,
    // while still acting as a live reader for compositor openat(O_WRONLY|O_NONBLOCK).
    int fd=clipboardPipe("clip-out",O_RDWR);
    if(fd<0)return NO;
    clipOutFd=fd;
    dispatch_source_t src=dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,fd,0,clipQueue());
    if(!src){close(fd);clipOutFd=-1;return NO;}
    dispatch_source_set_cancel_handler(src,^{close(fd);});
    dispatch_source_set_event_handler(src,^{
        for(int i=0;i<64;++i){
            ClipPacket packet;
            ssize_t n=read(fd,&packet,sizeof packet);
            if(n<0 && errno==EINTR)continue;
            if(n!=sizeof packet)break;
            handleClipOutPacket(&packet);
        }
    });
    clipOutSource=src;
    dispatch_resume(src);
    return YES;
}

static void pollCopy(unsigned active){
    static double nextCheck;
    double now=[NSDate timeIntervalSinceReferenceDate];
    if(active){
        activeCopySurface=active;
        ensureClipOutReader();
    }
    if(clipRead<0)return;
    if(now>clipExpiry){endCopy();return;}
    if(currentClip.resigned){
        // Allow in-flight non-menu copy to complete during its brief grace window.
        if(currentClip.menu || currentClip.paste ||
           currentClip.revision!=NSPasteboard.generalPasteboard.changeCount)endCopy();
        return;
    }
    if(active!=clipTarget || currentClip.owner!=NSApp.keyWindow){
        resignCopy(clipTarget);
        return;
    }
    if(currentClip.menu && now>=nextCheck){
        nextCheck=now+0.1;
        if(currentClip.revision!=NSPasteboard.generalPasteboard.changeCount)endCopy();
    }
}

static TuxClipJob *newClip(unsigned surface,BOOL paste){
    endCopy();
    if(!surface || !NSApp.active || !NSApp.keyWindow)return nil;
    int fd=-1;
    if(paste){
        fd=clipboardPipe("clip-in",O_WRONLY);
        if(fd<0)return nil;
    }else{
        if(!ensureClipOutReader())return nil;
        fd=clipOutFd;
    }
    TuxClipJob *job=[TuxClipJob new];
    job.surface=surface;job.fd=fd;job.owner=NSApp.keyWindow;
    job.paste=paste;
    job.buffer=[NSMutableData data];
    job.revision=NSPasteboard.generalPasteboard.changeCount;
    job.token=1+arc4random_uniform(INT_MAX-1);
    clipRead=fd;clipTarget=surface;currentClip=job;
    clipExpiry=[NSDate timeIntervalSinceReferenceDate]+(paste?32:10);
    return job;
}

static BOOL stillFocused(TuxClipJob *job){
    return job==currentClip && !job.cancelled && NSApp.active &&
           job.owner.keyWindow && job.owner==NSApp.keyWindow &&
           [NSDate timeIntervalSinceReferenceDate]<=clipExpiry;
}

static void applyCopy(NSData *bytes,unsigned kind){
    NSPasteboard *board=NSPasteboard.generalPasteboard;
    if(kind==ClipPNG){
        if(!clipPNG(bytes.bytes,(uint32_t)bytes.length))return;
        NSData *tiff=imageData(bytes,NO);
        if(!tiff)return;
        NSPasteboardItem *item=[NSPasteboardItem new];
        [item setData:bytes forType:NSPasteboardTypePNG];
        [item setData:tiff forType:NSPasteboardTypeTIFF];
        [board clearContents];[board writeObjects:@[item]];
        return;
    }
    if(memchr(bytes.bytes,0,bytes.length))return;
    NSString *text=[[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
    if(!text.length)return;
    if(kind==ClipFiles){
        NSMutableArray<NSURL *> *urls=[NSMutableArray array];
        for(NSString *line in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]){
            if(!line.length)continue;
            NSURL *url=[NSURL URLWithString:line];
            if(urls.count>=4096 || !url.fileURL || !url.path.isAbsolutePath ||
               (url.host.length && ![url.host isEqualToString:@"localhost"]) ||
               url.user || url.password || url.port || url.query || url.fragment)return;
            [urls addObject:url];
        }
        if(urls.count){[board clearContents];[board writeObjects:urls];}
    }else{
        [board clearContents];[board setString:text forType:NSPasteboardTypeString];
    }
}
// Inspect only format names until the focused Linux client requests an offer.
static unsigned menuFormat(void){
    NSArray *types=NSPasteboard.generalPasteboard.types;
    if([types containsObject:@"org.nspasteboard.ConcealedType"] ||
       [types containsObject:@"org.nspasteboard.TransientType"] ||
       [types containsObject:@"org.nspasteboard.AutoGeneratedType"])return 0;
    if([types containsObject:NSPasteboardTypeFileURL])return ClipFiles;
    if([types containsObject:NSPasteboardTypePNG] || [types containsObject:NSPasteboardTypeTIFF])return ClipPNG;
    return [types containsObject:NSPasteboardTypeString]?ClipText:0;
}
static BOOL beginCopy(unsigned surface,BOOL menu){
    TuxClipJob *job=newClip(surface,NO);
    if(!job)return NO;
    if(menu){
        job.menu=YES;job.menuKind=menuFormat();
        input(surface,"menu %u %u",job.token,job.menuKind);
    }else input(surface,"copy %u",job.token);
    return YES;
}
static NSData *pasteData(unsigned *kind){
    NSPasteboard *board=NSPasteboard.generalPasteboard;
    if([board.types containsObject:NSPasteboardTypeFileURL]){
        NSArray *files=[board readObjectsForClasses:@[NSURL.class] options:@{NSPasteboardURLReadingFileURLsOnlyKey:@YES}];
        if(!files.count || files.count>4096)return nil;
        NSMutableData *list=[NSMutableData data];
        for(NSURL *file in files){
            if(!file.isFileURL || !file.path.isAbsolutePath)return nil;
            NSData *url=[file.filePathURL.absoluteString dataUsingEncoding:NSUTF8StringEncoding];
            if(!url.length || list.length+url.length+2>clipLimit(ClipFiles))return nil;
            [list appendData:url];[list appendBytes:"\r\n" length:2];
        }
        *kind=ClipFiles;return list;
    }
    if([board.types containsObject:NSPasteboardTypePNG] || [board.types containsObject:NSPasteboardTypeTIFF]){
        *kind=ClipPNG;
        NSData *image=imageData([board dataForType:NSPasteboardTypePNG] ?: [board dataForType:NSPasteboardTypeTIFF],YES);
        if(image.length>clipLimit(*kind) || !clipPNG(image.bytes,(uint32_t)image.length))return nil;
        return image;
    }
    *kind=ClipText;
    NSString *value=[board stringForType:NSPasteboardTypeString];
    if(!value.length || value.length>clipLimit(*kind))return nil;
    NSData *utf8=[value dataUsingEncoding:NSUTF8StringEncoding];
    return utf8.length && !memchr(utf8.bytes,0,utf8.length)?utf8:nil;
}
static BOOL sendPaste(TuxClipJob *job,NSData *data,int fd,unsigned kind){
    uint32_t offset=0;
    double start=[NSDate timeIntervalSinceReferenceDate];
    while(offset<data.length && !job.cancelled){
        ClipPacket p;
        uint32_t count=clipEncode(&p,job.surface,job.token,kind,data.bytes,(uint32_t)data.length,offset);
        if(!count)return NO;
        ssize_t n;
        @synchronized(job){
            if(job.cancelled)return NO;
            n=write(fd,&p,sizeof p);
        }
        if(n<0 && errno==EINTR)continue;
        if(n<0 && errno==EAGAIN){
            if([NSDate timeIntervalSinceReferenceDate]-start>30)return NO;
            usleep(500);continue;
        }
        if(n!=sizeof p)return NO;
        offset+=count;
    }
    return offset==data.length;
}
static void answerMenu(TuxClipJob *job){
    if(job!=currentClip)return;
    if(!stillFocused(job) || job.revision!=NSPasteboard.generalPasteboard.changeCount ||
       job.menuKind!=menuFormat()){endCopy();return;}
    unsigned kind=0;
    NSData *data=pasteData(&kind);
    if(!stillFocused(job) || job.revision!=NSPasteboard.generalPasteboard.changeCount ||
       !data.length || kind!=job.menuKind || data.length>clipLimit(kind)){
        if(job==currentClip)endCopy();
        return;
    }
    int fd=clipboardPipe("clip-in",O_WRONLY);
    if(fd<0){endCopy();return;}
    // The serial reader stays available for Copy while the menu is open.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0),^{
        BOOL sent=sendPaste(job,data,fd,kind);
        close(fd);
        dispatch_async(dispatch_get_main_queue(),^{
            if(job!=currentClip)return;
            if(sent && stillFocused(job) && job.revision==NSPasteboard.generalPasteboard.changeCount)
                input(job.surface,"deliver %u",job.token);
            else endCopy();
        });
    });
}
static BOOL pasteText(unsigned surface){
    endCopy();
    unsigned kind=0;
    NSData *data=pasteData(&kind);
    if(!data.length || data.length>clipLimit(kind))return NO;
    TuxClipJob *job=newClip(surface,YES);
    if(!job)return NO;
    job.kind=kind;
    dispatch_async(clipQueue(),^{
        @autoreleasepool{
            BOOL sent=sendPaste(job,data,job.fd,job.kind);
            close(job.fd);
            dispatch_async(dispatch_get_main_queue(),^{
                if(stillFocused(job)){
                    if(sent && job.revision==NSPasteboard.generalPasteboard.changeCount)
                        input(job.surface,"paste %u %d",job.token,terminal);
                    else NSBeep();
                }
                if(currentClip==job)endCopy();
            });
        }
    });
    return YES;
}

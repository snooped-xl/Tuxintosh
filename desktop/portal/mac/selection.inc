// SPDX-License-Identifier: GPL-3.0-or-later
// Called only from a user-invoked Edit action on the key window. No polling
// of NSPasteboard. AppKit reads one value at paste time. A short-lived timer
// waits for one response to Copy/Cut and expires on focus loss.
static BOOL terminal;
typedef struct {uint32_t surface,token,length;char text[4084];} ClipPacket;
_Static_assert(sizeof(ClipPacket)==4096,"clipboard wire");
static int clipRead=-1;
static unsigned clipToken,clipTarget;
static double clipExpiry;
static void endCopy(void){
    if(clipRead>=0)close(clipRead);
    clipRead=-1;clipTarget=clipToken=0;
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
static BOOL beginCopy(unsigned surface){
    endCopy();
    clipRead=clipboardPipe("clip-out",O_RDONLY);
    if(clipRead<0)return NO;
    clipToken=1+arc4random_uniform(INT_MAX-1);clipTarget=surface;
    clipExpiry=[NSDate timeIntervalSinceReferenceDate]+1.3;
    input(surface,"copy %u",clipToken);
    return YES;
}
static void pollCopy(unsigned active){
    if(clipRead<0)return;
    if(active!=clipTarget || [NSDate timeIntervalSinceReferenceDate]>clipExpiry){endCopy();return;}
    ClipPacket msg;
    if(read(clipRead,&msg,sizeof msg)!=sizeof msg)return;
    if(msg.token==clipToken && msg.surface==clipTarget && msg.length && msg.length<=sizeof msg.text){
        NSString *value=[[NSString alloc] initWithBytes:msg.text length:msg.length encoding:NSUTF8StringEncoding];
        if(value){
            NSPasteboard *board=NSPasteboard.generalPasteboard;
            [board clearContents];[board setString:value forType:NSPasteboardTypeString];
        }
    }
    endCopy();
}
static BOOL pasteText(unsigned surface){
    endCopy();
    int fd=clipboardPipe("clip-in",O_WRONLY);
    if(fd<0)return NO;
    NSString *value=[NSPasteboard.generalPasteboard stringForType:NSPasteboardTypeString];
    NSData *data=[value dataUsingEncoding:NSUTF8StringEncoding];
    ClipPacket msg={surface,1+arc4random_uniform(INT_MAX-1),0,{0}};
    BOOL ok=NO;
    if(data.length && data.length<=sizeof msg.text && !memchr(data.bytes,0,data.length)){
        msg.length=(uint32_t)data.length;
        memcpy(msg.text,data.bytes,msg.length);
        ok=write(fd,&msg,sizeof msg)==sizeof msg;
    }
    close(fd);
    if(ok)input(surface,"paste %u %d",msg.token,terminal);
    return ok;
}

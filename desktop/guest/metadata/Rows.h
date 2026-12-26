// SPDX-License-Identifier: GPL-3.0-or-later
// Keep stable per-session IDs only for the recent paths we actually returned.
// All queries, object IDs and result streams are serialized on the main queue.
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
#include "../spotlight/FeedRules.h"
enum { maxObjects=4096, maxColumns=768, maxResults=256, maxStreams=256 };
static NSMutableDictionary<NSNumber *,NSString *> *objects;
static NSMutableDictionary<NSString *,NSNumber *> *identifiers;
static NSMutableOrderedSet<NSNumber *> *order;
static uint64_t serial;
// The launcher's XDG sync precedes login. LaunchServices already advertises
// those app names to Spotlight. Cache only names, not paths or app data.
// Finder installs and XDG additions during this login can precede Spotlight's
// own application list, so supply their URLs through the metadata stream.
static NSSet<NSString *> *atLogin;
static void rememberApplications(void){
    DIR *apps=opendir("/Applications");if(!apps)return;
    NSMutableSet *names=[NSMutableSet set];
    struct dirent *entry;
    while(names.count<8192 && (entry=readdir(apps)))@autoreleasepool{
        if(entry->d_name[0]=='.')continue;
        NSString *name=[NSString stringWithUTF8String:entry->d_name];
        if([name.pathExtension.lowercaseString isEqual:@"app"])[names addObject:name];
    }
    closedir(apps);
    atLogin=names.copy;
}
static BOOL linuxOn(void){
    const char *file="/Users/darwin/Library/Caches/Apfelkern/LinuxSearch/enabled";
    int fd=open(file,O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);
    if(fd<0)return errno==ENOENT;
    char v[9];struct stat st;
    BOOL ok=!fstat(fd,&st)&&S_ISREG(st.st_mode)&&st.st_nlink==1&&st.st_uid==geteuid();
    ssize_t n=ok?read(fd,v,sizeof v):-1;close(fd);
    return n>0&&settingOn(v,(size_t)n);
}
static NSNumber *registerObject(NSString *path){
    NSNumber *oid=identifiers[path];
    if(!oid){
        if(order.count>=maxObjects){
            NSNumber *old=order.firstObject;
            [identifiers removeObjectForKey:objects[old]];
            [objects removeObjectForKey:old];[order removeObjectAtIndex:0];
        }
        oid=@(++serial);objects[oid]=path;identifiers[path]=oid;
    }else [order removeObject:oid];
    [order addObject:oid];
    return oid;
}
static BOOL attributesOK(NSArray *keys){
    if(![keys isKindOfClass:NSArray.class]||keys.count>maxColumns)return NO;
    for(id k in keys)if(![k isKindOfClass:NSString.class]||[k length]>256)return NO;
    return YES;
}
static BOOL pathAllowed(NSString *path,BOOL enabled){
    if(![path isKindOfClass:NSString.class]||path.length>=1024||!path.fileSystemRepresentation)return NO;
    if([path hasPrefix:@"/Volumes/Linux/"])
        return projectedPath(path.UTF8String,strlen(path.UTF8String))&&enabled;
    if(![path.stringByStandardizingPath isEqual:path])return NO;
    for(NSString *prefix in @[@"/Users/darwin/Documents/",@"/Users/darwin/Downloads/",@"/Users/darwin/Desktop/",@"/Applications/",@"/System/Applications/",@"/Users/darwin/Applications/"])
        if([path hasPrefix:prefix])return YES;
    return NO;
}
static NSArray *attributesFor(NSString *p,NSArray *keys,BOOL enabled){
    if(!pathAllowed(p,enabled))return nil;
    struct stat st;
    if(lstat(p.fileSystemRepresentation,&st)||(!S_ISREG(st.st_mode)&&!S_ISDIR(st.st_mode)))return nil;
    if(keys.count==1&&[keys.firstObject isEqual:@"kMDItemPath"])return @[p];
    BOOL dir=S_ISDIR(st.st_mode);
    NSString *name=p.lastPathComponent,*ext=name.pathExtension.lowercaseString;
    BOOL app=dir&&[ext isEqual:@"app"]&&![p hasPrefix:@"/Volumes/"];
    NSString *label=app?name.stringByDeletingPathExtension:name;
    UTType *type=app?UTTypeApplicationBundle:dir?UTTypeFolder:
        (ext.length?[UTType typeWithFilenameExtension:ext]:nil)?:UTTypeData;
    NSMutableArray *tree=[NSMutableArray arrayWithObject:type.identifier];
    for(UTType *parent in type.supertypes)[tree addObject:parent.identifier];
    NSDate *modified=[NSDate dateWithTimeIntervalSince1970:st.st_mtime];
    NSDate *created=st.st_birthtimespec.tv_sec>0?[NSDate dateWithTimeIntervalSince1970:st.st_birthtimespec.tv_sec]:modified;
    NSString *url=[NSURL fileURLWithPath:p isDirectory:dir].absoluteString;
    NSDictionary *metadata=@{@"kMDItemPath":p,@"kMDItemURL":url,@"kMDItemFSName":name,
        @"kMDItemFilename":name,@"kMDItemDisplayName":label,@"kMDItemTitle":label,
        @"kMDItemContentType":type.identifier,@"kMDItemContentTypeTree":tree,
        @"kMDItemFSSize":@(st.st_size),@"kMDItemFSInvisible":@NO,
        @"kMDItemFSCreationDate":created,@"kMDItemContentCreationDate":created,
        @"kMDItemFSContentChangeDate":modified,@"kMDItemContentModificationDate":modified,
        @"kMDItemKind":type.localizedDescription?:type.identifier,
        @"kMDQueryResultContentRelevance":@1.0};
    NSMutableArray *row=[NSMutableArray arrayWithCapacity:keys.count];
    for(NSString *key in keys)[row addObject:metadata[key]?:NSNull.null];
    return row;
}
static BOOL encoded(xpc_object_t msg,const char *key,id content){
    NSData *bytes=pack(content);
    if(!bytes.length||bytes.length>8*1024*1024)return NO;
    xpc_dictionary_set_data(msg,key,bytes.bytes,bytes.length);return YES;
}
static void fetchAttributes(xpc_object_t request,xpc_object_t reply){
    size_t size=0;
    const void *params=xpc_dictionary_get_data(request,"fetchParams",&size);
    NSArray *keys=unpack(params,size);
    const uint64_t *ids=xpc_dictionary_get_data(request,"oids",&size);
    if(!ids||size<16||size>8*(maxResults+1)||(size%8)||!attributesOK(keys))return;
    uint64_t head;memcpy(&head,ids,8);
    if((head>>16)!=0x10fec || (head&65535)!=(size/8-1))return;
    NSMutableArray *values=[NSMutableArray arrayWithObject:NSNull.null];
    BOOL enabled=linuxOn();
    for(size_t i=1;i<size/8;i++){
        uint64_t oid;memcpy(&oid,ids+i,8);
        [values addObject:attributesFor(objects[@(oid)],keys,enabled)?:NSNull.null];
    }
    BOOL ok=(!enabled||linuxOn())&&encoded(reply,"plistBytes",values);
    xpc_dictionary_set_int64(reply,"status",ok?0:EAGAIN);
}
static void results(xpc_connection_t peer,NSArray *attrs,xpc_object_t paths,BOOL panel,NSString *term){
    if(!paths||xpc_get_type(paths)!=XPC_TYPE_ARRAY)paths=nil;
    uint64_t oids[maxResults+2]={0};size_t count=0;
    NSMutableArray *values=[NSMutableArray arrayWithObject:NSNull.null];
    BOOL enabled=paths&&linuxOn();
    for(size_t i=0;paths&&count<(panel?32:maxResults)&&i<MIN(maxResults,xpc_array_get_count(paths));i++)@autoreleasepool{
        const char *str=xpc_array_get_string(paths,i);
        if(!str || strlen(str)>=1024)continue;
        NSString *p=[NSString stringWithUTF8String:str];
        // Keep keyword matches and live additions even in the native panel.
        if(panel && ![p hasPrefix:@"/Volumes/"] && [p.pathExtension.lowercaseString isEqual:@"app"] &&
           (![p.stringByDeletingLastPathComponent isEqual:@"/Applications"]||[atLogin containsObject:p.lastPathComponent]) &&
           [p.lastPathComponent.stringByDeletingPathExtension localizedCaseInsensitiveContainsString:term])continue;
        NSArray *row=attributesFor(p,attrs,enabled);
        if(!row)continue;
        [values addObject:row];oids[++count]=registerObject(p).unsignedLongLongValue;
    }
    xpc_object_t msg=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_string(msg,"message","queryResults");
    xpc_dictionary_set_int64(msg,"status",0);
    if(count&&((enabled&&!linuxOn())||!encoded(msg,"valueArray",values)))count=0;
    oids[0]=(1ULL<<32)|(0xaddULL<<16)|count;
    oids[count+1]=0xe01ULL<<16;
    xpc_dictionary_set_data(msg,"oidVector",count?oids:oids+1,count?8*(count+2):8);
    if(!count)encoded(msg,"valueArray",@[]);
    xpc_connection_send_message(peer,msg);
}

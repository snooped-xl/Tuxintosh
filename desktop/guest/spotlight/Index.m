// SPDX-License-Identifier: GPL-3.0-or-later
#import "Index.h"
#include <sys/stat.h>
#include <sys/event.h>
#include <sys/resource.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

// All Catalog calls are serialized by the agent. Keep descriptors, memory,
// outstanding writes and recovery work bounded independently of tree size.
enum { maxItems=40000,maxDirs=2048,maxDepth=14,batch=512,documentPrefix=4096,
       maxAppInfo=128*1024,trackDirs=192,trackDocuments=96,checkStride=128 };
enum { Leaf=1,Folder,Document,Application };
static const int dirFlags=O_RDONLY|O_NOFOLLOW|O_DIRECTORY|O_CLOEXEC;
static NSArray<NSString *> *roots(void) {
    static NSArray *list;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSString *h=NSHomeDirectory();
        list=@[@"/Applications",@"/System/Applications",[h stringByAppendingPathComponent:@"Applications"],
               [h stringByAppendingPathComponent:@"Desktop"],[h stringByAppendingPathComponent:@"Documents"],
               [h stringByAppendingPathComponent:@"Downloads"]];
    });
    return list;
}
static uint64_t now(void) {return clock_gettime_nsec_np(CLOCK_MONOTONIC)/1000000;}
static uint64_t stamp(const struct stat *st) {
    // Metadata only. Include inode and ctime to distinguish same-sized
    // replacements whose original modification time has been preserved.
    uint64_t value=st->st_ino^(uint64_t)st->st_dev;
    value=value*1099511628211ULL^st->st_size;
    value=value*1099511628211ULL^st->st_mtimespec.tv_sec;
    value=value*1099511628211ULL^st->st_mtimespec.tv_nsec;
    value=value*1099511628211ULL^st->st_ctimespec.tv_sec;
    return (value*1099511628211ULL^st->st_ctimespec.tv_nsec)|1;
}
static BOOL excluded(NSString *name) {
    static NSSet *skip;
    static dispatch_once_t once;
    dispatch_once(&once,^{skip=[NSSet setWithArray:@[@"node_modules",@"__pycache__",@"DerivedData",
        @"Library",@"SteamApps",@"steamapps",@"ShaderCache",@"shadercache",@"Pods",@"venv",
        @"Games",@"Vodka",@"vodka",@"Caches",@"Private",@"Keychains"]];});
    return !name.length || [name hasPrefix:@"."] || [name.lowercaseString hasSuffix:@".noindex"] ||
        [skip containsObject:name] || [name rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound;
}
static BOOL textName(NSString *name){
    static NSSet *ext;static NSArray *sensitive;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        ext=[NSSet setWithArray:@[@"txt",@"text",@"md",@"markdown",@"rst",@"org",@"tex",@"tsv",@"csv"]];
        sensitive=@[@"password",@"passphrase",@"recovery key",@"credential",@"private key",@"secret",@"mnemonic",@"token",@"seed phrase"];
    });
    if(![ext containsObject:name.pathExtension.lowercaseString])return NO;
    NSString *s=name.lowercaseString;
    for(NSString *term in sensitive)
        if([s containsString:term])return NO;
    return YES;
}
static BOOL blocked(int fd) {
    struct stat st;
    for(const char **p=(const char *[]) {".metadata_never_index",".metadata_never_index_unless_rootfs",NULL};*p;p++)
        if(!fstatat(fd,*p,&st,AT_SYMLINK_NOFOLLOW)||errno!=ENOENT)return YES;
    return NO;
}
static NSInteger anchor(NSString *path){
    NSUInteger i=0;
    for(NSString *base in roots()){
        if([path isEqual:base]||[path hasPrefix:[base stringByAppendingString:@"/"]])return i;
        i++;
    }
    return NSNotFound;
}
// Reopen a previously visited directory one component at a time. A renamed
// directory, new symlink or opt-out marker must not redirect a later read.
static int reopenDir(NSString *path,NSInteger root){
    NSString *base=roots()[root];
    int fd=open(base.fileSystemRepresentation,dirFlags);
    if(fd<0 || [base isEqual:path])return fd;
    for(NSString *part in [[path substringFromIndex:base.length+1] pathComponents]){
        if(excluded(part)||blocked(fd)||[part.pathExtension.lowercaseString isEqual:@"app"]){close(fd);errno=ENOENT;return -1;}
        int next=openat(fd,part.fileSystemRepresentation,dirFlags);
        int e=errno;close(fd);fd=next;
        if(fd<0){errno=e;return -1;}
    }
    return fd;
}
static CSCustomAttributeKey *versionKey(void){
    static CSCustomAttributeKey *key;
    static dispatch_once_t once;
    dispatch_once(&once,^{key=[[CSCustomAttributeKey alloc]initWithKeyName:@"org_tuxintosh_catalog_v3"
        searchable:NO searchableByDefault:NO unique:NO multiValued:NO];});
    return key;
}
static BOOL ordinary(const struct stat *s){
    return S_ISREG(s->st_mode)&&s->st_nlink==1&&s->st_uid==geteuid()&&
        (s->st_mode&S_IRUSR)&&!(s->st_mode&0111)&&s->st_size>0&&s->st_size<=8*1024*1024;
}
static NSString *prefixText(int fd,const struct stat *observed) {
    struct stat st;
    if(fd<0||fstat(fd,&st)||!ordinary(&st)||stamp(&st)!=stamp(observed))return nil;
    char data[documentPrefix];ssize_t n=pread(fd,data,sizeof(data),0);
    if(n<=0 || memchr(data,0,n)||fstat(fd,&st)||stamp(&st)!=stamp(observed))return nil;
    NSString *value=[[NSString alloc]initWithBytes:data length:n encoding:NSUTF8StringEncoding];
    // The last code point might straddle the prefix limit.
    if(!value && n==documentPrefix)for(int i=1;!value&&i<4;i++)
        value=[[NSString alloc]initWithBytes:data length:n-i encoding:NSUTF8StringEncoding];
    return value;
}
static int appInfo(int parent,const char *name,struct stat *info){
    int app=openat(parent,name,dirFlags);if(app<0)return -1;
    int contents=openat(app,"Contents",dirFlags);close(app);if(contents<0)return -1;
    int fd=openat(contents,"Info.plist",O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW);close(contents);
    if(fd<0)return -1;
    if(fstat(fd,info)||!S_ISREG(info->st_mode)||info->st_nlink!=1||info->st_size<=0||info->st_size>maxAppInfo){close(fd);return -1;}
    return fd;
}
static BOOL enrichApp(int fd,const struct stat *info,CSSearchableItemAttributeSet *attributes,
                      NSMutableDictionary *aliases,NSString *path){
    if(fd<0)return NO;
    NSMutableData *data=[NSMutableData dataWithLength:(NSUInteger)info->st_size];
    if(pread(fd,data.mutableBytes,data.length,0)!=(ssize_t)data.length)return NO;
    id d=[NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nil error:nil];
    if(![d isKindOfClass:NSDictionary.class]||![d[@"TuxintoshApplication"] isEqual:@YES]||
       ![d[@"CFBundleIdentifier"] isKindOfClass:NSString.class]||![d[@"CFBundleIdentifier"] hasPrefix:@"org.apfelkern.portal."]||
       ![d[@"CFBundleExecutable"] isEqual:@"SurfaceHost"]||![d[@"ApfelkernAppID"] isKindOfClass:NSString.class]||
       ![d[@"TuxintoshSearchTerms"] isKindOfClass:NSArray.class])return NO;

    NSMutableOrderedSet *words=[NSMutableOrderedSet orderedSetWithArray:attributes.keywords?:@[]];
    NSMutableOrderedSet *extra=[NSMutableOrderedSet orderedSet];
    NSUInteger inspected=0;
    for(id term in d[@"TuxintoshSearchTerms"]){
        if(++inspected>32)break;
        if(![term isKindOfClass:NSString.class]||![term length]||[term lengthOfBytesUsingEncoding:NSUTF8StringEncoding]>128||
           [term rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound)continue;
        [words addObject:term];[extra addObject:term];
    }
    if(extra.count)aliases[path]=[extra.array componentsJoinedByString:@" "];
    attributes.keywords=words.array;attributes.alternateNames=extra.array;
    attributes.textContent=[words.array componentsJoinedByString:@" "];
    return YES;
}
static BOOL publish(NSArray *items,BOOL add){
    for(NSUInteger i=0;i<items.count;i+=batch)@autoreleasepool{
        NSArray *chunk=[items subarrayWithRange:NSMakeRange(i,MIN(batch,items.count-i))];
        if(!ChangeItems(chunk,add))return NO;
    }
    return YES;
}

#include "Foreground.inc"
@implementation Catalog {
    NSMutableDictionary *_aliases;
    NSMutableDictionary<NSString *,NSNumber *> *_rows,*_dirs,*_wrappers;
    NSMutableDictionary<NSString *,NSSet<NSString *> *> *_children;
    NSMutableDictionary<NSString *,NSNumber *> *_watches;
    NSMutableDictionary<NSNumber *,NSString *> *_paths;
    NSMutableSet<NSString *> *_dirty,*_edits,*_pendingRemoval,*_polled;
    NSMutableArray *_items;
    NSArray<NSString *> *_round;
    NSUInteger _next,_added,_entries,_watchLimit,_fileWatchCount;
    int _queue;
    uint64_t _pollDeadline,_sweepDeadline;
    BOOL _failed,_capped,_republish,_full,_retry;
}
- (instancetype)init{
    if((self=[super init])){
        _queue=-1;_watchLimit=trackDirs+trackDocuments;
        struct rlimit limit;
        if(!getrlimit(RLIMIT_NOFILE,&limit)&&limit.rlim_cur<_watchLimit+96)
            _watchLimit=limit.rlim_cur>96?(NSUInteger)(limit.rlim_cur-96):0;
    }
    return self;
}
- (void)closeWatchers {
    if(_queue>=0)close(_queue);
    _queue=-1;
    for(NSNumber *fd in _paths)close(fd.intValue);
    _watches=nil;_paths=nil;_fileWatchCount=0;
}
- (void)dealloc {[self closeWatchers];}
+ (BOOL)canOpen:(NSString *)path {
    if(![path isKindOfClass:NSString.class]||path.length>=PATH_MAX||![path.stringByStandardizingPath isEqual:path])return NO;
    NSInteger root=anchor(path);
    if(root==NSNotFound||[path isEqual:roots()[root]])return NO;
    NSString *name=path.lastPathComponent;
    if(excluded(name))return NO;
    int parent=reopenDir(path.stringByDeletingLastPathComponent,root);if(parent<0)return NO;
    struct stat st;
    BOOL ok=!blocked(parent)&&!fstatat(parent,name.fileSystemRepresentation,&st,AT_SYMLINK_NOFOLLOW)&&
        (S_ISDIR(st.st_mode)||S_ISREG(st.st_mode));
    if(ok&&root<3)ok=S_ISDIR(st.st_mode)&&[name.pathExtension.lowercaseString isEqual:@"app"];
    close(parent);return ok;
}
- (NSMutableDictionary *)loadPaths:(NSString *)predicate before:(dispatch_time_t)deadline {
    dispatch_semaphore_t sem=dispatch_semaphore_create(0);
    __block BOOL ok=NO;
    NSMutableDictionary *known=[NSMutableDictionary dictionary];
    CSSearchQueryContext *ctx=[CSSearchQueryContext new];
    ctx.fetchAttributes=@[versionKey().keyName];
    CSSearchQuery *q=[[CSSearchQuery alloc]initWithQueryString:predicate queryContext:ctx];
    if(!q)return nil;
    q.foundItemsHandler=^(NSArray<CSSearchableItem *> *items){
        for(CSSearchableItem *item in items) {
            if(![item.domainIdentifier isEqual:MacDomain]||!item.uniqueIdentifier.length||known.count>=2*maxItems)continue;
            id ver=[item.attributeSet valueForCustomKey:versionKey()];
            known[item.uniqueIdentifier]=[ver isKindOfClass:NSNumber.class]?ver:@0;
        }
    };
    q.completionHandler=^(NSError *err){ok=!err;dispatch_semaphore_signal(sem);};
    [q start];
    if(dispatch_semaphore_wait(sem,deadline)){[q cancel];return nil;}
    return ok?known:nil;
}
- (NSMutableDictionary *)storedPaths {
    // Both catalogs share a donor. Exclude only the Linux projection in
    // the store so stale records from a previous Mac home still reach the
    // removal pass. Keep the domain and version checks in loadPaths.
    dispatch_time_t deadline=dispatch_time(DISPATCH_TIME_NOW,18*NSEC_PER_SEC);
    BOOL separate=YES;
    for(NSString *path in roots()){
        if([path isEqual:@"/Volumes/Linux"] || [path hasPrefix:@"/Volumes/Linux/"]){separate=NO;break;}
    }
    if(separate){
        NSString *filter=@"(title == \"*\") && (contentURL != \"file:///Volumes/Linux/*\")";
        // The metadata daemon may still be bringing both catalogs online.
        // Retry the narrow request once before materializing the Linux
        // catalog. Preserve at least ten seconds for a wildcard fallback.
        dispatch_time_t retryLimit=dispatch_time(DISPATCH_TIME_NOW,8*NSEC_PER_SEC);
        NSMutableDictionary *known=[self loadPaths:filter before:dispatch_time(DISPATCH_TIME_NOW,4*NSEC_PER_SEC)];
        if(!known.count && dispatch_time(DISPATCH_TIME_NOW,0)<retryLimit)
            known=[self loadPaths:filter before:retryLimit];
        if(known.count)return known;
    }
    // Overlapping roots, unsupported predicates, empty catalogs and timeouts
    // use the original query, sharing the same total startup deadline.
    return [self loadPaths:@"title == \"*\"" before:deadline];
}
- (void)unwatch:(NSString *)path{
    NSNumber *n=_watches[path];
    if(n){
        if(!_dirs[path]&&_fileWatchCount)_fileWatchCount--;
        [_watches removeObjectForKey:path];[_paths removeObjectForKey:n];close(n.intValue);
    }
    [_polled removeObject:path];
}
- (void)watch:(NSString *)path fd:(int)fd file:(BOOL)file {
    if(_watches[path])return;
    if(_queue>=0&&fd>=0&&_paths.count<_watchLimit&&(!file||_fileWatchCount<MIN((NSUInteger)trackDocuments,_watchLimit/2))){
        int copy=dup(fd);
        if(copy>=0){
            fcntl(copy,F_SETFD,FD_CLOEXEC);
            struct kevent ch;
            EV_SET(&ch,copy,EVFILT_VNODE,EV_ADD|EV_CLEAR,NOTE_WRITE|NOTE_RENAME|NOTE_DELETE|NOTE_ATTRIB|NOTE_REVOKE,0,NULL);
            if(!kevent(_queue,&ch,1,NULL,0,NULL)){
                _watches[path]=@(copy);_paths[@(copy)]=path;
                if(file)_fileWatchCount++;
                [_polled removeObject:path];return;
            }
            close(copy);
        }
    }
    [_polled addObject:path];
}
- (void)forget:(NSString *)p {
    for(NSString *child in _children[p])[self forget:child];
    [self unwatch:p];[_aliases removeObjectForKey:p];[_wrappers removeObjectForKey:p];[_children removeObjectForKey:p];[_dirs removeObjectForKey:p];
    if(_rows[p]){[_rows removeObjectForKey:p];[_pendingRemoval addObject:p];}
}
- (void)flush{
    if(!_items.count||_failed)return;
    if(!ChangeItems(_items,YES))_failed=YES;
    _items=[NSMutableArray arrayWithCapacity:batch];
}
// A write notification can be handled without opening the document's
// siblings. Recheck its identity and policy before publishing any bytes.
- (void)document:(NSString *)p parent:(int)fd st:(const struct stat *)st {
    NSNumber *signature=@(((stamp(st)<<3)|Document)&INT64_MAX);
    BOOL changed=_republish||![_rows[p] isEqual:signature];
    [_pendingRemoval removeObject:p];
    if(changed)[self unwatch:p];
    int content=-1;
    if(!_watches[p]&&(changed||![_polled containsObject:p])){
        if(ordinary(st)&&(changed||_fileWatchCount<MIN((NSUInteger)trackDocuments,_watchLimit/2)))
            content=openat(fd,p.lastPathComponent.fileSystemRepresentation,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
        [self watch:p fd:content file:YES];
    }
    if(changed){
        CSSearchableItem *item=SearchItem(p,NO,nil);
        NSString *snippet=prefixText(content,st);
        if(snippet.length)item.attributeSet.textContent=snippet;
        item.attributeSet.fileSize=@(st->st_size);
        item.attributeSet.contentModificationDate=[NSDate dateWithTimeIntervalSince1970:st->st_mtimespec.tv_sec];
        [item.attributeSet setValue:signature forCustomKey:versionKey()];
        [_items addObject:item];_added++;
        _rows[p]=signature;
    }
    if(content>=0)close(content);
    if(_items.count>=batch)[self flush];
}
- (void)scan:(int)fd path:(NSString *)base root:(NSInteger)root depth:(NSUInteger)depth {
    if(_failed){if(fd>=0)close(fd);return;}
    BOOL appRoot=root<3;
    [self unwatch:base];
    struct stat st;
    BOOL live=fd>=0&&!fstat(fd,&st);
    _dirs[base]=@(live?stamp(&st):0);
    [self watch:base fd:fd file:NO];
    if(!live||blocked(fd)){
        if(fd>=0)close(fd);
        for(NSString *child in _children[base])[self forget:child];
        _children[base]=[NSSet set];return;
    }
    DIR *stream=fdopendir(fd);
    if(!stream){close(fd);_failed=YES;return;}
    NSMutableSet *current=[NSMutableSet set];
    NSMutableArray *subdirs=[NSMutableArray array];
    struct dirent *e;
    while(!_failed)@autoreleasepool{
        errno=0;e=readdir(stream);
        if(!e){if(errno)_failed=YES;break;}
        if(e->d_name[0]=='.'||e->d_type==DT_LNK)continue;
        NSString *name=[NSString stringWithUTF8String:e->d_name];
        if(excluded(name))continue;
        BOOL isDir=e->d_type==DT_DIR;
        if(e->d_type==DT_UNKNOWN){
            if(fstatat(fd,e->d_name,&st,AT_SYMLINK_NOFOLLOW))continue;
            if(!S_ISDIR(st.st_mode)&&!S_ISREG(st.st_mode))continue;
            isDir=S_ISDIR(st.st_mode);
        }else if(!isDir&&e->d_type!=DT_REG)continue;
        if(!isDir&&appRoot)continue;
        NSString *p=[base stringByAppendingPathComponent:name];
        if(!p.fileSystemRepresentation||strlen(p.fileSystemRepresentation)>=PATH_MAX)continue;
        BOOL app=isDir&&[name.pathExtension.lowercaseString isEqual:@"app"];
        BOOL descend=isDir&&!app&&depth<(appRoot?4:maxDepth);
        if(appRoot&&!app&&!descend)continue;
        if(_full&&_entries>=maxItems){_capped=YES;break;}
        if(!_full&&!_rows[p]&&_rows.count>=maxItems){_capped=YES;continue;}
        if(appRoot&&!app&&current.count>=maxDirs+maxItems){_capped=YES;continue;}
        if(_dirs[p]&&!descend)[self forget:p];
        BOOL doc=!isDir&&textName(name);
        if(doc&&(fstatat(fd,e->d_name,&st,AT_SYMLINK_NOFOLLOW)||!S_ISREG(st.st_mode)))continue;
        [current addObject:p];
        if(descend){
            // Existing child descriptors generally cover their own edits.
            // Compare inode stamps on parent changes to catch tree replacement.
            BOOL unchanged=!_full && _dirs[p] && !fstatat(fd,e->d_name,&st,AT_SYMLINK_NOFOLLOW) &&
                           S_ISDIR(st.st_mode)&&stamp(&st)==_dirs[p].unsignedLongLongValue;
            if(!unchanged)[subdirs addObject:p];
        }
        if(appRoot&&!app)continue;
        _entries++;
        if(doc){[self document:p parent:fd st:&st];continue;}
        uint64_t sig=app?Application:isDir?Folder:Leaf;
        int info=-1;
        if(app&&root==0&&depth==0){
            info=appInfo(fd,e->d_name,&st);
            if(info>=0)sig|=stamp(&st)<<3;
        }
        NSNumber *signature=@(sig&INT64_MAX);
        NSNumber *prior=_rows[p];
        [_pendingRemoval removeObject:p];
        BOOL changed=_republish||![prior isEqual:signature];
        if(changed || (_full&&info>=0)){
            CSSearchableItem *item=changed ? SearchItem(p,isDir,nil) : nil;
            [_aliases removeObjectForKey:p];
            if(info>=0 && enrichApp(info,&st,item.attributeSet,_aliases,p)) _wrappers[p]=signature;
            else [_wrappers removeObjectForKey:p];
            if(changed){
                if((prior.unsignedLongLongValue&7)==Document)[self unwatch:p];
                [item.attributeSet setValue:signature forCustomKey:versionKey()];
                [_items addObject:item];_added++;
            }
        }
        if(info>=0)close(info);
        _rows[p]=signature;
        if(_items.count>=batch)[self flush];
    }
    if(!_failed){
        for(NSString *child in _children[base])if(![current containsObject:child])[self forget:child];
        _children[base]=current;
        for(NSString *p in subdirs){
            if(_dirs.count>=maxDirs&&!_dirs[p]){_capped=YES;continue;}
            int child=openat(fd,p.lastPathComponent.fileSystemRepresentation,dirFlags);
            [self scan:child path:p root:root depth:depth+1];
        }
    }
    closedir(stream);
}
- (BOOL)needsRefresh {
    if(!_rows||_retry||_republish||_dirty.count||_edits.count||now()>=_sweepDeadline)return YES;
    if(_queue>=0){
        struct kevent events[48];
        struct timespec zero={0};
        for(int block=0;block<8;block++){
            int n=kevent(_queue,NULL,0,events,48,&zero);
            if(n<0){if(errno==EINTR)break;_sweepDeadline=0;return YES;}
            for(int i=0;i<n;i++){
                NSString *p=_paths[@(events[i].ident)];
                if(!p)continue;
                if(!_dirs[p]&&!(events[i].fflags&(NOTE_RENAME|NOTE_DELETE|NOTE_REVOKE))){
                    [_edits addObject:p];continue;
                }
                NSString *dir=_dirs[p]?p:p.stringByDeletingLastPathComponent;
                if(_dirs[p]&&(events[i].fflags&(NOTE_RENAME|NOTE_DELETE|NOTE_REVOKE))&&_dirs[p.stringByDeletingLastPathComponent])
                    dir=p.stringByDeletingLastPathComponent;
                [_dirty addObject:dir];
            }
            if(n<48)break;
        }
    }
    // Keep descriptor pressure and idle work bounded. Files beyond the
    // watch budget still get a rotating metadata check and periodic sweep.
    if(now()>=_pollDeadline){
        _pollDeadline=now()+700;
        if(!_round)_round=_polled.allObjects;
        NSUInteger n=MIN((NSUInteger)checkStride,_round.count);
        for(NSUInteger i=0;i<n;i++){
            if(_next>=_round.count)_next=0;
            NSString *p=_round[_next++];
            if(![_polled containsObject:p])continue;
            struct stat s;
            BOOL dir=_dirs[p]!=nil;
            BOOL exists=lstat(p.fileSystemRepresentation,&s)==0;
            uint64_t current=exists?stamp(&s):0;
            BOOL changed=dir ? current!=_dirs[p].unsignedLongLongValue :
                (!exists || (((current<<3)|Document)&INT64_MAX)!=_rows[p].unsignedLongLongValue);
            if(changed){
                if(dir)[_dirty addObject:p];
                else [_edits addObject:p];
            }
        }
    }
    return _dirty.count>0||_edits.count>0;
}
- (BOOL)refresh{
    uint64_t start=now();
    _full=!_rows||_retry||_republish||now()>=_sweepDeadline||(!_dirty.count&&!_edits.count);
    _capped=NO;_failed=NO;_entries=0;_added=0;
    _items=[NSMutableArray arrayWithCapacity:batch];
    _pendingRemoval=[NSMutableSet set];_round=nil;
    if(_full){
        if(!_rows)_rows=[self storedPaths];
        if(!_rows){_retry=YES;return NO;}
        [_pendingRemoval addObjectsFromArray:_rows.allKeys];
        [self closeWatchers];
        _paths=[NSMutableDictionary dictionary];_watches=[NSMutableDictionary dictionary];
        _queue=kqueue();if(_queue>=0)fcntl(_queue,F_SETFD,FD_CLOEXEC);
        _dirs=[NSMutableDictionary dictionary];_aliases=[NSMutableDictionary dictionary];_wrappers=[NSMutableDictionary dictionary];_children=[NSMutableDictionary dictionary];
        _dirty=[NSMutableSet set];_edits=[NSMutableSet set];_polled=[NSMutableSet set];
        NSInteger index=0;
        for(NSString *base in roots()){
            [self scan:open(base.fileSystemRepresentation,dirFlags) path:base root:index depth:0];
            index++;
        }
        _sweepDeadline=now()+120000;
    }else{
        for(NSString *p in _edits)@autoreleasepool{
            NSString *dir=p.stringByDeletingLastPathComponent;
            NSInteger index=anchor(dir);
            if(index==NSNotFound||[_dirty containsObject:dir]||!_dirs[dir])continue;
            int fd=reopenDir(dir,index);
            struct stat st;
            if(fd>=0&&!blocked(fd)&&!fstatat(fd,p.lastPathComponent.fileSystemRepresentation,&st,AT_SYMLINK_NOFOLLOW)&&S_ISREG(st.st_mode)){
                [self document:p parent:fd st:&st];_entries++;
            }else [_dirty addObject:dir];
            if(fd>=0)close(fd);
        }
        [_edits removeAllObjects];
        NSArray *changes=_dirty.allObjects;
        [_dirty removeAllObjects];
        for(NSString *path in changes){
            NSInteger dir=anchor(path);
            if(dir==NSNotFound||!_dirs[path])continue;
            [self scan:reopenDir(path,dir) path:path root:dir
                 depth:path.pathComponents.count-[roots()[dir] pathComponents].count];
        }
    }
    uint64_t scanned=now();
    [self flush];
    if(!_failed&&_pendingRemoval.count&&!publish(_pendingRemoval.allObjects,NO))_failed=YES;
    [_rows removeObjectsForKeys:_pendingRemoval.allObjects];
    if(_capped && !_full)_sweepDeadline=MIN(_sweepDeadline,now()+15000);
    fprintf(stderr,"SPOTLIGHT_MAC files=%lu dirs=%lu added=%lu removed=%lu scan_ms=%llu total_ms=%llu ok=%d capped=%d full=%d visited=%lu watches=%lu\n",
        _rows.count,_dirs.count,_added,_pendingRemoval.count,scanned-start,now()-start,!_failed,_capped,_full,_entries,_watches.count);
    if(!_failed && (_full||_added||_pendingRemoval.count))publishNames(_rows,_aliases);
    _pendingRemoval=nil;_items=nil;
    if(_failed){_rows=nil;_retry=YES;return NO;}
    _republish=NO;_retry=NO;return YES;
}
// These operations run on the same serial queue as refresh. Reconcile only
// the wrapper directory when Info.plist changes without a top-level rename.
- (void)launchersChanged{if(_dirs) [_dirty addObject:@"/Applications"];}
- (NSDictionary *)launcherVersions{return [_wrappers copy];}
- (void)invalidate{_rows=nil;_republish=YES;}
@end

// SPDX-License-Identifier: GPL-3.0-or-later
#import "Index.h"
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// Preserve the original macOS donor identity for in-place migration.
// Disabling Linux must never delete a Mac app or document record.
NSString *const MacDomain=@"org.tuxintosh.QuickSearch.names.v1";
NSString *const LinuxDomain=@"org.tuxintosh.QuickSearch.linux.v1";
NSString *const LinuxVolume=@"/Volumes/Linux";

static BOOL completed(void (^submit)(void (^)(NSError *))) {
    dispatch_semaphore_t sem=dispatch_semaphore_create(0);
    __block BOOL success=NO;
    submit(^(NSError *error){success=error==nil;dispatch_semaphore_signal(sem);});
    return !dispatch_semaphore_wait(sem,dispatch_time(DISPATCH_TIME_NOW,18*NSEC_PER_SEC)) && success;
}
BOOL DropDomain(NSString *domain) {
    if (![domain isEqual:LinuxDomain] && ![domain isEqual:MacDomain]) return NO;
    return completed(^(void (^done)(NSError *)){
        [CSSearchableIndex.defaultSearchableIndex deleteSearchableItemsWithDomainIdentifiers:@[domain] completionHandler:done];
    });
}
BOOL ChangeItems(NSArray *items,BOOL adding) {
    if (!items.count) return YES;
    return completed(^(void (^done)(NSError *)){
        CSSearchableIndex *idx=CSSearchableIndex.defaultSearchableIndex;
        if (adding) [idx indexSearchableItems:items completionHandler:done];
        else [idx deleteSearchableItemsWithIdentifiers:items completionHandler:done];
    });
}
CSSearchableItem *SearchItem(NSString *path, BOOL directory, NSDictionary *linuxInfo) {
    NSString *domain=linuxInfo ? LinuxDomain : MacDomain;
    NSString *name=path.lastPathComponent,*suffix=name.pathExtension.lowercaseString;
    BOOL app=!linuxInfo && directory && [suffix isEqual:@"app"];
    UTType *type=app ? UTTypeApplicationBundle : directory ? UTTypeFolder :
        (suffix.length ? [UTType typeWithFilenameExtension:suffix] : nil) ?: UTTypeData;
    CSSearchableItemAttributeSet *a=[[CSSearchableItemAttributeSet alloc] initWithContentType:type];
    NSString *label=app ? name.stringByDeletingPathExtension : name;
    NSString *parent=path.stringByDeletingLastPathComponent;
    a.title=label;
    a.displayName=label;
    a.contentURL=[NSURL fileURLWithPath:path isDirectory:directory];
    a.URL=a.contentURL;
    a.contentDescription=linuxInfo ? parent : parent.stringByAbbreviatingWithTildeInPath;
    NSMutableArray *words=[NSMutableArray arrayWithObjects:name,name.stringByDeletingPathExtension,parent.lastPathComponent,nil];
    if (suffix.length) [words addObject:suffix];
    if (linuxInfo) [words addObject:@"Linux"];
    a.keywords=words;
    // The host provides only text already cleared by the private search
    // policy. The guest never crawls the Linux mount or reads document data.
    a.textContent=[linuxInfo[@"text"] length] ? linuxInfo[@"text"] : label;
    if (linuxInfo[@"size"] && !directory) a.fileSize=linuxInfo[@"size"];
    if (linuxInfo[@"mtime"]) a.contentModificationDate=[NSDate dateWithTimeIntervalSince1970:[linuxInfo[@"mtime"] doubleValue]];
    CSSearchableItem *item=[[CSSearchableItem alloc] initWithUniqueIdentifier:path domainIdentifier:domain attributeSet:a];
    item.expirationDate=NSDate.distantFuture;
    return item;
}

// Perform an actual Apple query. No local file listing, host DB or
// application cache is consulted. Print aggregate counts only.
BOOL ProbeIndex(NSString *term) {
    BOOL full=[term hasPrefix:@"/"];
    NSString *literal=full ? term.lastPathComponent : term;
    if (full && [literal.pathExtension.lowercaseString isEqual:@"app"]) literal=literal.stringByDeletingPathExtension;
    if (literal.length>1024 || [literal rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound) return NO;
    literal=[literal stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    literal=[literal stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    literal=[literal stringByReplacingOccurrencesOfString:@"*" withString:@"\\*"];
    NSString *predicate=@"title == \"*\"";
    if (literal.length) predicate=[NSString stringWithFormat:@"(title == \"*%@*\"cd || displayName == \"*%@*\"cd || textContent == \"*%@*\"cd)",literal,literal,literal];
    CSSearchQueryContext *ctx=[CSSearchQueryContext new];
    ctx.fetchAttributes=@[@"title",@"displayName",@"contentURL"];
    CSSearchQuery *query=[[CSSearchQuery alloc] initWithQueryString:predicate queryContext:ctx];
    dispatch_semaphore_t sem=dispatch_semaphore_create(0);
    __block NSUInteger mac=0,linuxCount=0,urls=0,labels=0;
    __block BOOL ok=NO;
    query.foundItemsHandler=^(NSArray<CSSearchableItem *> *items){
        for (CSSearchableItem *item in items) {
            if (full && ![item.uniqueIdentifier isEqual:term]) continue;
            if ([item.domainIdentifier isEqual:MacDomain]) mac++;
            else if ([item.domainIdentifier isEqual:LinuxDomain]) linuxCount++;
            else continue;
            if ([item.attributeSet.contentURL.path isEqual:item.uniqueIdentifier]) urls++;
            if (item.attributeSet.displayName.length && item.attributeSet.title.length) labels++;
        }
    };
    query.completionHandler=^(NSError *e){ok=e==nil;dispatch_semaphore_signal(sem);};
    [query start];
    if (dispatch_semaphore_wait(sem,dispatch_time(DISPATCH_TIME_NOW,22*NSEC_PER_SEC))) {
        [query cancel];return NO;
    }
    printf("SPOTLIGHT_QUERY ok=%d mac=%lu linux=%lu urls=%lu labels=%lu\n",ok,mac,linuxCount,urls,labels);
    return ok;
}

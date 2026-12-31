// SPDX-License-Identifier: GPL-3.0-or-later
// Search only the current application's Core Spotlight donations. The caller
// runs on the provider's background queue. It never supplies a query fragment.
#import "Index.h"
#include <sys/stat.h>
#include <time.h>
extern BOOL PanelCurrent(uint64_t generation);

enum { maxInspected=12288, maxCandidates=2048, maxResults=512 };
static const NSStringCompareOptions folded=NSCaseInsensitiveSearch|NSDiacriticInsensitiveSearch;

static NSString *literal(NSString *term) {
    NSString *s=[term stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    s=[s stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return [s stringByReplacingOccurrencesOfString:@"*" withString:@"\\*"];
}

static NSString *predicate(NSString *term,NSString *field) {
    NSString *value=literal(term);
    if([field isEqual:@"exact"]){
        // SearchItem strips .app from the displayed title. Verify the full
        // file name below so that a bare title never matches by accident.
        NSString *label=[term.pathExtension.lowercaseString isEqual:@"app"] ?
            literal(term.stringByDeletingPathExtension) : value;
        return [NSString stringWithFormat:@"(title == \"%@\"cd || displayName == \"%@\"cd)",value,label];
    }
    if([field isEqual:@"text"])return [NSString stringWithFormat:@"textContent == \"*%@*\"cd",value];
    if([@[@"name",@"prefix",@"suffix"] containsObject:field]){
        // keywords stores the on-disk name of apps, including the extension.
        return [NSString stringWithFormat:@"(title == \"*%@*\"cd || displayName == \"*%@*\"cd || keywords == \"*%@*\"cd)",value,value,value];
    }
    // Linux application aliases are donated as both keywords and textContent.
    return [NSString stringWithFormat:@"(title == \"*%@*\"cd || displayName == \"*%@*\"cd || keywords == \"*%@*\"cd || textContent == \"*%@*\"cd)",value,value,value,value];
}

static BOOL inScopes(NSString *path,NSArray<NSString *> *roots,BOOL flat) {
    if(!roots.count)return YES;
    if(flat)return [roots containsObject:path.stringByDeletingLastPathComponent];
    // Recursive scope prefixes end in a separator, including the root "/".
    for(NSString *prefix in roots)if([path hasPrefix:prefix])return YES;
    return NO;
}

static NSUInteger rankPath(NSString *path,NSString *term,BOOL nameOnly,BOOL exact) {
    NSString *name=path.lastPathComponent;
    if([name compare:term options:folded]==NSOrderedSame)return 0;
    if(exact)return NSNotFound;
    NSRange found=[name rangeOfString:term options:folded];
    if(found.location!=NSNotFound){
        if(found.location==0){
            if([name.stringByDeletingPathExtension compare:term options:folded]==NSOrderedSame)return 1;
            return 2;
        }
        return 3;
    }
    if(nameOnly)return NSNotFound;
    return [name.pathExtension.lowercaseString isEqual:@"app"] ? 4 : 5;
}

NSArray<NSString *> *CatalogMatches(NSString *term,NSString *field,NSArray<NSString *> *scopes,
                                    BOOL flat,NSUInteger limit,uint64_t generation) {
    if(!limit || ![term isKindOfClass:NSString.class] || !term.length || term.length>256 ||
       [term rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound ||
       ![@[@"name",@"text",@"any",@"exact",@"prefix",@"suffix"] containsObject:field] ||
       ![scopes isKindOfClass:NSArray.class] || scopes.count>32)return @[];
    limit=MIN(limit,maxResults);
    NSMutableArray<NSString *> *roots=[NSMutableArray array];
    for(NSString *scope in scopes){
        if(![scope isKindOfClass:NSString.class] || ![scope hasPrefix:@"/"] || scope.length>=PATH_MAX)return @[];
        [roots addObject:flat || [scope hasSuffix:@"/"] ? scope : [scope stringByAppendingString:@"/"]];
    }
    BOOL exact=[field isEqual:@"exact"],prefix=[field isEqual:@"prefix"],suffix=[field isEqual:@"suffix"];
    BOOL nameOnly=prefix||suffix||[field isEqual:@"name"];
    uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC);
    uint64_t cutoff=start+1500*NSEC_PER_MSEC,deadline=start+2*NSEC_PER_SEC;
    BOOL linuxOn=LinuxEnabled();
    BOOL instant=generation && !roots.count && !flat && !exact && !prefix && !suffix;
    dispatch_group_t lookup=dispatch_group_create();
    __block NSArray *nativeNames=nil,*projected=nil;
    if(instant){
        dispatch_queue_t queue=dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0);
        if(![field isEqual:@"text"])dispatch_group_async(lookup,queue,^{@autoreleasepool{
            nativeNames=LocalNames(term,!nameOnly,limit);
        }});
        if(linuxOn && term.length>=2 && ![field isEqual:@"text"])dispatch_group_async(lookup,queue,^{@autoreleasepool{
            projected=LinuxNames(term);
        }});
    }
    CSSearchQueryContext *context=[CSSearchQueryContext new];
    context.fetchAttributes=@[@"contentURL"];
    CSSearchQuery *query=[[CSSearchQuery alloc] initWithQueryString:predicate(term,field) queryContext:context];
    if(!query&&!instant)return @[];
    dispatch_semaphore_t ready=dispatch_semaphore_create(0);
    // Keep paths only, sorted into relevance buckets. Neither search text
    // nor fetched document contents are returned or stored by the provider.
    NSMutableSet<NSString *> *seen=[NSMutableSet set];
    NSMutableArray<NSMutableArray<NSString *> *> *ranks=[NSMutableArray array];
    for(unsigned i=0;i<6;i++)[ranks addObject:[NSMutableArray array]];
    __block NSUInteger inspected=0;
    __block BOOL stopped=NO,finished=NO;
    query.foundItemsHandler=^(NSArray<CSSearchableItem *> *items){
        @synchronized(seen){
            if(stopped)return;
            for(CSSearchableItem *item in items)@autoreleasepool{
                if(++inspected>maxInspected || seen.count>=maxCandidates ||
                   clock_gettime_nsec_np(CLOCK_MONOTONIC)>=cutoff){
                    stopped=YES;
                    dispatch_semaphore_signal(ready);
                    break;
                }
                NSString *p=item.uniqueIdentifier;
                if(![p isKindOfClass:NSString.class] || ![p hasPrefix:@"/"] || p.length>=PATH_MAX ||
                   [seen containsObject:p] || !inScopes(p,roots,flat))continue;
                if([item.domainIdentifier isEqual:LinuxDomain]){
                    if(!linuxOn || !IsProjected(p))continue;
                }else if(![item.domainIdentifier isEqual:MacDomain] || [p hasPrefix:@"/Volumes/"])continue;
                NSURL *url=item.attributeSet.contentURL;
                if(!url.isFileURL || ![url.path isEqual:p])continue;
                if((prefix||suffix) && [p.lastPathComponent rangeOfString:term options:folded|NSAnchoredSearch|(suffix?NSBackwardsSearch:0)].location==NSNotFound)continue;
                NSUInteger rank=rankPath(p,term,nameOnly,exact);
                if(rank==NSNotFound)continue;
                [ranks[rank] addObject:p];
                [seen addObject:p];
            }
        }
    };
    query.completionHandler=^(NSError *error){
        @synchronized(seen){
            if(stopped)return;
            stopped=finished=YES;
            if(error)[ranks removeAllObjects];
            dispatch_semaphore_signal(ready);
        }
    };
    [query start];
    // Only the Apple panel uses the low-latency path. Finder and mdfind
    // keep their full query budget. An obsolete keystroke never gets to
    // occupy the serial panel queue for the previous 1.5 second wait.
    NSArray *fast=nil,*local=nil;
    if(!generation)dispatch_semaphore_wait(ready,dispatch_time(DISPATCH_TIME_NOW,1500*NSEC_PER_MSEC));
    else {
        uint64_t until=cutoff;
        BOOL checked=!instant;
        while(PanelCurrent(generation) && clock_gettime_nsec_np(CLOCK_MONOTONIC)<until){
            if(!checked&&!dispatch_group_wait(lookup,DISPATCH_TIME_NOW)){
                local=nativeNames;fast=projected;checked=YES;
                if(local.count||fast.count)until=start+95*NSEC_PER_MSEC;
            }
            if(!dispatch_semaphore_wait(ready,dispatch_time(DISPATCH_TIME_NOW,8*NSEC_PER_MSEC)))break;
        }
        if(!checked && PanelCurrent(generation) &&
           !dispatch_group_wait(lookup,dispatch_time(DISPATCH_TIME_NOW,125*NSEC_PER_MSEC))){
            local=nativeNames;fast=projected;
        }
    }
    // Claim the snapshot before cancelling. A late callback from Core
    // Spotlight must never modify a collection being read by this thread.
    @synchronized(seen){stopped=YES;}
    if(!finished)[query cancel];
    if(generation && !PanelCurrent(generation))return @[];
    if(instant && (local.count||fast.count)){
        if(!ranks.count)for(int i=0;i<6;i++)[ranks addObject:[NSMutableArray array]];
        for(NSArray *group in @[local?:@[],fast?:@[]]){
            for(NSString *p in group){
                if([seen containsObject:p])continue;
                if(group==fast && [field isEqual:@"text"])continue;
                NSUInteger rank=rankPath(p,term,nameOnly,NO);
                if(rank==NSNotFound)continue;
                [seen addObject:p];[ranks[rank] addObject:p];
            }
        }
    }
    NSMutableArray<NSString *> *results=[NSMutableArray array];
    BOOL usedLinux=NO;
    for(NSMutableArray<NSString *> *bucket in ranks){
        if(results.count>=limit || clock_gettime_nsec_np(CLOCK_MONOTONIC)>=deadline)break;
        [bucket sortUsingSelector:@selector(localizedStandardCompare:)];
        for(NSString *p in bucket)@autoreleasepool{
            if(results.count>=limit || clock_gettime_nsec_np(CLOCK_MONOTONIC)>=deadline)break;
            if(IsProjected(p)){
                struct stat st;
                if(lstat(p.fileSystemRepresentation,&st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))continue;
                usedLinux=YES;
            }else if(![Catalog canOpen:p])continue;
            [results addObject:p];
        }
    }
    if(usedLinux && !LinuxEnabled()){
        for(NSUInteger i=results.count;i>0;i--)if(IsProjected(results[i-1]))[results removeObjectAtIndex:i-1];
    }
    return results.copy;
}

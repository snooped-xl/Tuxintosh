// SPDX-License-Identifier: GPL-3.0-or-later
// On demand only. Read an explicit selection from a pipe, query the same
// Apple index as the agent, and return live Linux file URLs to Finder.
#import "Index.h"
#include <sys/stat.h>
#include <unistd.h>

static NSInteger score(NSString *path, NSString *needle) {
    NSString *name=path.lastPathComponent;
    if([name localizedCaseInsensitiveCompare:needle]==NSOrderedSame)return 0;
    if([name.stringByDeletingPathExtension localizedCaseInsensitiveCompare:needle]==NSOrderedSame)return 1;
    if([name localizedCaseInsensitiveContainsString:needle])return 2;
    return 3;
}
int selectedMatches(void) {
    if(!LinuxEnabled())return 2;
    NSData *in=[NSFileHandle.fileHandleWithStandardInput readDataOfLength:1025];
    if(!in.length || in.length>1024)return 2;
    NSString *s=[[[NSString alloc]initWithData:in encoding:NSUTF8StringEncoding] stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if(!s.length || s.length>256 || [s rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound)return 2;
    NSString *f=[s stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    f=[f stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    f=[f stringByReplacingOccurrencesOfString:@"*" withString:@"\\*"];
    NSString *pred=[NSString stringWithFormat:@"(title == \"*%@*\"cd || displayName == \"*%@*\"cd || textContent == \"*%@*\"cd)",f,f,f];
    CSSearchQueryContext *ctx=[CSSearchQueryContext new];
    ctx.fetchAttributes=@[@"contentURL"];
    CSSearchQuery *q=[[CSSearchQuery alloc]initWithQueryString:pred queryContext:ctx];
    dispatch_semaphore_t sem=dispatch_semaphore_create(0);
    NSMutableArray<NSString *> *hits=[NSMutableArray array];
    __block BOOL ok=NO;
    q.foundItemsHandler=^(NSArray<CSSearchableItem *> *items){
        for(CSSearchableItem *item in items) {
            if(hits.count>=256)break;
            NSString *p=item.uniqueIdentifier;
            if(![item.domainIdentifier isEqual:LinuxDomain] || !IsProjected(p) ||
               ![item.attributeSet.contentURL.path isEqual:p])continue;
            [hits addObject:p];
        }
    };
    q.completionHandler=^(NSError *err){ok=!err;dispatch_semaphore_signal(sem);};
    [q start];
    if(dispatch_semaphore_wait(sem,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))){[q cancel];return 3;}
    if(!ok || !LinuxEnabled())return 3;
    [hits sortUsingComparator:^NSComparisonResult(NSString *a,NSString *b){
        NSInteger x=score(a,s),y=score(b,s);
        return x==y ? [a localizedStandardCompare:b] : (x<y?NSOrderedAscending:NSOrderedDescending);
    }];
    NSMutableArray *rows=[NSMutableArray array];
    for(NSString *p in hits){
        struct stat stat;
        if(!lstat(p.fileSystemRepresentation,&stat)&&(S_ISREG(stat.st_mode)||S_ISDIR(stat.st_mode)))[rows addObject:p];
        if(rows.count==32)break;
    }
    NSData *out=[NSJSONSerialization dataWithJSONObject:rows options:0 error:nil];
    if(!out || !LinuxEnabled())return 3;
    [NSFileHandle.fileHandleWithStandardOutput writeData:out];
    return 0;
}

// SPDX-License-Identifier: GPL-3.0-or-later
// A separate one-shot name/text lookup in the filtered volume index. A
// missing or older host can never hold up the rest of the search panel.
NSArray *LinuxNames(NSString *term){
    if(!term.length||term.length>256||!LinuxMounted())return @[];
    int d=inbox();
    if(d<0)return @[];
    if(!enabledAt(d)){close(d);return @[];}
    NSString *token=NSUUID.UUID.UUIDString.lowercaseString;
    NSString *request=[NSString stringWithFormat:@"query-%@.json",token];
    NSString *response=[NSString stringWithFormat:@"reply-%@.json",token];
    NSDictionary *msg=@{@"id":token,@"v":@1,@"scope":LinuxVolume,@"panel":@YES,@"query":term};
    if(!atomicWrite(d,request,msg)){close(d);return @[];}
    NSData *data=nil;
    for(int i=0;i<36;i++){
        data=readFile(d,response,128*1024,YES);
        if(data)break;
        usleep(i<8?1500:4000);
    }
    unlinkat(d,request.UTF8String,0);
    BOOL enabled=enabledAt(d);
    close(d);
    NSDictionary *reply=enabled?dictionary(data):nil;
    if(![reply[@"id"] isEqual:token] || ![reply[@"v"] isEqual:@1] ||
       ![reply[@"items"] isKindOfClass:NSArray.class] || [reply[@"items"] count]>48)return @[];
    NSMutableArray *paths=[NSMutableArray array];
    for(id row in reply[@"items"]){
        if(![row isKindOfClass:NSDictionary.class]||!IsProjected(row[@"path"]))continue;
        [paths addObject:row[@"path"]];
    }
    return LinuxEnabled()?paths:@[];
}

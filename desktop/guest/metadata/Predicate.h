// SPDX-License-Identifier: GPL-3.0-or-later
// Select a conservative subset of the predicates issued by Tahoe's Spotlight,
// Finder and mdfind. Never evaluate an incoming expression as a predicate.
static NSString *cleanScope(id scope){
    if([scope isKindOfClass:NSURL.class]){
        NSURL *url=scope;
        if(!url.isFileURL||url.host.length)return nil;
        scope=url.path;
    }
    NSString *p=scope;
    if(![p isKindOfClass:NSString.class]||p.length>1023)return nil;
    if([p hasPrefix:@"file://"]){
        NSURL *u=[NSURL URLWithString:p];
        if(!u.isFileURL||u.host.length)return nil;
        p=u.path;
    }
    if([p hasPrefix:@"/System/Volumes/Data/"])p=[p substringFromIndex:[@"/System/Volumes/Data" length]];
    if(![p hasPrefix:@"/"]||[p.pathComponents containsObject:@".."]||[p.pathComponents containsObject:@"."])return nil;
    return p.stringByStandardizingPath;
}
static xpc_object_t planFor(NSDictionary *query,BOOL panel){
    NSString *expression=query[@"kMDQueryString"];
    if(![expression isKindOfClass:NSString.class]||expression.length>8192)return nil;
    NSArray *roots=query[@"kMDScopeArray"]?:@[];
    if(![roots isKindOfClass:NSArray.class]||roots.count>32)return nil;
    xpc_object_t scopes=xpc_array_create(NULL,0);
    for(id value in roots){
        if([value isEqual:@"kMDQueryScopeComputer"]||[value isEqual:@"kMDQueryScopeComputerIndexed"]||[value isEqual:@"kMDQueryScopeLocalComputer"])continue;
        NSString *p=[value isEqual:@"kMDQueryScopeHome"]?@"/Users/darwin":cleanScope(value);
        if(!p)return nil;
        if(![p isEqual:@"/"])xpc_array_set_string(scopes,XPC_ARRAY_APPEND,p.UTF8String);
    }
    static NSRegularExpression *condition;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        condition=[NSRegularExpression regularExpressionWithPattern:
          @"^\\s*\\(*\\s*(\\*|kMDItem(?:FSName|Filename|DisplayName|TextContent|Title|Name|Keywords))\\s*==\\s*[\"']([^\"'\\\\]{1,258})[\"'][cCdDwWtT]*\\s*\\)*\\s*$" options:0 error:nil];
    });
    NSString *term=nil,*field=nil;
    for(NSString *part in [expression componentsSeparatedByString:@"||"]){
        NSTextCheckingResult *m=[condition firstMatchInString:part options:0 range:NSMakeRange(0,part.length)];
        if(!m)return nil;
        NSString *key=[part substringWithRange:[m rangeAtIndex:1]];
        NSString *literal=[part substringWithRange:[m rangeAtIndex:2]];
        NSString *value=[literal stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"*"]];
        if(!value.length||value.length>256||[value containsString:@"*"]||
           [value rangeOfCharacterFromSet:NSCharacterSet.controlCharacterSet].location!=NSNotFound)return nil;
        if(term && [term caseInsensitiveCompare:value]!=NSOrderedSame)return nil;
        term=value;
        NSString *kind=([key isEqual:@"*"]||[key isEqual:@"kMDItemKeywords"])?@"any":
          [key isEqual:@"kMDItemTextContent"]?@"text":
          ([key isEqual:@"kMDItemFSName"]||[key isEqual:@"kMDItemFilename"])?
            ([literal isEqual:value]?@"exact":![literal hasPrefix:@"*"]?@"prefix":![literal hasSuffix:@"*"]?@"suffix":@"name"):@"name";
        field=(!field||[field isEqual:kind])?kind:@"any";
    }
    if(!term.length)return nil;
    id flat=query[@"kMDQueryFlatScopes"];
    if(flat&&![flat isKindOfClass:NSNumber.class])return nil;
    xpc_object_t request=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_string(request,"term",term.UTF8String);
    xpc_dictionary_set_string(request,"field",field.UTF8String);
    xpc_dictionary_set_value(request,"scopes",scopes);
    xpc_dictionary_set_bool(request,"flat",[query[@"kMDQueryFlatScopes"] boolValue]);
    xpc_dictionary_set_uint64(request,"limit",panel?64:256);
    return request;
}

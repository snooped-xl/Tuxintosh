// SPDX-License-Identifier: GPL-3.0-or-later
// TuxMetadata. Unprivileged adapter for the Apple Metadata clients present in
// the Intel guest. Search is performed by TuxIndex in the GUI user's session.
#import <Foundation/Foundation.h>
#include <unistd.h>
#include <time.h>
#include <xpc/xpc.h>
#include <libproc.h>
#import "codec.h"
#import "Predicate.h"
#import "Rows.h"

static xpc_connection_t provider;
static NSMutableDictionary<NSNumber *,xpc_connection_t> *streams;
static uint64_t nextID;
static NSUInteger pending;
static uint64_t latestPanel;
static dispatch_queue_t mainQ;
static void openSearch(xpc_connection_t client,xpc_object_t req,xpc_object_t reply,BOOL allowed,BOOL panel){
    xpc_endpoint_t ep=xpc_dictionary_get_value(req,"streamConnection");
    xpc_connection_t peer=ep&&xpc_get_type(ep)==XPC_TYPE_ENDPOINT?xpc_connection_create_from_endpoint(ep):nil;
    if(!peer){
        xpc_dictionary_set_int64(reply,"status",EINVAL);
        xpc_connection_send_message(client,reply);
        return;
    }
    NSNumber *task=@(++nextID);
    xpc_connection_set_target_queue(peer,mainQ);
    xpc_connection_set_event_handler(peer,^(xpc_object_t e){
        if(xpc_get_type(e)==XPC_TYPE_ERROR){
            [streams removeObjectForKey:task];
        }
    });
    if(streams.count>=maxStreams){
        NSNumber *first=[streams.allKeys valueForKeyPath:@"@min.self"];
        xpc_connection_cancel(streams[first]);[streams removeObjectForKey:first];
    }
    streams[task]=peer;
    xpc_connection_resume(peer);
    xpc_dictionary_set_int64(reply,"status",0);
    xpc_dictionary_set_int64(reply,"taskID",task.longLongValue);
    xpc_connection_send_message(client,reply);
    NSDictionary *query=nil;
    if(allowed&&provider&&pending<16){
        size_t len=0;const void *data=xpc_dictionary_get_data(req,"params",&len);
        id parsed=unpack(data,len);
        if([parsed isKindOfClass:NSDictionary.class])query=parsed;
    }
    NSArray *attrs=query[@"kMDAttributeArray"];
    xpc_object_t plan=attributesOK(attrs)?planFor(query,panel):nil;
    if(!plan){results(peer,@[],nil,panel,nil);return;}
    NSString *term=[NSString stringWithUTF8String:xpc_dictionary_get_string(plan,"term")];
    __block BOOL sent=NO;
    if(panel)latestPanel=task.unsignedLongLongValue;
    if(panel)xpc_dictionary_set_int64(plan,"panelPID",xpc_connection_get_pid(client));
    void(^deliver)(xpc_object_t)=^(xpc_object_t incoming){@autoreleasepool{
        if(sent)return;
        if(panel&&latestPanel!=task.unsignedLongLongValue)incoming=nil;
        sent=YES;
        if(!streams[task])return;
        xpc_object_t paths=incoming&&xpc_get_type(incoming)==XPC_TYPE_DICTIONARY?xpc_dictionary_get_value(incoming,"hits"):nil;
        results(peer,attrs,paths,panel,term);
    }};
    // Let a burst of keystrokes settle before committing to a Core Spotlight
    // query. Complete superseded streams promptly, and skip late queued work.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(panel?24:0)*NSEC_PER_MSEC),mainQ,^{
        if(!provider||!streams[task]||pending>=16||(panel&&latestPanel!=task.unsignedLongLongValue)){
            deliver(nil);return;
        }
        xpc_dictionary_set_uint64(plan,"startBy",clock_gettime_nsec_np(CLOCK_MONOTONIC)+450*NSEC_PER_MSEC);
        pending++;
        xpc_connection_send_message_with_reply(provider,plan,mainQ,^(xpc_object_t event){
            pending--;deliver(event);
        });
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2500*NSEC_PER_MSEC),mainQ,^{deliver(nil);});
}
static void serve(xpc_connection_t client,xpc_object_t request){
    if(xpc_get_type(request)==XPC_TYPE_ERROR){
        if(provider==client)provider=nil;
        return;
    }
    if(xpc_get_type(request)!=XPC_TYPE_DICTIONARY)return;
    const char *op=xpc_dictionary_get_string(request,"message");
    xpc_object_t reply=xpc_dictionary_create_reply(request);
    char path[PROC_PIDPATHINFO_MAXSIZE]={0};
    BOOL user=xpc_connection_get_euid(client)==geteuid()&&proc_pidpath(xpc_connection_get_pid(client),path,sizeof(path))>0;
    BOOL panel=user&&!strcmp(path,"/System/Library/CoreServices/Spotlight.app/Contents/MacOS/Spotlight");
    BOOL allowed=panel||(user&&(!strcmp(path,"/usr/bin/mdfind")||
        !strcmp(path,"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder")));
    if(op&&user&&!strcmp(op,"org.tuxintosh.catalog.v1")&&
        !strcmp(path,"/Library/Application Support/Apfelkern/TuxIndex.app/Contents/MacOS/TuxIndex")){
        provider=client;
    }
    if(!reply)return;
    if(op&&!strcmp(op,"openQuery")){
        openSearch(client,request,reply,allowed,panel);return;
    }
    if(allowed&&op){
        if(!strcmp(op,"FetchAttributes"))fetchAttributes(request,reply);
        else if(!strcmp(op,"requestAllStoresProperties")||!strcmp(op,"requestStoreProperties")){
            uint64_t token=(1ULL<<32)|(0xadeULL<<16);
            xpc_dictionary_set_data(reply,"storeTokens",&token,sizeof token);
            encoded(reply,"plistBytes",@{@"kMDSStoreSupportsVolFS":@NO});
            xpc_dictionary_set_int64(reply,"status",0);
        }
    }
    xpc_connection_send_message(client,reply);
}
int main(void){
    if(getuid()!=501||geteuid()!=getuid())return 2;
    @autoreleasepool{
        if(!dlopen("/System/Library/PrivateFrameworks/MetadataUtilities.framework/Versions/A/MetadataUtilities",RTLD_NOW|RTLD_LOCAL))return 3;
        NSData *data=pack(@[@"probe"]);
        if(![unpack(data.bytes,data.length) isEqual:@[@"probe"]])return 4;
        rememberApplications();
        serial=(uint64_t)arc4random()<<28;
        streams=[NSMutableDictionary new];objects=[NSMutableDictionary new];identifiers=[NSMutableDictionary new];order=[NSMutableOrderedSet new];
        mainQ=dispatch_get_main_queue();
        static xpc_connection_t listener;
        listener=xpc_connection_create_mach_service("com.apple.metadata.mds",mainQ,XPC_CONNECTION_MACH_SERVICE_LISTENER);
        if(!listener)return 5;
        xpc_connection_set_event_handler(listener,^(xpc_object_t c){
            if(xpc_get_type(c)!=XPC_TYPE_CONNECTION)return;
            xpc_connection_set_target_queue(c,mainQ);
            xpc_connection_set_event_handler(c,^(xpc_object_t req){@autoreleasepool{serve(c,req);}});
            xpc_connection_resume(c);
        });
        xpc_connection_resume(listener);
    }
    dispatch_main();
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Queries run as the GUI donor. No extra document database, search history,
// mount crawler, pasteboard reader, or listener reachable from the network.
#import "Index.h"
#include <xpc/xpc.h>
#include <unistd.h>
#include <time.h>
#include <libproc.h>
extern NSArray<NSString *> *CatalogMatches(NSString *,NSString *,NSArray<NSString *> *,BOOL,NSUInteger);
extern void ObserveSearchPanel(pid_t);
static xpc_connection_t linkToStore;
static dispatch_queue_t providerQ;
static void connectCatalog(void);

static void handle(xpc_connection_t c,xpc_object_t event){
    if(c!=linkToStore)return;
    if(xpc_get_type(event)==XPC_TYPE_ERROR){
        if(event==XPC_ERROR_CONNECTION_INVALID||event==XPC_ERROR_CONNECTION_INTERRUPTED){
            linkToStore=nil;
            xpc_connection_cancel(c);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC*2),providerQ,^{connectCatalog();});
        }
        return;
    }
    if(xpc_get_type(event)!=XPC_TYPE_DICTIONARY)return;
    xpc_object_t reply=xpc_dictionary_create_reply(event);
    if(!reply)return;
    char path[PROC_PIDPATHINFO_MAXSIZE]={0};
    const char *s=xpc_dictionary_get_string(event,"term"),*f=xpc_dictionary_get_string(event,"field");
    xpc_object_t roots=xpc_dictionary_get_value(event,"scopes");
    if(clock_gettime_nsec_np(CLOCK_MONOTONIC)<xpc_dictionary_get_uint64(event,"startBy") &&
        s && f && strlen(s)<=1024 && strlen(f)<12 && roots && xpc_get_type(roots)==XPC_TYPE_ARRAY &&
        xpc_array_get_count(roots)<=32 && xpc_connection_get_euid(c)==geteuid() &&
        proc_pidpath(xpc_connection_get_pid(c),path,sizeof(path))>0 && !strcmp(path,"/Library/TuxMetadata")){
        NSMutableArray *scopes=[NSMutableArray array];
        for(size_t i=0;i<xpc_array_get_count(roots);i++){
            const char *p=xpc_array_get_string(roots,i);
            if(!p||*p!='/'||strlen(p)>=1024)break;
            [scopes addObject:[NSString stringWithUTF8String:p]];
        }
        NSString *term=[NSString stringWithUTF8String:s],*field=[NSString stringWithUTF8String:f];
        if(term.length && term.length<=256 && scopes.count==xpc_array_get_count(roots) &&
           [@[@"name",@"text",@"any",@"exact",@"prefix",@"suffix"] containsObject:field]){
            ObserveSearchPanel((pid_t)xpc_dictionary_get_int64(event,"panelPID"));
            NSUInteger limit=MIN(256,xpc_dictionary_get_uint64(event,"limit"));
            NSArray *paths=CatalogMatches(term,field,scopes,xpc_dictionary_get_bool(event,"flat"),limit);
            xpc_object_t matches=xpc_array_create(NULL,0);
            for(NSString *item in paths)xpc_array_set_string(matches,XPC_ARRAY_APPEND,item.UTF8String);
            xpc_dictionary_set_value(reply,"hits",matches);
        }
    }
    xpc_connection_send_message(c,reply);
}
static void connectCatalog(void){
    if(linkToStore)return;
    xpc_connection_t c=xpc_connection_create_mach_service("com.apple.metadata.mds",providerQ,0);
    if(!c)return;
    linkToStore=c;
    __weak xpc_connection_t weak=c;
    xpc_connection_set_event_handler(c,^(xpc_object_t event){@autoreleasepool{
        xpc_connection_t peer=weak;if(peer)handle(peer,event);
    }});
    xpc_connection_resume(c);
    xpc_object_t hello=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_string(hello,"message","org.tuxintosh.catalog.v1");
    xpc_connection_send_message(c,hello);
}
void StartCatalogProvider(void){
    if(getuid()!=501 || getuid()!=geteuid() || access("/Library/TuxMetadata",X_OK))return;
    providerQ=dispatch_queue_create("org.tuxintosh.catalog.provider",DISPATCH_QUEUE_SERIAL);
    dispatch_async(providerQ,^{connectCatalog();});
}

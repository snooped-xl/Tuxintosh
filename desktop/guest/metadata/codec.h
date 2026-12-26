// SPDX-License-Identifier: GPL-3.0-or-later
#import <dlfcn.h>
@interface NSObject (MDPlist)
+ (id)createPlistBytes:(id)root;
- (NSData *)copyData;
- (id)initWithByteVector:(const void*)bytes count:(size_t)n shouldDeallocate:(BOOL)d;
@end
static id unpack(const void *value,size_t length){
    static CFTypeRef (*root)(id,CFIndex);
    if(!root){
        void *lib=dlopen("/System/Library/PrivateFrameworks/MetadataUtilities.framework/Versions/A/MetadataUtilities",RTLD_LOCAL|RTLD_NOW);
        if(!lib)return nil;
        root=dlsym(lib,"_MDPlistBytesCopyPlistAtIndex");
    }
    if(!root||!value||length<16||length>1024*1024||memcmp(value,"432130dm",8))return nil;
    id obj=[[NSClassFromString(@"_MDPlistBytes") alloc] initWithByteVector:value count:length shouldDeallocate:NO];
    return obj ? CFBridgingRelease(root(obj,0)) : nil;
}
static NSData *pack(id obj){
    return [[NSClassFromString(@"_MDPlistBytes") createPlistBytes:obj] copyData];
}

// SPDX-License-Identifier: GPL-3.0-or-later
// Finder Sync limits menu placement to one projected volume. No execution,
// file changes, package handling, or Linux IPC take place in this extension.
#import <AppKit/AppKit.h>
#import <FinderSync/FinderSync.h>
#include <string.h>

static NSString *const root=@"/Volumes/Linux";

static BOOL projected(NSURL *url) {
    if (!url.isFileURL || (url.host.length && ![url.host isEqual:@"localhost"])) return NO;
    NSString *path=url.path;
    if (!path || (![path isEqual:root] && ![path hasPrefix:@"/Volumes/Linux/"])) return NO;
    size_t length=[path lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (length>=PATH_MAX || !path.UTF8String || length!=strlen(path.UTF8String)) return NO;
    if ([path containsString:@"//"] ||
        [path rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location!=NSNotFound) return NO;
    for (NSString *part in path.pathComponents)
        if ([part isEqual:@"."] || [part isEqual:@".."]) return NO;
    return YES;
}

// Encode even slashes, '+' and '%' instead of passing text via a shell, Apple
// Events or a string containing multiple URL components.
static NSURL *actionURL(NSString *verb,NSURL *target) {
    if (!projected(target)) return nil;
    NSCharacterSet *safe=[NSCharacterSet characterSetWithCharactersInString:
        @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.~"];
    NSString *encoded=[target.path stringByAddingPercentEncodingWithAllowedCharacters:safe];
    if (!encoded) return nil;
    return [NSURL URLWithString:[NSString stringWithFormat:@"tuxintosh-files://%@?path=%@",verb,encoded]];
}

@interface LinuxFinder : FIFinderSync
@end

@implementation LinuxFinder
- (instancetype)init {
    self=[super init];
    if (self) {
        NSURL *volume=[NSURL fileURLWithPath:root isDirectory:YES];
        FIFinderSyncController.defaultController.directoryURLs=[NSSet setWithObject:volume];
    }
    return self;
}

- (NSString *)toolbarItemName {return @"Linux";}
- (NSString *)toolbarItemToolTip {return @"Actions for files on Linux";}
- (NSImage *)toolbarItemImage {
    return [NSImage imageWithSystemSymbolName:@"terminal" accessibilityDescription:@"Linux"];
}

- (void)performItem:(NSMenuItem *)sender {
    // Pin the receiving application to this extension's container. The
    // container checks the scope and obtains user approval where necessary.
    NSURL *url=sender.representedObject;
    if (![url isKindOfClass:NSURL.class] || ![url.scheme isEqual:@"tuxintosh-files"]) return;
    NSURL *container=NSBundle.mainBundle.bundleURL;
    for (int i=0;i<3;++i) container=container.URLByDeletingLastPathComponent;
    if (![container.lastPathComponent isEqual:@"LinuxFiles.app"]) return;
    NSWorkspaceOpenConfiguration *config=[NSWorkspaceOpenConfiguration configuration];
    config.createsNewApplicationInstance=NO;
    [NSWorkspace.sharedWorkspace openURLs:@[url] withApplicationAtURL:container configuration:config
        completionHandler:^(NSRunningApplication *app,NSError *err) {
            (void)app;
            if (err) NSBeep();
        }];
}

- (void)add:(NSString *)title verb:(NSString *)verb to:(NSMenu *)menu for:(NSURL *)target {
    NSURL *url=actionURL(verb,target);
    if (!url) return;
    NSMenuItem *item=[menu addItemWithTitle:title action:@selector(performItem:) keyEquivalent:@""];
    item.target=self;
    item.representedObject=url;
}

- (NSMenu *)menuForMenuKind:(FIMenuKind)kind {
    FIFinderSyncController *manager=FIFinderSyncController.defaultController;
    NSURL *target=nil;
    BOOL container=NO;
    switch (kind) {
        case FIMenuKindContextualMenuForItems:
        case FIMenuKindToolbarItemMenu: {
            NSArray<NSURL *> *selection=manager.selectedItemURLs;
            if (selection.count>1) return nil;
            target=selection.firstObject;
            if (!target && kind==FIMenuKindToolbarItemMenu) {
                target=manager.targetedURL;container=YES;
            }
            break;
        }
        case FIMenuKindContextualMenuForContainer:
        case FIMenuKindContextualMenuForSidebar:
            target=manager.targetedURL;container=YES;break;
        default:return nil;
    }
    if (!projected(target)) return nil;
    BOOL directory=container || target.hasDirectoryPath || [target.path isEqual:root];
    if (!directory) {
        NSNumber *value=nil;
        if ([target getResourceValue:&value forKey:NSURLIsDirectoryKey error:nil]) directory=value.boolValue;
    }
    NSURL *folder=directory ? target : target.URLByDeletingLastPathComponent;
    if (!projected(folder)) return nil;
    NSMenu *menu=[[NSMenu alloc] initWithTitle:@"Linux"];
    if (!container) {
        [self add:@"Open on Linux" verb:@"open" to:menu for:target];
        [self add:@"Open With…" verb:@"choose" to:menu for:target];
        if (!directory) {
            NSString *ext=target.pathExtension.lowercaseString;
            if ([ext isEqual:@"deb"])
                [self add:@"Install Debian Package…" verb:@"package" to:menu for:target];
            else if ([ext isEqual:@"appimage"] || [NSFileManager.defaultManager isExecutableFileAtPath:target.path])
                [self add:@"Run on Linux…" verb:@"run" to:menu for:target];
        }
        [menu addItem:NSMenuItem.separatorItem];
    }
    [self add:directory ? @"Open in kitty" : @"Open Location in kitty" verb:@"terminal" to:menu for:folder];
    [self add:@"Open Spotlight" verb:@"search" to:menu for:folder];
    [self add:@"Copy Linux Path" verb:@"copy" to:menu for:target];
    [self add:@"Linux Properties…" verb:@"properties" to:menu for:target];
    return menu;
}
@end

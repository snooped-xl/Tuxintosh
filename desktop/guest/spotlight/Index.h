// SPDX-License-Identifier: GPL-3.0-or-later
#import <Foundation/Foundation.h>
#import <CoreSpotlight/CoreSpotlight.h>

extern NSString *const MacDomain;
extern NSString *const LinuxDomain;
extern NSString *const LinuxVolume;
BOOL DropDomain(NSString *domain);
BOOL ChangeItems(NSArray *items, BOOL adding);
CSSearchableItem *SearchItem(NSString *path, BOOL directory, NSDictionary *linuxInfo);
BOOL ProbeIndex(NSString *term);
BOOL IsProjected(NSString *path);
BOOL LinuxEnabled(void);
BOOL LinuxMounted(void);

@interface Catalog : NSObject
- (BOOL)refresh;
- (BOOL)needsRefresh;
- (void)invalidate;
+ (BOOL)canOpen:(NSString *)path;
@end

typedef NS_ENUM(NSInteger, SyncResult) {
    SyncFailure=-1, SyncIdle=0, SyncMore=1, SyncIndexing=2, SyncDisabled=3
};
@interface LinuxFeed : NSObject
- (SyncResult)poll;
- (void)invalidate;
@end

int selectedMatches(void);

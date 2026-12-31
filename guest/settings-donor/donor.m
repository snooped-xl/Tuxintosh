// SPDX-License-Identifier: GPL-3.0-or-later
#include "nosdk.h"

typedef id Node;
static id ns(const char *s) { return s ? [NSString stringWithUTF8String:s] : nil; }
static id field(id dict, const char *key) {
    return [dict isKindOfClass:[NSDictionary class]] ? dict[ns(key)] : nil;
}
static const char *string(id value) {
    return [value isKindOfClass:[NSString class]] ? [value UTF8String] : 0;
}
static int flag(id dict, const char *key) {
    id value = field(dict, key);
    return [value isKindOfClass:[NSNumber class]] && [value boolValue];
}
static int isArray(id value) { return [value isKindOfClass:[NSArray class]]; }
static int contains(id array, id key) { return isArray(array) && [array containsObject:key]; }
static usize count(id array) { return isArray(array) ? [array count] : 0; }
static id element(id array, usize i) { return i < count(array) ? array[i] : nil; }

#include "terms.h"

static NSString *const settings = @"com.apple.systempreferences";
static NSString *const root = @"/System/Library/ExtensionKit/Extensions";
static NSString *const type = @"com.apple.systempreference.prefpane";
static NSString *const marker = @"org_tuxintosh_settings_donor";
static id keywords, owner;
static NSMutableSet *native, *owned, *seen, *offeredIDs;
static NSMutableArray *items;

static id localized(id locale, const char *value, const char *english) {
    id values = [locale isEqual:@"en"] ? @{@"en":ns(english)} : @{@"en":ns(english), locale:ns(value)};
    return [[CSLocalizedString alloc] initWithLocalizedStrings:values];
}

static int emit(Pane *pane, Term *term) {
    id uid = ns(term->identifier);
    if ([seen containsObject:uid]) return 1;
    [seen addObject:uid];
    id anchor = [uid componentsSeparatedByString:@"*"][1];
    if ([native containsObject:uid] || [native containsObject:@[pane->bundle, anchor, ns(term->title)]]) return 1;
    [owned removeObject:uid];
    id a = [[CSSearchableItemAttributeSet alloc] initWithItemContentType:type];
    id title = localized(pane->context, term->title, term->englishTitle);
    id index = localized(pane->context, term->keywords, term->englishKeywords);
    if (!a || !title || !index) return 0;
    [a setContentTypeTree:@[@"com.apple.package", @"com.apple.bundle", type]];
    [a setTitle:title];
    [a setValue:index forCustomKey:keywords];
    [a setThumbnailBundleID:pane->bundle];
    [a setValue:uid forCustomKey:owner];
    id item = [[CSSearchableItem alloc] initWithUniqueIdentifier:uid
                           domainIdentifier:ns(term->domain) attributeSet:a];
    if (!item) return 0;
    [item setExpirationDate:[NSDate distantFuture]];
    [items addObject:item];
    return 1;
}

static id preference(id key) { return CFPreferencesCopyAppValue(key, settings); }

static int disabled(id bundle, id attrs) {
    id legacy = attrs[@"legacyBundleIdentifier"];
    id enabled = preference(@"EnabledPreferencePanes");
    id excluded = preference(@"DisabledPreferencePanes");
    if (contains(preference(@"DisabledSystemSettings"), bundle) || contains(excluded, bundle)) return 1;
    int included = !enabled || contains(enabled, bundle);
    for (id name in isArray(legacy) ? legacy : (legacy ? @[legacy] : @[])) {
        if (contains(excluded, name)) return 1;
        if (contains(enabled, name)) included = 1;
    }
    return !included;
}

static id representation(id attrs, id state) {
    id choices = attrs[@"representations"];
    for (id choice in choices) {
        id values = [state mutableCopy];
        for (id pref in choice[@"values_from_preferences"]) {
            id key = pref[@"key"];
            values[key] = CFPreferencesCopyAppValue(key, pref[@"domain"]);
        }
        id filter = [NSPredicate predicateWithFormat:choice[@"predicate"] argumentArray:@[]];
        if ([filter evaluateWithObject:values]) return choice;
    }
    return nil;
}

static id terms(id path, id file, id locale) {
    id name = [NSString stringWithFormat:@"%@/Contents/Resources/%@.lproj/%@.searchTerms", path, locale, file];
    return [NSDictionary dictionaryWithContentsOfFile:name];
}

static id displayName(id bundle, id choice, id locale) {
    id key = choice[@"sidebar-name"];
    if (key) return [bundle localizedStringForKey:key value:nil table:nil localization:locale];
    id value = [bundle infoDictionary][@"CFBundleDisplayName"];
    return [bundle localizedStringForKey:@"CFBundleDisplayName" value:value table:@"InfoPlist" localization:locale];
}

static int readPane(id path, id state, int portable, int probe) {
    id bundle = [NSBundle bundleWithPath:path];
    id info = [bundle infoDictionary], bid = info[@"CFBundleIdentifier"];
    id ext = info[@"EXAppExtensionAttributes"], attrs = ext[@"SettingsExtensionAttributes"];
    id file = attrs[@"searchTermsFileName"];
    if (![ext[@"EXExtensionPointIdentifier"] isEqual:@"com.apple.Settings.extension.ui"] ||
        !string(file) || !string(bid) || (probe && ![bid isEqual:ns(APPEARANCE)])) return 1;
    if (![offeredIDs containsObject:bid] || disabled(bid, attrs)) return 1;
    id choice = representation(attrs, state);
    if (!offered(attrs, choice, portable)) return 1;

    id en = terms(path, file, @"en");
    if (!en) return 0;
    id languages = [[NSLocale preferredLanguages] arrayByAddingObject:@"en"];
    id locales = [NSBundle preferredLocalizationsFromArray:[bundle localizations] forPreferences:languages];
    id locale = [locales firstObject] ?: @"en";
    id local = [locale isEqual:@"en"] ? nil : terms(path, file, locale);
    if (!local) locale = @"en";
    Pane pane = { .bundle = bid, .context = locale, .title = displayName(bundle, choice, @"en"),
                  .hidden = choice[@"hiddenSearchAnchors"], .portable = portable, .probe = probe };
    for (id anchor in [[en allKeys] sortedArrayUsingSelector:@selector(compare:)]) {
        if (!parseGroup(&pane, anchor, en[anchor], local[anchor])) return 0;
    }
    return paneTitle(&pane, displayName(bundle, choice, locale));
}

static int loadPanes(int probe) {
    id app = @"/System/Applications/System Settings.app/Contents";
    NSArray *sidebar = [NSArray arrayWithContentsOfFile:[app stringByAppendingPathComponent:@"Resources/Sidebar.plist"]];
    id general = [NSDictionary dictionaryWithContentsOfFile:[app stringByAppendingPathComponent:
                          @"PlugIns/GeneralSettings.appex/Contents/Info.plist"]];
    id hosted = general[@"EXAppExtensionAttributes"][@"SettingsExtensionAttributes"][@"hosted_bundles"];
    if (![sidebar count] || !count(hosted)) return 0;
    offeredIDs = [NSMutableSet new];
    for (id section in sidebar)
        for (id bid in section[@"content"]) [offeredIDs addObject:bid];
    for (id bid in hosted) [offeredIDs addObject:bid];

    id power = IOPSCopyPowerSourcesInfo();
    int portable = power && [IOPSPowerSourceSupported(power, @"Battery Power") boolValue];
    id state = CFPreferencesCopyValue(@"current_state", @"com.apple.systemsettings.extensions",
                                      kCFPreferencesCurrentUser, kCFPreferencesCurrentHost);
    if (![state isKindOfClass:[NSDictionary class]]) state = @{};
    if (!state[@"powersource"]) {
        state = [state mutableCopy];
        state[@"powersource"] = @{@"battery":@((BOOL)portable)};
    }
    NSArray *paths = [[NSFileManager defaultManager] contentsOfDirectoryAtPath:root error:0];
    for (id name in paths) {
        if (![name hasSuffix:@".appex"]) continue;
        if (!readPane([root stringByAppendingPathComponent:name], state, portable, probe)) {
            dprintf(2, "cannot read %s\n", string(name));
            return 0;
        }
    }
    return probe ? [seen count] == 1 : [seen count] > 0;
}

static void *semaphore;
static Time deadline;
static int failed;
static _Atomic unsigned added, removed;

static void complete(id error) {
    if (error) {
        dprintf(2, "%s %ld: %s\n", [[error domain] UTF8String], [error code], [[error description] UTF8String]);
        failed = 1;
    }
    dispatch_semaphore_signal(semaphore);
}

static void timeout(void) {
    dprintf(2, "timeout: indexed=%u removed=%u\n", added, removed);
    _exit(124);
}

static int waitForReply(void) {
    if (dispatch_semaphore_wait(semaphore, deadline)) timeout();
    return !failed;
}

// Shared identity. Only a marker read back from the live item grants ownership.
static int existingItems(void) {
    id context = [CSSearchQueryContext new];
    if (!context) return 0;
    [context setBundleIDs:@[settings]];
    [context setFetchAttributes:@[@"title", marker]];
    id predicate = [NSString stringWithFormat:@"contentType == \"%@\"", type];
    __attribute__((objc_precise_lifetime)) id query =
        [[CSSearchQuery alloc] initWithQueryString:predicate queryContext:context];
    if (!query) return 0;
    [query setFoundItemsHandler:^(NSArray *results) {
        for (id result in results) {
            id uid = [result uniqueIdentifier];
            id tag = [[result attributeSet] valueForCustomKey:owner];
            if (!uid) continue;
            if (ownedItem(uid, tag) && ![native containsObject:uid]) {
                [owned addObject:uid];
            } else {
                [owned removeObject:uid];
                [native addObject:uid];
                id parts = [uid componentsSeparatedByString:@"*"];
                id title = [[result attributeSet] title];
                if (count(parts) >= 2 && title) [native addObject:@[parts[0], parts[1], title]];
            }
        }
    }];
    [query setCompletionHandler:^(id error) { complete(error); }];
    [query start];
    return waitForReply();
}

static int run(int probe, int remove) {
    owner = [[CSCustomAttributeKey alloc] initWithKeyName:marker searchable:0 searchableByDefault:0
                                                unique:0 multiValued:0];
    keywords = [[CSCustomAttributeKey alloc] initWithKeyName:@"com_apple_system_prefs_keywords"
                          searchable:1 searchableByDefault:1 unique:0 multiValued:1];
    id index = [[CSSearchableIndex alloc] initWithName:@"CSSearchableIndexExtension" bundleIdentifier:settings];
    semaphore = dispatch_semaphore_create(0);
    native = [NSMutableSet new];
    owned = [NSMutableSet new];
    seen = [NSMutableSet new];
    items = [NSMutableArray new];
    if (!keywords || !owner || !index || !semaphore || !existingItems()) return 0;
    if (!remove) {
        if (!loadPanes(probe)) {
            dprintf(2, "no usable search terms for this request\n");
            return 0;
        }
        if ([items count]) {
            [index indexSearchableItems:items completionHandler:^(id error) { complete(error); }];
            if (!waitForReply()) return 0;
            added = [items count];
        }
    }
    NSArray *stale = [owned allObjects];
    if (!probe && [stale count]) {
        [index deleteSearchableItemsWithIdentifiers:stale completionHandler:^(id error) { complete(error); }];
        if (!waitForReply()) return 0;
        removed = [stale count];
    }
    return 1;
}

int main(int argc, char **argv) {
    int probe = argc == 2 && !strcmp(argv[1], "--probe");
    int remove = argc == 2 && !strcmp(argv[1], "--remove");
    if (argc != 1 && !probe && !remove) {
        dprintf(2, "usage: settings-donor [--probe | --remove]\n");
        return 2;
    }
    deadline = dispatch_time(0, 60LL * 1000000000);
    dispatch_after(deadline, dispatch_get_global_queue(0, 0), ^{ timeout(); });
    @autoreleasepool {
        int ok = 0;
        @try {
            ok = run(probe, remove);
        } @catch (id exception) {
            dprintf(2, "settings-donor: %s\n", [[exception description] UTF8String]);
        }
        dprintf(ok ? 1 : 2, "%s indexed=%u removed=%u\n", ok ? "ok" : "failed", added, removed);
        return ok ? 0 : 1;
    }
}

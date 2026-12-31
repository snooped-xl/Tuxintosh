// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#define nil ((id)0)
typedef unsigned long usize;
typedef signed char BOOL;
typedef unsigned long long Time;
typedef void (^Completion)(id);
extern int strcmp(const char *, const char *);
extern char *strchr(const char *, int);
extern int snprintf(char *, usize, const char *, ...);
extern int dprintf(int, const char *, ...);
extern void _exit(int) __attribute__((noreturn));
extern void *dispatch_semaphore_create(long);
extern long dispatch_semaphore_signal(void *);
extern long dispatch_semaphore_wait(void *, Time);
extern Time dispatch_time(Time, long long);
extern void *dispatch_get_global_queue(long, unsigned long);
extern void dispatch_after(Time, void *, void (^)(void));
extern id const kCFPreferencesCurrentUser, kCFPreferencesCurrentHost;
extern id CFPreferencesCopyValue(id, id, id, id) __attribute__((ns_returns_retained));
extern id CFPreferencesCopyAppValue(id, id) __attribute__((ns_returns_retained));
extern id IOPSCopyPowerSourcesInfo(void) __attribute__((ns_returns_retained));
extern id IOPSPowerSourceSupported(id, id);

@interface NSObject
+ (id)alloc;
+ (id)new;
+ (Class)class;
- (BOOL)isKindOfClass:(Class)c;
- (BOOL)isEqual:(id)obj;
- (id)mutableCopy;
- (id)description;
- (BOOL)boolValue;
- (id)domain;
- (long)code;
@end
@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char *)text;
+ (id)stringWithFormat:(id)format, ...;
- (const char *)UTF8String __attribute__((objc_returns_inner_pointer));
- (BOOL)hasSuffix:(id)s;
- (id)stringByAppendingPathComponent:(id)name;
- (id)componentsSeparatedByString:(id)separator;
- (long)compare:(id)value;
@end
@interface NSArray : NSObject
+ (id)arrayWithObjects:(const id [])values count:(usize)n;
+ (id)arrayWithContentsOfFile:(id)path;
- (usize)count;
- (id)firstObject;
- (id)arrayByAddingObject:(id)obj;
- (id)objectAtIndexedSubscript:(usize)i;
- (BOOL)containsObject:(id)value;
- (id)sortedArrayUsingSelector:(SEL)selector;
- (usize)countByEnumeratingWithState:(void *)state objects:(id __unsafe_unretained *)objects count:(usize)n;
@end
@interface NSMutableArray : NSArray
- (void)addObject:(id)value;
@end
@interface NSDictionary : NSObject
+ (id)dictionaryWithContentsOfFile:(id)path;
+ (id)dictionaryWithObjects:(const id [])values forKeys:(const id [])keys count:(usize)n;
- (id)objectForKeyedSubscript:(id)key;
- (NSArray *)allKeys;
@end
@interface NSMutableDictionary : NSDictionary
- (void)setObject:(id)obj forKeyedSubscript:(id)key;
@end
@interface NSMutableSet : NSObject
- (usize)count;
- (void)addObject:(id)value;
- (void)removeObject:(id)value;
- (BOOL)containsObject:(id)value;
- (NSArray *)allObjects;
@end
@interface NSFileManager : NSObject
+ (id)defaultManager;
- (NSArray *)contentsOfDirectoryAtPath:(id)path error:(id *)error;
@end
@interface NSNumber : NSObject
+ (id)numberWithBool:(BOOL)value;
@end
@interface NSLocale : NSObject
+ (id)preferredLanguages;
@end
@interface NSBundle : NSObject
+ (id)bundleWithPath:(id)path;
+ (NSArray *)preferredLocalizationsFromArray:(id)locales forPreferences:(id)preferences;
- (id)localizations;
- (id)infoDictionary;
- (id)localizedStringForKey:(id)key value:(id)value table:(id)table localization:(id)locale;
@end
@interface NSPredicate : NSObject
+ (id)predicateWithFormat:(id)format argumentArray:(id)args;
- (BOOL)evaluateWithObject:(id)obj;
@end
@interface NSDate : NSObject
+ (id)distantFuture;
@end

@interface CSCustomAttributeKey : NSObject
- (id)initWithKeyName:(id)name searchable:(BOOL)s searchableByDefault:(BOOL)d unique:(BOOL)u multiValued:(BOOL)m;
@end
@interface CSLocalizedString : NSObject
- (id)initWithLocalizedStrings:(id)values;
@end
@interface CSSearchableItemAttributeSet : NSObject
- (id)initWithItemContentType:(id)type;
- (void)setContentTypeTree:(id)tree;
- (void)setThumbnailBundleID:(id)bundle;
- (void)setTitle:(id)title;
- (id)title;
- (void)setValue:(id)value forCustomKey:(id)key;
- (id)valueForCustomKey:(id)key;
@end
@interface CSSearchableItem : NSObject
- (id)initWithUniqueIdentifier:(id)uid domainIdentifier:(id)domain attributeSet:(id)attrs;
- (void)setExpirationDate:(id)date;
- (id)uniqueIdentifier;
- (id)attributeSet;
@end
@interface CSSearchableIndex : NSObject
- (id)initWithName:(id)name bundleIdentifier:(id)bundle;
- (void)indexSearchableItems:(id)items completionHandler:(Completion)done;
- (void)deleteSearchableItemsWithIdentifiers:(id)ids completionHandler:(Completion)done;
@end
@interface CSSearchQueryContext : NSObject
- (void)setBundleIDs:(id)ids;
- (void)setFetchAttributes:(id)keys;
@end
@interface CSSearchQuery : NSObject
- (id)initWithQueryString:(id)query queryContext:(id)context;
- (void)setFoundItemsHandler:(void (^)(NSArray *))handler;
- (void)setCompletionHandler:(Completion)handler;
- (void)start;
@end

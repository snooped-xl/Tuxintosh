#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu
cd "$(dirname "$0")"
CLANG=${CLANG:-clang}
LD64=${LD64:-ld64.lld}
if ! command -v "$LD64" >/dev/null; then
    for candidate in "${ANDROID_NDK:-}"/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld \
                     "$HOME"/Android/Sdk/ndk/*/toolchains/llvm/prebuilt/linux-x86_64/bin/ld64.lld; do
        if [ -x "$candidate" ]; then LD64="$candidate"; break; fi
    done
fi
mkdir -p build
imports() {
    cat > "build/$1.tbd" <<TBD
--- !tapi-tbd
tbd-version: 4
targets: [ x86_64-macos ]
install-name: '$2'
exports:
  - targets: [ x86_64-macos ]
    symbols: [ $3 ]
...
TBD
}
fw=/System/Library/Frameworks
imports System /usr/lib/libSystem.B.dylib '_dprintf, _snprintf, _strcmp, _strchr, ___bzero,
    _memset, _memcpy, __exit, __Unwind_Resume, __NSConcreteGlobalBlock, dyld_stub_binder,
    _dispatch_semaphore_create, _dispatch_semaphore_wait, _dispatch_semaphore_signal,
    _dispatch_after, _dispatch_time, _dispatch_get_global_queue'
imports objc /usr/lib/libobjc.A.dylib '_objc_msgSend, _objc_alloc, _objc_retain, _objc_release, _objc_retainAutorelease,
    _objc_autoreleasePoolPush, _objc_autoreleasePoolPop, _objc_enumerationMutation,
    _OBJC_EHTYPE_id, _objc_begin_catch, _objc_end_catch, _objc_autoreleaseReturnValue, _objc_retainAutoreleasedReturnValue, ___objc_personality_v0'
imports CF "$fw/CoreFoundation.framework/Versions/A/CoreFoundation" '___CFConstantStringClassReference,
    _CFPreferencesCopyAppValue, _CFPreferencesCopyValue, _kCFPreferencesCurrentHost,
    _kCFPreferencesCurrentUser, ___NSDictionary0__struct, ___NSArray0__struct, _OBJC_CLASS_$_NSArray, _OBJC_CLASS_$_NSDate,
    _OBJC_CLASS_$_NSDictionary, _OBJC_CLASS_$_NSLocale, _OBJC_CLASS_$_NSMutableArray,
    _OBJC_CLASS_$_NSMutableDictionary, _OBJC_CLASS_$_NSMutableSet'
imports Foundation "$fw/Foundation.framework/Versions/C/Foundation" '_OBJC_CLASS_$_NSString, _OBJC_CLASS_$_NSNumber,
    _OBJC_CLASS_$_NSBundle, _OBJC_CLASS_$_NSFileManager, _OBJC_CLASS_$_NSPredicate'
imports IOKit "$fw/IOKit.framework/Versions/A/IOKit" '_IOPSCopyPowerSourcesInfo, _IOPSPowerSourceSupported'
imports CS "$fw/CoreSpotlight.framework/Versions/A/CoreSpotlight" '_OBJC_CLASS_$_CSCustomAttributeKey,
    _OBJC_CLASS_$_CSLocalizedString, _OBJC_CLASS_$_CSSearchQuery, _OBJC_CLASS_$_CSSearchQueryContext,
    _OBJC_CLASS_$_CSSearchableIndex, _OBJC_CLASS_$_CSSearchableItem, _OBJC_CLASS_$_CSSearchableItemAttributeSet'

"$CLANG" --target=x86_64-apple-macos12.0 -O2 -Wall -Wextra -Werror \
    -ffreestanding -fno-builtin -nostdinc -fblocks -fobjc-arc -fno-stack-protector \
    -c donor.m -o build/donor.o
"$LD64" -arch x86_64 -platform_version macos 12.0 12.0 -adhoc_codesign -no_fixup_chains \
    -o build/settings-donor build/donor.o build/System.tbd build/objc.tbd build/CF.tbd \
    build/Foundation.tbd build/IOKit.tbd build/CS.tbd
python3 -I ../../scripts/sign-entitlements.py build/settings-donor entitlements.plist

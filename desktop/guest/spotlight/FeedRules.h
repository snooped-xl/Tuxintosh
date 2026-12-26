// SPDX-License-Identifier: GPL-3.0-or-later
// Shared by the native agent and the Linux-only, synthetic protocol checks.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <limits.h>

enum { feedLimit=128, feedPageBytes=192*1024, feedTextBytes=4096, guestPathBytes=1024 };
static inline bool projectedPath(const char *s,size_t len) {
    const char prefix[]="/Volumes/Linux/";
    const size_t start=sizeof(prefix)-1;
    if (!s || len<=start || len>=guestPathBytes || memcmp(s,prefix,start)) return false;
    size_t component=start;
    for (size_t i=start;i<=len;i++) {
        if (i!=len && (unsigned char)s[i]<32) return false;
        if (i!=len && s[i]!='/') continue;
        if (component==i || s[component]=='.' || (i-component>=8 && !strncasecmp(s+i-8,".noindex",8))) return false;
        component=i+1;
    }
    return true;
}
static inline bool settingOn(const void *bytes,size_t n) {
    const char *p=bytes;
    if (!p || !n || n>8 || *p!='1') return false;
    for (size_t i=1;i<n;i++) if (p[i]!='\r' && p[i]!='\n') return false;
    return true;
}
static inline bool goodProgress(bool sameEpoch,int64_t previous,int64_t next,bool reset,bool more,size_t count) {
    if (previous<0 || next<0 || count>feedLimit || (more && !count)) return false;
    if (reset) return !count || next>0;
    return sameEpoch && (count ? next>previous : next>=previous);
}

// SPDX-License-Identifier: GPL-3.0-or-later
#include "FeedRules.h"
#include <assert.h>
#include <stdio.h>

#define OK(p) assert(projectedPath(p,sizeof(p)-1))
#define DENY(p) assert(!projectedPath(p,sizeof(p)-1))

int main(void) {
    OK("/Volumes/Linux/home/demo/Diagram.pdf");
    OK("/Volumes/Linux/usr/share/ápplications");
    OK("/Volumes/Linux/home/demo/Emoji 👩‍💻.md");
    DENY("/Volumes/Linux");
    DENY("/Volumes/Linux/");
    DENY("/Volumes/LinuxOther/home");
    DENY("/Volumes/Linux//etc");
    DENY("/Volumes/Linux/home/demo/Documents/");
    DENY("/Volumes/Linux/home/../etc");
    DENY("/Volumes/Linux/home/./etc");
    DENY("/Volumes/Linux/home/demo/.hidden/file");
    DENY("/Volumes/Linux/home/archive.NOIndex/file");
    DENY("/Volumes/Linux/home/demo/a\0b");
    DENY("/Volumes/Linux/home/demo/a\rb");
    DENY("/Applications/Example.app");
    char tooLong[1024];
    memset(tooLong,'a',sizeof tooLong);
    memcpy(tooLong,"/Volumes/Linux/",15);
    assert(!projectedPath(tooLong,1024));
    assert(projectedPath(tooLong,1023));
    assert(settingOn("1",1) && settingOn("1\r\n",3) && settingOn("1\n",2));
    assert(!settingOn("0",1) && !settingOn("0\n",2) && !settingOn("10",2) && !settingOn(NULL,0));
    assert(goodProgress(false,62,1,true,true,1));
    assert(goodProgress(true,3,4,false,false,1));
    assert(goodProgress(true,3,3,false,false,0));
    assert(goodProgress(false,3,0,true,false,0));
    assert(!goodProgress(false,0,2,false,true,1));
    assert(!goodProgress(true,3,2,false,false,1));
    assert(!goodProgress(true,3,3,false,true,1));
    assert(!goodProgress(true,0,1,false,true,0));
    assert(!goodProgress(true,0,129,false,false,129));
    assert(!goodProgress(true,0,-1,false,false,1));
    puts("TuxIndex path, preference and cursor tests passed");
}

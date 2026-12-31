// SPDX-License-Identifier: GPL-3.0-or-later
// cc -std=c11 -Wall -Wextra -Werror tests/window-state.c -o /tmp/window-state
#include "../mac/WindowState.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    TXWindowState mode;
    bool mini, full, zoom;
} FakeAppKit;

static TXAction step(FakeAppKit *w) {
    return txNextWindowAction(&w->mode,w->full,w->mini,w->zoom);
}

static void settle(FakeAppKit *w) {
    for(int i=0;i<8;++i){
        TXAction op=step(w);
        switch(op){
        case TXNothing:return;
        case TXEnter:
        case TXLeave:
            assert(!w->mini && w->full==(op==TXLeave));
            txBeginWindowAction(&w->mode,op,false);
            assert(step(w)==TXNothing);
            w->full=op==TXEnter;
            assert(!txEndFull(&w->mode,w->full));
            break;
        case TXMinimize:assert(!w->full && !w->mini);w->mini=true;break;
        case TXRaise:w->mini=false;break;
        case TXZoom:assert(!w->full && !w->mini);w->zoom=!w->zoom;break;
        }
    }
    assert(!"window actions must converge");
}

static void ordering(void) {
    FakeAppKit w={0};
    assert(txReadMode(&w.mode,1,false,false,2,3));
    assert(step(&w)==TXRaise);
    assert(!txReadMode(&w.mode,1,false,false,2,3));
    assert(txReadMode(&w.mode,1,false,false,5,4));
    settle(&w);
    assert(w.mini);
    // A user restoring from the Dock must not race an old minimize event.
    w.mini=false;
    assert(!txReadMode(&w.mode,1,false,false,5,4));
    assert(step(&w)==TXNothing);
    assert(txReadMode(&w.mode,2,true,true,5,4));
    settle(&w);
    assert(w.full);
    assert(txReadMode(&w.mode,2,true,true,6,4));
    settle(&w);
    assert(w.mini && !w.full && w.mode.full);
    assert(txReadMode(&w.mode,2,true,true,6,7));
    settle(&w);
    assert(!w.mini && w.full);
    assert(txReadMode(&w.mode,3,false,true,6,7));
    settle(&w);
    assert(!w.full && w.zoom);
    assert(!txReadMode(&w.mode,2,true,false,5,4));
    assert(!w.mode.full && w.mode.zoom);
    puts("PASS visibility ordering, Dock restoration, minimize from fullscreen and zoom after exit");
}

static void transitions(void) {
    FakeAppKit w={0};
    txReadMode(&w.mode,1,false,false,0,0);
    txBeginWindowAction(&w.mode,TXEnter,true);
    assert(txEndFull(&w.mode,true));
    w.full=true;
    // Repeated frames with the old mode must not undo a native change.
    assert(!txReadMode(&w.mode,1,false,false,0,0));
    assert(step(&w)==TXNothing);
    assert(!txReadMode(&w.mode,2,true,false,0,0));
    assert(txReadMode(&w.mode,3,false,false,0,0));
    assert(step(&w)==TXLeave);
    txBeginWindowAction(&w.mode,TXLeave,false);
    assert(txReadMode(&w.mode,4,true,false,0,0));
    assert(step(&w)==TXNothing);
    assert(!txEndFull(&w.mode,false));
    w.full=false;
    assert(step(&w)==TXEnter);
    txBeginWindowAction(&w.mode,TXEnter,false);
    assert(txEndFull(&w.mode,false)); // AppKit refused, correct Linux once.
    assert(!txEndFull(&w.mode,false));
    assert(step(&w)==TXNothing);
    txReadMode(&w.mode,5,true,false,0,0);
    settle(&w);
    txReadMode(&w.mode,5,true,false,1,0);
    assert(step(&w)==TXLeave);
    txBeginWindowAction(&w.mode,TXLeave,false);
    assert(!txEndFull(&w.mode,true));
    assert(step(&w)==TXNothing);
    puts("PASS revision guard, native change, reversal mid-transition and refused enter/exit");

    // Mac-initiated fullscreen with an unrelated Linux maximize/metadata revision
    // bump mid-transition must commit fullscreen instead of bouncing back to desktop.
    FakeAppKit b={0};
    txReadMode(&b.mode,1,false,false,0,0);
    txBeginWindowAction(&b.mode,TXEnter,true);
    txReadMode(&b.mode,2,false,true,0,0); // maximize changed, fullscreen did not
    b.full=true;
    assert(txEndFull(&b.mode,true));
    assert(b.mode.full);
    assert(step(&b)==TXNothing); // no bounce-back TXLeave!
    // Late or unprompted AppKit Space notification when idle must reconcile.
    b.full=false;
    assert(txSyncFull(&b.mode,false));
    assert(!b.mode.full);
    assert(!txSyncFull(&b.mode,false));
    puts("PASS mid-transition metadata bump does not bounce fullscreen and idle Space sync reconciles");
}

int main(void){
    ordering();
    transitions();
    FakeAppKit w={0};
    assert(txReadMode(&w.mode,0,true,false,0,0));
    settle(&w);
    assert(w.full);
    assert(txReadMode(&w.mode,0,false,false,1,0));
    settle(&w);
    assert(w.mini && !w.full);
    puts("PASS legacy compositor without revision");
    uint32_t rng=123;
    int serial=1,rev=1,mini=0,raise=0;
    memset(&w,0,sizeof w);
    for(int n=0;n<50000;++n){
        rng=rng*1664525u+1013904223u;
        if(rng&0x1000)mini=++serial;
        if(rng&0x4000)raise=++serial;
        const bool full=rng&0x80,zoom=rng&0x100;
        txReadMode(&w.mode,rev++,full,zoom,mini,raise);
        settle(&w);
        assert(w.mini==(mini>raise));
        if(!w.mini){
            assert(w.full==full);
            if(!w.full)assert(w.zoom==zoom);
        }
        assert(!txReadMode(&w.mode,rev-1,full,zoom,mini,raise));
        assert(step(&w)==TXNothing);
    }
    puts("PASS 50000 coalesced requests converge without repeated actions or feedback");
}

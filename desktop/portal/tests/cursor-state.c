// SPDX-License-Identifier: GPL-3.0-or-later
#include "../mac/CursorState.h"
#include <assert.h>
#include <stdio.h>

int main(void){
    double carry=0;
    assert(txScrollUnits(.08,false,false,&carry)==360);
    assert(txScrollUnits(-7.5,false,false,&carry)==-360);
    assert(txScrollUnits(-7.5,false,true,&carry)==-120);
    assert(txScrollUnits(0,false,false,&carry)==0);
    int total=0;
    for(int i=0;i<100;i++)total+=txScrollUnits(.01,true,false,&carry);
    assert(total==12);
    TXCursorState s={0};
    for(uint32_t n=1;n<=10000;n++){
        double t=n/72.;
        assert(txCursorAccept(&s,17,n,t));
        assert(txCursorVisibility(&s,true)==(n==1?-1:0));
        assert(!txCursorAccept(&s,17,n,t+5));
        assert(s.deadline==t+1);
    }
    assert(txCursorVisibility(&s,false)==1);
    assert(txCursorVisibility(&s,false)==0);
    assert(!txCursorAccept(&s,17,9999,500));
    assert(txCursorAccept(&s,18,UINT32_MAX,500));
    assert(txCursorAccept(&s,18,1,501));
    assert(!txCursorAccept(&s,18,0,502));
    double x,y;
    assert(txCursorPoint(0,0,1920,1080,960,540,&x,&y));
    assert(x==.5 && y==539.5);
    assert(txCursorPoint(1919,1079,1920,1080,960,540,&x,&y));
    assert(x==959.5 && y==.5);
    assert(txCursorPoint(10,20,800,600,1600,1200,&x,&y));
    assert(x==21 && y==1159);
    assert(!txCursorPoint(NAN,0,800,600,800,600,&x,&y));
    assert(!txCursorPoint(800,0,800,600,800,600,&x,&y));
    assert(!txCursorPoint(0,0,0,600,800,600,&x,&y));
    assert(txCursorMoved(&s,-1800,700));
    assert(!txCursorMoved(&s,-1800,700));
    assert(txCursorMoved(&s,2100,-300));
    assert(!txCursorMoved(&s,INFINITY,0));
    assert(txCursorVisibility(&s,true)==-1 && !s.positioned);
    assert(txCursorVisibility(&s,false)==1);
    assert(txCursorMoved(&s,2100,-300));
    puts("PASS balanced cursor lease, expiry, scaled positions and multi-display coordinates");
}

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

// Each SurfaceHost process owns exactly one AppKit hide count. A lease is
// renewed only by a new producer revision, never by re-reading a stale file.
typedef struct {
    uint32_t session, revision;
    double deadline, x, y;
    bool hidden, positioned;
} TXCursorState;

static inline bool txCursorAccept(TXCursorState *s, uint32_t session,
                                  uint32_t revision, double now) {
    if(!session || !revision || !isfinite(now))return false;
    if(session==s->session && (int32_t)(revision-s->revision)<=0)return false;
    s->session=session;
    s->revision=revision;
    s->deadline=now+1.0;
    return true;
}

static inline int txCursorVisibility(TXCursorState *s, bool hide) {
    if(hide)s->positioned=false;
    if(hide==s->hidden)return 0;
    s->hidden=hide;
    return hide ? -1 : 1;
}

// Wayland uses top-left logical coordinates. AppKit uses bottom-left view
// points. Scaling through logical size also handles cropped or HiDPI buffers.
static inline bool txCursorPoint(double x,double y,double w,double h,
                                 double viewW,double viewH,double *px,double *py) {
    if(!(x>=0 && x<w && y>=0 && y<h && w<=16384 && h<=16384 &&
         viewW>=1 && viewH>=1 && isfinite(viewW) && isfinite(viewH)))return false;
    *px=fmin(viewW-0.5,fmax(0.5,(floor(x)+0.5)*viewW/w));
    *py=viewH-fmin(viewH-0.5,fmax(0.5,(floor(y)+0.5)*viewH/h));
    return true;
}

static inline bool txCursorMoved(TXCursorState *s, double x, double y) {
    if(!isfinite(x) || !isfinite(y) || (s->positioned && s->x==x && s->y==y))return false;
    s->x=x;s->y=y;s->positioned=true;
    return true;
}

// Replace AppKit acceleration with a fixed desktop step. Games and
// shortcut gestures still get one tick, regardless of wheel speed.
static inline int txScrollUnits(double delta, bool precise, bool single, double *carry) {
    if(!delta || !isfinite(delta))return 0;
    if(!precise)return (delta>0 ? 120 : -120)*(single ? 1 : 3);
    double v=fmin(2400.,fmax(-2400.,delta*12.+*carry));
    int n=(int)lround(v);
    *carry=v-n;
    return n;
}

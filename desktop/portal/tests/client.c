// SPDX-License-Identifier: GPL-3.0-or-later
// No existing display, accounts or games. Two synthetic same-size windows,
// an xdg popup, relative mouse lock, configure and close events.
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"
#include "xdg-decoration-client.h"
#include "xdg-activation-client.h"
#include "relative-pointer-client.h"
#include "pointer-constraints-client.h"
static struct wl_display* display;
static struct xdg_activation_v1* activation;
static struct zxdg_decoration_manager_v1* decorations;
static struct wl_data_device_manager* device_manager;
static struct wl_compositor* comp;
static struct wl_shm* shm;
static struct wl_subcompositor* subcomp;
static struct wl_seat* seat;
static struct wl_pointer* pointer;
static struct xdg_wm_base* shell;
static struct zwp_pointer_constraints_v1* constraints;
static struct zwp_relative_pointer_manager_v1* manager;
static struct zwp_relative_pointer_v1* relative;
static struct zwp_locked_pointer_v1* grab;
static struct Window {
    struct wl_surface* surface;
    struct xdg_surface* xdg;
    struct xdg_toplevel* top;
    struct zxdg_toplevel_decoration_v1* frame;
    struct xdg_popup* popup;
    int mapped;
} windows[4];
static int locked,done,confinement_test,pointer_test;
static unsigned seat_names,seat_caps;
static void capabilities(void* data,struct wl_seat* s,uint32_t caps){
    (void)data;(void)s;seat_caps=caps;
}
static void seat_name(void* data,struct wl_seat* s,const char* name){
    (void)data;(void)s;assert(name && *name);++seat_names;
}
static const struct wl_seat_listener seat_events={capabilities,seat_name};
static void bind_global(void* ptr,struct wl_registry* r,uint32_t n,const char* iface,uint32_t v){
    (void)ptr;(void)v;
#define BIND(target,protocol) if(!strcmp(iface,#protocol))target=wl_registry_bind(r,n,&protocol##_interface,1)
    BIND(comp,wl_compositor);
    BIND(activation,xdg_activation_v1);
    BIND(decorations,zxdg_decoration_manager_v1);
    BIND(shm,wl_shm);
    BIND(subcomp,wl_subcompositor);
    if(!strcmp(iface,"wl_seat")){
        assert(!seat);
        seat=wl_registry_bind(r,n,&wl_seat_interface,pointer_test ? (v<5?v:5) : 1);
        wl_seat_add_listener(seat,&seat_events,NULL);
    }
    BIND(device_manager,wl_data_device_manager);
    BIND(shell,xdg_wm_base);
    BIND(constraints,zwp_pointer_constraints_v1);
    BIND(manager,zwp_relative_pointer_manager_v1);
#undef BIND
}
static void unbind_global(void* ptr,struct wl_registry* r,uint32_t n){(void)ptr;(void)r;(void)n;}
static const struct wl_registry_listener registry_listener={bind_global,unbind_global};
static void ping(void* data,struct xdg_wm_base* wm,uint32_t serial){(void)data;xdg_wm_base_pong(wm,serial);}
static const struct xdg_wm_base_listener pong={ping};
// Cooperative producer. The fixture buffer stays immutable and only a new
// frame callback can cause the next submission. Count those at the source.
static struct wl_buffer *fixture;
static void draw_frame(void *data,struct wl_callback *callback,uint32_t stamp){
    static const struct wl_callback_listener events={draw_frame};
    (void)data;(void)stamp;
    if(callback)wl_callback_destroy(callback);
    struct wl_surface *s=windows[0].surface;
    wl_surface_attach(s,fixture,0,0);
    wl_surface_damage(s,0,0,180,110);
    wl_callback_add_listener(wl_surface_frame(s),&events,NULL);
    wl_surface_commit(s);
    puts("+");
}
static void on_configure(void* ptr,struct xdg_surface* x,uint32_t serial){
    struct Window* w=ptr;
    if(x)xdg_surface_ack_configure(x,serial);
    if(w->mapped)return;
    int fd=memfd_create("fixture",MFD_CLOEXEC);assert(fd>=0);
    int width=w==windows+2?60:180,height=w==windows+2?40:110;
    // Exercise tight and padded rows for both premultiplied and opaque
    // surfaces. The border after each padded row must never reach AppKit.
    int index=(int)(w-windows),stride=width*4+(index>=2?16:0);
    int size=stride*height;
    assert(!ftruncate(fd,size));
    uint32_t* data=mmap(NULL,size,PROT_WRITE,MAP_SHARED,fd,0);assert(data!=MAP_FAILED);
    memset(data,0xa5,size);
    for(int y=0;y<height;y++)for(int col=0;col<width;col++)
        data[y*(stride/4)+col]=0x80001122u+index*0x200000u;
    munmap(data,size);
    struct wl_shm_pool* pool=wl_shm_create_pool(shm,fd,size);close(fd);
    uint32_t format=(index&1)?WL_SHM_FORMAT_XRGB8888:WL_SHM_FORMAT_ARGB8888;
    struct wl_buffer* buf=wl_shm_pool_create_buffer(pool,0,width,height,stride,format);
    wl_shm_pool_destroy(pool);
    if(w==windows)fixture=buf;
    wl_surface_attach(w->surface,buf,0,0);wl_surface_damage(w->surface,0,0,width,height);
    wl_surface_commit(w->surface);w->mapped=1;
}
static const struct xdg_surface_listener configured={on_configure};
static void top_configure(void* ptr,struct xdg_toplevel* t,int32_t w,int32_t h,struct wl_array* states){
    (void)ptr;(void)t;uint32_t* state;
    wl_array_for_each(state,states)if(*state==XDG_TOPLEVEL_STATE_FULLSCREEN)printf("fullscreen %d %d\n",w,h);
}
static void top_close(void* ptr,struct xdg_toplevel* t){
    (void)t;printf("close %ld\n",(struct Window*)ptr-windows);done=1;
}
static const struct xdg_toplevel_listener top_events={top_configure,top_close};
static void decoration_mode(void* ptr,struct zxdg_toplevel_decoration_v1* decoration,uint32_t mode){
    (void)ptr;(void)decoration;
    if(mode==ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE)puts("native-frame");
}
static const struct zxdg_toplevel_decoration_v1_listener chrome_events={decoration_mode};
static void new_window(int i){
    struct Window* w=windows+i;
    w->surface=wl_compositor_create_surface(comp);
    w->xdg=xdg_wm_base_get_xdg_surface(shell,w->surface);
    xdg_surface_add_listener(w->xdg,&configured,w);
    if(i<2){
        w->top=xdg_surface_get_toplevel(w->xdg);
        xdg_toplevel_add_listener(w->top,&top_events,w);
        struct zxdg_toplevel_decoration_v1* frame=zxdg_decoration_manager_v1_get_toplevel_decoration(decorations,w->top);
        w->frame=frame;
        zxdg_toplevel_decoration_v1_add_listener(frame,&chrome_events,NULL);
        zxdg_toplevel_decoration_v1_set_mode(frame,ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        xdg_toplevel_set_title(w->top,i?"Fixture B":"Fixture A");
        if(i)xdg_toplevel_set_parent(w->top,windows->top);
    }else{
        struct xdg_positioner* pos=xdg_wm_base_create_positioner(shell);
        xdg_positioner_set_anchor_rect(pos,12,23,10,10);xdg_positioner_set_size(pos,60,40);
        xdg_positioner_set_anchor(pos,XDG_POSITIONER_ANCHOR_TOP_LEFT);
        xdg_positioner_set_gravity(pos,XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
        w->popup=xdg_surface_get_popup(w->xdg,windows->xdg,pos);
        xdg_positioner_destroy(pos);
    }
    wl_surface_commit(w->surface);
    while(!w->mapped)assert(wl_display_dispatch(display)>=0);
}
static void on_lock(void* data,struct zwp_locked_pointer_v1* p){(void)data;(void)p;puts("locked");locked=1;}
static void on_unlock(void* data,struct zwp_locked_pointer_v1* p){(void)data;(void)p;puts("unlocked");locked=0;}
static const struct zwp_locked_pointer_v1_listener lock_events={on_lock,on_unlock};
static void on_confine(void* data,struct zwp_confined_pointer_v1* p){(void)data;(void)p;puts("confined");locked=1;}
static void on_unconfine(void* data,struct zwp_confined_pointer_v1* p){(void)data;(void)p;puts("unconfined");locked=0;}
static const struct zwp_confined_pointer_v1_listener confine_events={on_confine,on_unconfine};
static void delta(void* data,struct zwp_relative_pointer_v1* p,uint32_t hi,uint32_t lo,wl_fixed_t x,wl_fixed_t y,wl_fixed_t ux,wl_fixed_t uy){
    (void)data;(void)p;(void)hi;(void)lo;
    assert(locked && x==ux && y==uy);
    printf("delta %.2f %.2f\n",wl_fixed_to_double(x),wl_fixed_to_double(y));
    xdg_toplevel_set_title(windows->top,"Retitled");
}
static const struct zwp_relative_pointer_v1_listener motion={delta};
#include "selection.inc"
static uint32_t enter_serial, first_enter;
static void enter_pointer(void *ctx, struct wl_pointer *p, uint32_t seq, struct wl_surface *s, wl_fixed_t x,wl_fixed_t y) {
 (void)ctx;(void)p;(void)s;(void)x;(void)y;
 if(pointer_test){
    if(!first_enter)first_enter=seq;
    enter_serial=seq;
    puts("enter");
 }
}
static void leave_pointer(void *ctx, struct wl_pointer *p, uint32_t seq, struct wl_surface *s) {
 (void)ctx;(void)p;(void)seq;(void)s;
}
static void moved_pointer(void *ctx, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
 (void)ctx;(void)p;(void)t;
 if(confinement_test)printf("move %.2f %.2f\n",wl_fixed_to_double(x),wl_fixed_to_double(y));
}
static void button_pointer(void *ctx, struct wl_pointer *p, uint32_t seq, uint32_t t, uint32_t b, uint32_t d) {
 (void)ctx;(void)p;(void)seq;(void)t;
 if(confinement_test || pointer_test)printf("button %u %u\n",b,d);
}
static void wheel_axis(void *ctx, struct wl_pointer *p, uint32_t t, uint32_t axis,wl_fixed_t delta) {
 (void)ctx;(void)p;(void)t;
 static int locked_axes;
 printf("axis %u %.3f\n",axis,wl_fixed_to_double(delta));
 if (locked && ++locked_axes == 5) xdg_toplevel_set_title(windows->top,"Scrolled");
}
static const struct wl_pointer_listener events_pointer={enter_pointer,leave_pointer,moved_pointer,button_pointer,wheel_axis};
static void pointer_frame(void *ctx,struct wl_pointer *p){
    (void)ctx;(void)p;puts("frame");
}
static void axis_source(void *ctx,struct wl_pointer *p,uint32_t source){
    (void)ctx;(void)p;(void)source;
}
static void axis_stop(void *ctx,struct wl_pointer *p,uint32_t time,uint32_t axis){
    (void)ctx;(void)p;(void)time;(void)axis;
}
static void axis_discrete(void *ctx,struct wl_pointer *p,uint32_t axis,int32_t steps){
    (void)ctx;(void)p;(void)axis;(void)steps;
}
static void pointer_lifecycle(void){
    static const struct wl_pointer_listener events={
        enter_pointer,leave_pointer,moved_pointer,button_pointer,wheel_axis,
        pointer_frame,axis_source,axis_stop,axis_discrete
    };
    assert(wl_seat_get_version(seat)>=WL_POINTER_RELEASE_SINCE_VERSION);
    assert(wl_display_roundtrip(display)>=0);
    assert(seat_names==1 && (seat_caps & WL_SEAT_CAPABILITY_POINTER) &&
           (seat_caps & WL_SEAT_CAPABILITY_KEYBOARD));
    printf("seat %u\n",wl_seat_get_version(seat));
    new_window(0);
    while(wl_display_roundtrip(display)>=0){
        int cmd=getchar();
        if(cmd=='q' || cmd==EOF)return;
        if(cmd=='p'){
            new_window(2);
        }else if(cmd=='t'){
            // A roundtrip acknowledges all pending pointer events.
        }else if(cmd=='h' || cmd=='s'){
            assert(pointer && enter_serial);
            if(cmd=='s')assert(first_enter!=enter_serial);
            wl_pointer_set_cursor(pointer,cmd=='s'?first_enter:enter_serial,NULL,0,0);
        }else if(cmd=='i' || cmd=='j'){
            assert(pointer && enter_serial);
            int fd=memfd_create("cursor",MFD_CLOEXEC);
            assert(fd>=0 && !ftruncate(fd,24*16*4));
            struct wl_shm_pool* pool=wl_shm_create_pool(shm,fd,24*16*4);close(fd);
            struct wl_surface* image=wl_compositor_create_surface(comp);
            wl_pointer_set_cursor(pointer,cmd=='j'?first_enter:enter_serial,image,cmd=='j'?1:5,3);
            wl_surface_attach(image,wl_shm_pool_create_buffer(pool,0,24,16,24*4,WL_SHM_FORMAT_ARGB8888),0,0);
            wl_surface_damage(image,0,0,24,16);
            wl_surface_commit(image);
            wl_shm_pool_destroy(pool);
        }else if(cmd=='r'){
            assert(pointer);
            wl_pointer_release(pointer);
            pointer=NULL;
        }else{
            assert(!pointer && (cmd=='a' || cmd=='b'));
            pointer=wl_seat_get_pointer(seat);
            wl_pointer_add_listener(pointer,&events,NULL);
        }
        // A title change acknowledges the preceding resource change on the same connection.
        char title[]={(char)cmd,0};
        xdg_toplevel_set_title(windows[0].top,title);
    }
    assert(!"lost display during pointer test");
}
int main(int argc,char **argv){
    confinement_test=argc==2 && !strcmp(argv[1],"confine");
    pointer_test=argc==2 && !strcmp(argv[1],"pointer-lifecycle");
    setvbuf(stdout,NULL,_IONBF,0);
    display=wl_display_connect("tuxintosh-0");assert(display);
    struct wl_registry* registry=wl_display_get_registry(display);
    wl_registry_add_listener(registry,&registry_listener,NULL);
    assert(wl_display_roundtrip(display)>=0);
    assert(comp && shell && shm && seat && constraints && manager);
    xdg_wm_base_add_listener(shell,&pong,NULL);
    if(argc==2 && !strcmp(argv[1],"callback")){
        new_window(0);
        while(!windows[0].mapped)assert(wl_display_dispatch(display)>=0);
        draw_frame(NULL,NULL,0);
        while(!done)assert(wl_display_dispatch(display)>=0);
        wl_display_disconnect(display);
        return 0;
    }
    if(pointer_test){
        pointer_lifecycle();
        wl_display_disconnect(display);
        return 0;
    }
    pointer=wl_seat_get_pointer(seat);
    wl_pointer_add_listener(pointer,&events_pointer,NULL);
    clipboard=wl_data_device_manager_get_data_device(device_manager,seat);
    wl_data_device_add_listener(clipboard,&device_events,NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat),&keyboard_events,NULL);
    relative=zwp_relative_pointer_manager_v1_get_relative_pointer(manager,pointer);
    zwp_relative_pointer_v1_add_listener(relative,&motion,NULL);
    if(argc==2 && !strcmp(argv[1],"actions")){
        new_window(0);new_window(1);
        struct xdg_toplevel* top=windows->top;
        for(;;){
            assert(wl_display_roundtrip(display)>=0);
            if(done)break;
            int cmd=getchar();
            if(cmd==EOF)break;
            if(cmd=='m')xdg_toplevel_set_minimized(top);
            if(cmd=='f')xdg_toplevel_set_fullscreen(top,NULL);
            if(cmd=='n')xdg_toplevel_unset_fullscreen(top);
            if(cmd=='z')xdg_toplevel_set_maximized(top);
            if(cmd=='r')xdg_toplevel_unset_maximized(top);
            if(cmd=='c'){
                zxdg_toplevel_decoration_v1_destroy(windows[1].frame);
                xdg_toplevel_destroy(windows[1].top);
                xdg_surface_destroy(windows[1].xdg);
                wl_surface_destroy(windows[1].surface);
            }
            if(cmd=='q')break;
        }
        wl_display_disconnect(display);
        return 0;
    }
    new_window(0);new_window(1);if(!confinement_test)new_window(2);
    windows[3].surface=wl_compositor_create_surface(comp);
    struct wl_subsurface* sub=wl_subcompositor_get_subsurface(subcomp,windows[3].surface,windows[1].surface);
    wl_subsurface_set_position(sub,13,17);
    on_configure(&windows[3],NULL,0);
    wl_surface_commit(windows[1].surface);
    if(confinement_test){
        struct wl_region* region=wl_compositor_create_region(comp);
        wl_region_add(region,10,20,40,30);
        struct zwp_confined_pointer_v1* confinement=zwp_pointer_constraints_v1_confine_pointer(
            constraints,windows[1].surface,pointer,region,ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
        zwp_confined_pointer_v1_add_listener(confinement,&confine_events,NULL);
        wl_region_destroy(region);
    }else{
        grab=zwp_pointer_constraints_v1_lock_pointer(constraints,windows->surface,pointer,NULL,ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        zwp_locked_pointer_v1_add_listener(grab,&lock_events,NULL);
    }
    while(!done)assert(wl_display_dispatch(display)>=0);
    wl_display_disconnect(display);return 0;
}

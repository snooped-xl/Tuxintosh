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
    struct xdg_popup* popup;
    int mapped;
} windows[4];
static int locked,done;
static void bind_global(void* ptr,struct wl_registry* r,uint32_t n,const char* iface,uint32_t v){
    (void)ptr;(void)v;
#define BIND(target,protocol) if(!strcmp(iface,#protocol))target=wl_registry_bind(r,n,&protocol##_interface,1)
    BIND(comp,wl_compositor);
    BIND(activation,xdg_activation_v1);
    BIND(decorations,zxdg_decoration_manager_v1);
    BIND(shm,wl_shm);
    BIND(subcomp,wl_subcompositor);
    BIND(seat,wl_seat);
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
static void on_configure(void* ptr,struct xdg_surface* x,uint32_t serial){
    struct Window* w=ptr;
    if(x)xdg_surface_ack_configure(x,serial);
    if(w->mapped)return;
    int fd=memfd_create("fixture",MFD_CLOEXEC);assert(fd>=0);
    int width=w==windows+2?60:180,height=w==windows+2?40:110;
    int size=width*height*4;
    assert(!ftruncate(fd,size));
    int* data=mmap(NULL,size,PROT_WRITE,MAP_SHARED,fd,0);assert(data!=MAP_FAILED);
    for(int i=0;i<size/4;i++)data[i]=0xff001122+(w-windows)*0x200000;
    munmap(data,size);
    struct wl_shm_pool* pool=wl_shm_create_pool(shm,fd,size);close(fd);
    struct wl_buffer* buf=wl_shm_pool_create_buffer(pool,0,width,height,width*4,WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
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
static void delta(void* data,struct zwp_relative_pointer_v1* p,uint32_t hi,uint32_t lo,wl_fixed_t x,wl_fixed_t y,wl_fixed_t ux,wl_fixed_t uy){
    (void)data;(void)p;(void)hi;(void)lo;
    assert(locked && x==ux && y==uy);
    printf("delta %.2f %.2f\n",wl_fixed_to_double(x),wl_fixed_to_double(y));
    xdg_toplevel_set_title(windows->top,"Retitled");
}
static const struct zwp_relative_pointer_v1_listener motion={delta};
#include "selection.inc"
int main(void){
    setvbuf(stdout,NULL,_IONBF,0);
    display=wl_display_connect("apfelkern-0");assert(display);
    struct wl_registry* registry=wl_display_get_registry(display);
    wl_registry_add_listener(registry,&registry_listener,NULL);
    assert(wl_display_roundtrip(display)>=0);
    assert(comp && shell && shm && seat && constraints && manager);
    xdg_wm_base_add_listener(shell,&pong,NULL);
    pointer=wl_seat_get_pointer(seat);
    clipboard=wl_data_device_manager_get_data_device(device_manager,seat);
    wl_data_device_add_listener(clipboard,&device_events,NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat),&keyboard_events,NULL);
    relative=zwp_relative_pointer_manager_v1_get_relative_pointer(manager,pointer);
    zwp_relative_pointer_v1_add_listener(relative,&motion,NULL);
    new_window(0);new_window(1);new_window(2);
    windows[3].surface=wl_compositor_create_surface(comp);
    struct wl_subsurface* sub=wl_subcompositor_get_subsurface(subcomp,windows[3].surface,windows[1].surface);
    wl_subsurface_set_position(sub,13,17);
    on_configure(&windows[3],NULL,0);
    wl_surface_commit(windows[1].surface);
    grab=zwp_pointer_constraints_v1_lock_pointer(constraints,windows->surface,pointer,NULL,ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
    zwp_locked_pointer_v1_add_listener(grab,&lock_events,NULL);
    while(!done)assert(wl_display_dispatch(display)>=0);
    wl_display_disconnect(display);return 0;
}

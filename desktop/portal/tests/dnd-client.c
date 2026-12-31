// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic Wayland v3 client testing wl_data_device_manager v3 drag-and-drop
// (with source actions, drag icon, offer negotiation, drop, finish, null-source
// drag) and spontaneous focused selection with whitespace MIME parameters.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include "xdg-shell-client.h"

static struct wl_display* display;
static struct wl_compositor* comp;
static struct wl_shm* shm;
static struct wl_seat* seat;
static struct wl_pointer* pointer;
static struct xdg_wm_base* shell;
static struct wl_data_device_manager* ddm;
static struct wl_data_device* data_device;
static uint32_t ddm_version;
static uint32_t last_button_serial;

static struct wl_surface* main_surface;
static struct xdg_surface* main_xdg;
static struct xdg_toplevel* main_top;
static int mapped;

static struct wl_data_offer* active_offer;
static uint32_t offer_source_actions;
static uint32_t offer_action;
static int got_enter, got_motion, got_drop, got_leave;
static int got_drop_performed, got_dnd_finished, got_cancelled;
static uint32_t source_action;
static char received_payload[128];

static struct wl_buffer* make_buffer(int w, int h) {
    int fd = memfd_create("dnd-buf", MFD_CLOEXEC);
    assert(fd >= 0);
    int stride = w * 4;
    int size = stride * h;
    assert(ftruncate(fd, size) == 0);
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer* buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void on_ping(void* d, struct xdg_wm_base* wm, uint32_t s) { (void)d; xdg_wm_base_pong(wm, s); }
static const struct xdg_wm_base_listener wm_listener = { on_ping };

static void on_xdg_configure(void* d, struct xdg_surface* x, uint32_t serial) {
    (void)d;
    xdg_surface_ack_configure(x, serial);
    if (mapped) return;
    struct wl_buffer* buf = make_buffer(180, 110);
    wl_surface_attach(main_surface, buf, 0, 0);
    wl_surface_damage(main_surface, 0, 0, 180, 110);
    wl_surface_commit(main_surface);
    mapped = 1;
}
static const struct xdg_surface_listener xdg_listener = { on_xdg_configure };

static void top_configure(void* d, struct xdg_toplevel* t, int32_t w, int32_t h, struct wl_array* s) {
    (void)d; (void)t; (void)w; (void)h; (void)s;
}
static void top_close(void* d, struct xdg_toplevel* t) { (void)d; (void)t; }
static const struct xdg_toplevel_listener top_listener = { top_configure, top_close };

static void ptr_enter(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* surf, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)s; (void)surf; (void)x; (void)y;
}
static void ptr_leave(void* d, struct wl_pointer* p, uint32_t s, struct wl_surface* surf) {
    (void)d; (void)p; (void)s; (void)surf;
}
static void ptr_motion(void* d, struct wl_pointer* p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)p; (void)t; (void)x; (void)y;
}
static void ptr_button(void* d, struct wl_pointer* p, uint32_t serial, uint32_t t, uint32_t btn, uint32_t state) {
    (void)d; (void)p; (void)t; (void)btn; (void)state;
    last_button_serial = serial;
}
static void ptr_axis(void* d, struct wl_pointer* p, uint32_t t, uint32_t a, wl_fixed_t v) {
    (void)d; (void)p; (void)t; (void)a; (void)v;
}
static void ptr_frame(void* d, struct wl_pointer* p) { (void)d; (void)p; }
static void ptr_axis_source(void* d, struct wl_pointer* p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void* d, struct wl_pointer* p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void ptr_axis_discrete(void* d, struct wl_pointer* p, uint32_t a, int32_t s) { (void)d; (void)p; (void)a; (void)s; }
static const struct wl_pointer_listener ptr_listener = {
    ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
    ptr_frame, ptr_axis_source, ptr_axis_stop, ptr_axis_discrete
};

static void seat_caps(void* d, struct wl_seat* s, uint32_t caps) {
    (void)d;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &ptr_listener, NULL);
    }
}
static void seat_name(void* d, struct wl_seat* s, const char* n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = { seat_caps, seat_name };

// ---- wl_data_offer ----
static void offer_mime(void* d, struct wl_data_offer* o, const char* mime) { (void)d; (void)o; (void)mime; }
static void offer_src_actions(void* d, struct wl_data_offer* o, uint32_t actions) {
    (void)d; (void)o; offer_source_actions = actions;
}
static void offer_act(void* d, struct wl_data_offer* o, uint32_t action) {
    (void)d; (void)o; offer_action = action;
}
static const struct wl_data_offer_listener offer_listener = {
    offer_mime, offer_src_actions, offer_act
};

// ---- wl_data_source ----
static void src_target(void* d, struct wl_data_source* s, const char* mime) { (void)d; (void)s; (void)mime; }
static void src_send(void* d, struct wl_data_source* s, const char* mime, int32_t fd) {
    (void)s; (void)mime;
    const char* text = d ? (const char*)d : "drag-payload";
    ssize_t n = write(fd, text, strlen(text));
    assert(n == (ssize_t)strlen(text));
    close(fd);
}
static void src_cancelled(void* d, struct wl_data_source* s) { (void)d; (void)s; got_cancelled++; }
static void src_drop_performed(void* d, struct wl_data_source* s) { (void)d; (void)s; got_drop_performed++; }
static void src_dnd_finished(void* d, struct wl_data_source* s) { (void)d; (void)s; got_dnd_finished++; }
static void src_action(void* d, struct wl_data_source* s, uint32_t action) { (void)d; (void)s; source_action = action; }
static const struct wl_data_source_listener source_listener = {
    src_target, src_send, src_cancelled, src_drop_performed, src_dnd_finished, src_action
};

// ---- wl_data_device ----
static void dev_offer(void* d, struct wl_data_device* dev, struct wl_data_offer* id) {
    (void)d; (void)dev;
    active_offer = id;
    wl_data_offer_add_listener(id, &offer_listener, NULL);
}
static void dev_enter(void* d, struct wl_data_device* dev, uint32_t serial,
                      struct wl_surface* surf, wl_fixed_t x, wl_fixed_t y,
                      struct wl_data_offer* offer) {
    (void)d; (void)dev; (void)surf; (void)x; (void)y;
    got_enter++;
    if (offer) {
        wl_data_offer_accept(offer, serial, "text/plain; charset=utf-8");
        wl_data_offer_set_actions(offer,
            WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE,
            WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
    }
}
static void dev_leave(void* d, struct wl_data_device* dev) { (void)d; (void)dev; got_leave++; }
static void dev_motion(void* d, struct wl_data_device* dev, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
    (void)d; (void)dev; (void)t; (void)x; (void)y; got_motion++;
}
static void dev_drop(void* d, struct wl_data_device* dev) {
    (void)d; (void)dev;
    got_drop++;
    if (active_offer) {
        int fds[2];
        assert(pipe2(fds, O_CLOEXEC) == 0);
        wl_data_offer_receive(active_offer, "text/plain; charset=utf-8", fds[1]);
        close(fds[1]);
        wl_display_roundtrip(display);
        ssize_t n = read(fds[0], received_payload, sizeof(received_payload) - 1);
        assert(n > 0);
        received_payload[n] = '\0';
        close(fds[0]);
        wl_data_offer_finish(active_offer);
        wl_data_offer_destroy(active_offer);
        active_offer = NULL;
    }
}
static void dev_selection(void* d, struct wl_data_device* dev, struct wl_data_offer* id) {
    (void)d; (void)dev;
    if (id) wl_data_offer_destroy(id);
}
static const struct wl_data_device_listener dev_listener = {
    dev_offer, dev_enter, dev_leave, dev_motion, dev_drop, dev_selection
};

static void on_global(void* d, struct wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    (void)d;
    if (!strcmp(iface, "wl_compositor")) comp = wl_registry_bind(r, name, &wl_compositor_interface, 1);
    else if (!strcmp(iface, "wl_shm")) shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (!strcmp(iface, "wl_seat")) {
        seat = wl_registry_bind(r, name, &wl_seat_interface, ver < 5 ? ver : 5);
        wl_seat_add_listener(seat, &seat_listener, NULL);
    } else if (!strcmp(iface, "xdg_wm_base")) {
        shell = wl_registry_bind(r, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(shell, &wm_listener, NULL);
    } else if (!strcmp(iface, "wl_data_device_manager")) {
        ddm_version = ver;
        ddm = wl_registry_bind(r, name, &wl_data_device_manager_interface, ver < 3 ? ver : 3);
    }
}
static void on_global_remove(void* d, struct wl_registry* r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener reg_listener = { on_global, on_global_remove };

int main(void) {
    display = wl_display_connect(NULL);
    assert(display);
    struct wl_registry* reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &reg_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    assert(comp && shm && seat && shell && ddm);
    assert(ddm_version >= 3);

    data_device = wl_data_device_manager_get_data_device(ddm, seat);
    wl_data_device_add_listener(data_device, &dev_listener, NULL);

    main_surface = wl_compositor_create_surface(comp);
    main_xdg = xdg_wm_base_get_xdg_surface(shell, main_surface);
    xdg_surface_add_listener(main_xdg, &xdg_listener, NULL);
    main_top = xdg_surface_get_toplevel(main_xdg);
    xdg_toplevel_add_listener(main_top, &top_listener, NULL);
    xdg_toplevel_set_title(main_top, "DNDv3");
    wl_surface_commit(main_surface);
    wl_display_roundtrip(display);
    assert(mapped);
    wl_display_roundtrip(display);

    // Command loop driven by Python test harness on stdin while continuously
    // dispatching Wayland events.
    int wl_fd = wl_display_get_fd(display);
    struct wl_data_source* current_src = NULL;
    struct wl_surface* icon_surface = NULL;
    for (;;) {
        while (wl_display_prepare_read(display) != 0)
            wl_display_dispatch_pending(display);
        wl_display_flush(display);
        struct pollfd pfds[2] = {
            { .fd = STDIN_FILENO, .events = POLLIN },
            { .fd = wl_fd, .events = POLLIN },
        };
        if (poll(pfds, 2, -1) < 0) {
            wl_display_cancel_read(display);
            break;
        }
        if (pfds[1].revents & POLLIN) {
            if (wl_display_read_events(display) < 0) break;
            wl_display_dispatch_pending(display);
        } else {
            wl_display_cancel_read(display);
        }
        if (!(pfds[0].revents & (POLLIN | POLLHUP))) continue;
        unsigned char c = 0;
        ssize_t got = read(STDIN_FILENO, &c, 1);
        if (got <= 0) break;
        int ch = c;
        if (ch == 'd') {
            // Full v3 DND with source, set_actions, and icon surface (Chromium/Brave flow).
            current_src = wl_data_device_manager_create_data_source(ddm);
            wl_data_source_add_listener(current_src, &source_listener, (void*)"hello-v3-dnd");
            wl_data_source_offer(current_src, "text/plain; charset=utf-8");
            wl_data_source_set_actions(current_src,
                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY | WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);
            icon_surface = wl_compositor_create_surface(comp);
            struct wl_buffer* ibuf = make_buffer(16, 16);
            wl_surface_attach(icon_surface, ibuf, 0, 0);
            wl_surface_commit(icon_surface);
            wl_data_device_start_drag(data_device, current_src, main_surface, icon_surface, last_button_serial);
            wl_display_roundtrip(display);
            assert(wl_display_get_error(display) == 0);
            puts("DRAG_STARTED");
            fflush(stdout);
        } else if (ch == 'i') {
            // Destroy drag icon mid-drag (must never crash compositor or client).
            if (icon_surface) {
                wl_surface_destroy(icon_surface);
                icon_surface = NULL;
            }
            wl_display_roundtrip(display);
            assert(wl_display_get_error(display) == 0);
            puts("ICON_DESTROYED");
            fflush(stdout);
        } else if (ch == 'p') {
            wl_display_roundtrip(display);
            assert(wl_display_get_error(display) == 0);
            printf("STATE enter=%d motion=%d drop=%d leave=%d perf=%d fin=%d cancel=%d sact=%u oact=%u srcacts=%u payload=%s\n",
                   got_enter, got_motion, got_drop, got_leave,
                   got_drop_performed, got_dnd_finished, got_cancelled,
                   source_action, offer_action, offer_source_actions, received_payload);
            fflush(stdout);
            if (current_src) { wl_data_source_destroy(current_src); current_src = NULL; }
        } else if (ch == 'n') {
            // Null-source internal drag.
            got_enter = got_motion = got_drop = got_leave = 0;
            wl_data_device_start_drag(data_device, NULL, main_surface, NULL, last_button_serial);
            wl_display_roundtrip(display);
            assert(wl_display_get_error(display) == 0);
            puts("NULL_DRAG_STARTED");
            fflush(stdout);
        } else if (ch == 's') {
            // Spontaneous focused set_selection with whitespace MIME parameter (KeePassXC flow).
            struct wl_data_source* sel = wl_data_device_manager_create_data_source(ddm);
            wl_data_source_add_listener(sel, &source_listener, (void*)"spontaneous-secret-42");
            wl_data_source_offer(sel, "text/plain; charset=utf-8");
            wl_data_device_set_selection(data_device, sel, last_button_serial);
            wl_display_roundtrip(display);
            assert(wl_display_get_error(display) == 0);
            puts("SELECTION_SET");
            fflush(stdout);
        } else if (ch == 'q') {
            break;
        }
    }
    wl_data_device_release(data_device);
    wl_display_roundtrip(display);
    assert(wl_display_get_error(display) == 0);
    return 0;
}

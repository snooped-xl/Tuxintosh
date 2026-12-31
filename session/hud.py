#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Single-instance Liquid Glass floating HUD overlay for Tuxintosh hardware hotkeys.

Listens on $XDG_RUNTIME_DIR/tuxintosh-hud.sock (AF_UNIX SOCK_DGRAM) so rapid
key presses smoothly animate a single frosted-glass capsule in place with zero
stacking or doubling, and exits cleanly after 45 seconds of inactivity.
"""
import ctypes as c
import json
import math
import os
from pathlib import Path
import signal
import socket
import sys
import time

ACCENTS = {
    "blue":   (0.24, 0.62, 1.00),
    "cyan":   (0.22, 0.82, 0.96),
    "green":  (0.20, 0.84, 0.56),
    "amber":  (1.00, 0.72, 0.24),
    "orange": (1.00, 0.48, 0.22),
    "red":    (1.00, 0.34, 0.38),
    "purple": (0.74, 0.48, 1.00),
    "white":  (0.94, 0.96, 1.00),
}

HUD_W = 316
HUD_H = 88
PILL_W = 280
PILL_H = 60
IDLE_EXIT_SEC = 45.0
HOLD_SEC = 1.45
FADE_IN_SEC = 0.17
FADE_OUT_SEC = 0.24


def hud_socket_path(env=None):
    src = env if env is not None else os.environ
    runtime = src.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return str(Path(runtime) / "tuxintosh-hud.sock")


def _rounded_rect(ctx, x, y, w, h, r):
    r = min(r, w * 0.5, h * 0.5)
    ctx.new_sub_path()
    ctx.arc(x + w - r, y + r, r, -math.pi * 0.5, 0.0)
    ctx.arc(x + w - r, y + h - r, r, 0.0, math.pi * 0.5)
    ctx.arc(x + r, y + h - r, r, math.pi * 0.5, math.pi)
    ctx.arc(x + r, y + r, r, math.pi, math.pi * 1.5)
    ctx.close_path()


def _draw_icon(ctx, icon, cx, cy, level, muted, accent, phase, pulse):
    r, g, b = accent
    scale = 1.0 + 0.11 * pulse
    ctx.save()
    ctx.translate(cx, cy)
    ctx.scale(scale, scale)
    ctx.set_line_cap(1)   # CAIRO_LINE_CAP_ROUND
    ctx.set_line_join(1)  # CAIRO_LINE_JOIN_ROUND

    if icon == "volume":
        # Speaker body
        ctx.set_source_rgba(0.97, 0.98, 1.0, 0.96)
        ctx.move_to(-10.0, -3.5)
        ctx.line_to(-5.5, -3.5)
        ctx.line_to(-0.2, -8.2)
        ctx.line_to(-0.2, 8.2)
        ctx.line_to(-5.5, 3.5)
        ctx.line_to(-10.0, 3.5)
        ctx.close_path()
        ctx.fill()
        if muted or (level is not None and level <= 0.005):
            ctx.set_source_rgba(1.0, 0.36, 0.40, 0.98)
            ctx.set_line_width(2.2)
            ctx.move_to(3.4, -4.4)
            ctx.line_to(10.6, 4.4)
            ctx.move_to(10.6, -4.4)
            ctx.line_to(3.4, 4.4)
            ctx.stroke()
        else:
            lvl = 0.65 if level is None else level
            ctx.set_line_width(1.9)
            for idx, (rad, thresh) in enumerate(((4.2, 0.04), (7.6, 0.36), (11.0, 0.68))):
                active = lvl >= thresh
                wave_a = (0.95 if active else 0.22)
                if active:
                    ctx.set_source_rgba(0.60 + 0.40 * r, 0.60 + 0.40 * g, 0.60 + 0.40 * b, wave_a)
                else:
                    ctx.set_source_rgba(1.0, 1.0, 1.0, wave_a)
                span = 0.62 + 0.06 * idx + (0.04 * pulse if active else 0.0)
                ctx.new_sub_path()
                ctx.arc(-0.5, 0.0, rad, -span, span)
                ctx.stroke()

    elif icon == "mic":
        # Studio microphone capsule + cradle
        ctx.set_source_rgba(0.97, 0.98, 1.0, 0.95)
        _rounded_rect(ctx, -3.6, -9.5, 7.2, 11.4, 3.6)
        ctx.fill()
        ctx.set_line_width(1.9)
        ctx.new_sub_path()
        ctx.arc(0.0, -1.0, 6.6, 0.15, math.pi - 0.15)
        ctx.stroke()
        ctx.move_to(0.0, 5.6)
        ctx.line_to(0.0, 9.5)
        ctx.move_to(-3.8, 9.5)
        ctx.line_to(3.8, 9.5)
        ctx.stroke()
        if muted:
            ctx.set_source_rgba(1.0, 0.36, 0.40, 0.98)
            ctx.set_line_width(2.3)
            ctx.move_to(-8.8, -8.8)
            ctx.line_to(8.8, 8.8)
            ctx.stroke()

    elif icon == "brightness":
        lvl = 1.0 if level is None else level
        rot = lvl * 1.25
        # Soft warm solar halo
        ctx.set_source_rgba(1.0, 0.86, 0.48, 0.18 + 0.20 * lvl)
        ctx.arc(0.0, 0.0, 12.0, 0.0, math.tau)
        ctx.fill()
        # Rotating rays
        ctx.save()
        ctx.rotate(rot)
        ctx.set_source_rgba(1.0, 0.96, 0.86, 0.96)
        ctx.set_line_width(2.0)
        ray_out = 9.0 + 2.4 * lvl
        for i in range(8):
            ang = i * (math.tau / 8.0)
            ca, sa = math.cos(ang), math.sin(ang)
            ctx.move_to(ca * 6.5, sa * 6.5)
            ctx.line_to(ca * ray_out, sa * ray_out)
        ctx.stroke()
        ctx.restore()
        # Center disc
        ctx.set_source_rgba(1.0, 0.98, 0.92, 0.98)
        ctx.arc(0.0, 0.0, 4.4, 0.0, math.tau)
        ctx.fill()

    elif icon == "touchpad":
        # Rounded trackpad outline + click-bar divider
        ctx.set_source_rgba(0.96, 0.98, 1.0, 0.94)
        ctx.set_line_width(1.85)
        _rounded_rect(ctx, -10.0, -7.8, 20.0, 15.6, 3.2)
        ctx.stroke()
        ctx.set_line_width(1.3)
        ctx.set_source_rgba(0.96, 0.98, 1.0, 0.55)
        ctx.move_to(-9.5, 3.0)
        ctx.line_to(9.5, 3.0)
        ctx.move_to(0.0, 3.0)
        ctx.line_to(0.0, 7.6)
        ctx.stroke()
        if muted:
            ctx.set_source_rgba(1.0, 0.62, 0.24, 0.98)
            ctx.set_line_width(2.3)
            ctx.move_to(-9.2, -9.2)
            ctx.line_to(9.2, 9.2)
            ctx.stroke()
        else:
            ctx.set_source_rgba(0.24, 0.88, 0.58, 0.98)
            ctx.set_line_width(2.1)
            ctx.move_to(-4.0, -2.2)
            ctx.line_to(-1.2, 0.6)
            ctx.line_to(4.4, -4.8)
            ctx.stroke()

    elif icon == "kbd":
        lvl = 0.5 if level is None else level
        # Illuminated dome + rays
        ctx.set_source_rgba(0.96, 0.98, 1.0, 0.95)
        ctx.set_line_width(2.0)
        ctx.move_to(-9.5, 5.0)
        ctx.line_to(9.5, 5.0)
        ctx.stroke()
        ctx.set_line_width(1.8)
        for idx, ang_deg in enumerate((-150, -120, -90, -60, -30)):
            ang = math.radians(ang_deg)
            ca, sa = math.cos(ang), math.sin(ang)
            lit = lvl > 0.05
            alpha = (0.35 + 0.65 * lvl) if lit else 0.22
            ctx.set_source_rgba(0.65 + 0.35 * r, 0.65 + 0.35 * g, 0.65 + 0.35 * b, alpha)
            r0 = 4.2
            r1 = 7.4 + 3.4 * lvl
            ctx.move_to(ca * r0, 3.8 + sa * r0)
            ctx.line_to(ca * r1, 3.8 + sa * r1)
            ctx.stroke()
        ctx.set_source_rgba(0.96, 0.98, 1.0, 0.95)
        ctx.arc(0.0, 4.8, 2.5, math.pi, math.tau)
        ctx.fill()

    elif icon == "profile":
        # Tachometer arc + animated needle
        lvl = 0.5 if level is None else level
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.24)
        ctx.set_line_width(2.4)
        ctx.new_sub_path()
        ctx.arc(0.0, 2.5, 9.5, math.radians(155), math.radians(385))
        ctx.stroke()
        sweep_end = math.radians(155 + 230 * max(0.08, lvl))
        ctx.set_source_rgba(r, g, b, 0.98)
        ctx.new_sub_path()
        ctx.arc(0.0, 2.5, 9.5, math.radians(155), sweep_end)
        ctx.stroke()
        ang = sweep_end
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.98)
        ctx.set_line_width(2.1)
        ctx.move_to(0.0, 2.5)
        ctx.line_to(math.cos(ang) * 7.2, 2.5 + math.sin(ang) * 7.2)
        ctx.stroke()
        ctx.arc(0.0, 2.5, 2.1, 0.0, math.tau)
        ctx.fill()

    elif icon == "aura":
        # Shimmering 4-point prism star
        ctx.save()
        ctx.rotate(phase * 0.6)
        for idx, col in enumerate(((0.35, 0.78, 1.0), (0.86, 0.45, 1.0), (1.0, 0.52, 0.42))):
            ctx.save()
            ctx.rotate(idx * 0.35)
            ctx.set_source_rgba(col[0], col[1], col[2], 0.55)
            ctx.move_to(0.0, -10.5)
            ctx.line_to(2.6, -2.6)
            ctx.line_to(10.5, 0.0)
            ctx.line_to(2.6, 2.6)
            ctx.line_to(0.0, 10.5)
            ctx.line_to(-2.6, 2.6)
            ctx.line_to(-10.5, 0.0)
            ctx.line_to(-2.6, -2.6)
            ctx.close_path()
            ctx.fill()
            ctx.restore()
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.96)
        ctx.arc(0.0, 0.0, 3.0, 0.0, math.tau)
        ctx.fill()
        ctx.restore()

    else:
        # Crisp emblem diamond (ROG / generic)
        ctx.set_source_rgba(r, g, b, 0.96)
        ctx.set_line_width(2.2)
        ctx.move_to(0.0, -9.2)
        ctx.line_to(9.2, 0.0)
        ctx.line_to(0.0, 9.2)
        ctx.line_to(-9.2, 0.0)
        ctx.close_path()
        ctx.stroke()
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.92)
        ctx.arc(0.0, 0.0, 2.8, 0.0, math.tau)
        ctx.fill()

    ctx.restore()


def _init_layer_shell(win):
    try:
        lib = c.CDLL("libgtk-layer-shell.so.0")
        lib.gtk_layer_is_supported.argtypes = []
        lib.gtk_layer_is_supported.restype = c.c_int
        if not lib.gtk_layer_is_supported():
            return False
        unpack = c.pythonapi.PyCapsule_GetPointer
        unpack.argtypes = (c.py_object, c.c_char_p)
        unpack.restype = c.c_void_p
        handle = unpack(win.__gpointer__, None)
        if not handle:
            return False
        lib.gtk_layer_init_for_window.argtypes = [c.c_void_p]
        lib.gtk_layer_set_namespace.argtypes = [c.c_void_p, c.c_char_p]
        lib.gtk_layer_set_layer.argtypes = [c.c_void_p, c.c_int]
        lib.gtk_layer_set_keyboard_mode.argtypes = [c.c_void_p, c.c_int]
        lib.gtk_layer_set_anchor.argtypes = [c.c_void_p, c.c_int, c.c_int]
        lib.gtk_layer_set_margin.argtypes = [c.c_void_p, c.c_int, c.c_int]
        lib.gtk_layer_init_for_window(handle)
        lib.gtk_layer_set_namespace(handle, b"tuxintosh-hud")
        lib.gtk_layer_set_layer(handle, 3)          # OVERLAY (above fullscreen macOS)
        lib.gtk_layer_set_keyboard_mode(handle, 0)  # NONE (never steals keyboard focus)
        # Anchor bottom-center (edge 3 = GTK_LAYER_SHELL_EDGE_BOTTOM)
        lib.gtk_layer_set_anchor(handle, 3, 1)
        lib.gtk_layer_set_margin(handle, 3, 72)
        return True
    except (OSError, ValueError, AttributeError, TypeError):
        return False


def serve_hud():
    import cairo
    import gi
    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk

    if not Gtk.init_check(None)[0]:
        return 1

    sock_path = hud_socket_path()
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    # Single-instance check: if another daemon is already bound and responsive, exit.
    try:
        sock.sendto(b'{"ping":true}', sock_path)
        sock.close()
        return 0
    except OSError:
        pass
    try:
        os.unlink(sock_path)
    except OSError:
        pass
    try:
        old_umask = os.umask(0o077)
        try:
            sock.bind(sock_path)
        finally:
            os.umask(old_umask)
    except OSError:
        sock.close()
        return 1
    sock.setblocking(False)

    win = Gtk.Window(type=Gtk.WindowType.TOPLEVEL)
    win.set_title("Tuxintosh HUD")
    win.set_decorated(False)
    win.set_resizable(False)
    win.set_skip_taskbar_hint(True)
    win.set_skip_pager_hint(True)
    win.set_accept_focus(False)
    win.set_app_paintable(True)
    win.set_default_size(HUD_W, HUD_H)
    screen = win.get_screen()
    visual = screen.get_rgba_visual()
    if visual is not None:
        win.set_visual(visual)
    _init_layer_shell(win)

    area = Gtk.DrawingArea()
    area.set_size_request(HUD_W, HUD_H)
    win.add(area)

    def make_click_through(_widget):
        win.input_shape_combine_region(cairo.Region())

    win.connect("realize", make_click_through)

    state = {
        "visible": False,
        "icon": "volume",
        "title": "",
        "subtitle": "",
        "note": "",
        "target_level": None,
        "smooth_level": 0.0,
        "muted": False,
        "accent": ACCENTS["blue"],
        "shown_at": 0.0,
        "updated_at": 0.0,
        "pulse": 0.0,
        "phase": 0.0,
        "alpha": 0.0,
        "last_activity": time.monotonic(),
        "anim_id": None,
    }

    def on_draw(_widget, ctx):
        ctx.set_operator(cairo.OPERATOR_SOURCE)
        ctx.set_source_rgba(0.0, 0.0, 0.0, 0.0)
        ctx.paint()
        ctx.set_operator(cairo.OPERATOR_OVER)

        alpha = state["alpha"]
        if alpha <= 0.004:
            return False

        now = time.monotonic()
        enter_t = min(1.0, (now - state["shown_at"]) / FADE_IN_SEC)
        ease_in = 1.0 - (1.0 - enter_t) ** 3
        slide_y = (1.0 - ease_in) * 14.0 + (1.0 - alpha) * 6.0 * (1.0 if enter_t >= 1.0 else 0.0)
        scale = 0.94 + 0.06 * ease_in

        px = (HUD_W - PILL_W) * 0.5
        py = (HUD_H - PILL_H) * 0.5 + slide_y
        radius = PILL_H * 0.5
        ar, ag, ab = state["accent"]

        ctx.save()
        ctx.translate(HUD_W * 0.5, HUD_H * 0.5)
        ctx.scale(scale, scale)
        ctx.translate(-HUD_W * 0.5, -HUD_H * 0.5)

        # 1. Soft layered ambient shadow
        for spread, s_alpha in ((9.0, 0.10), (5.0, 0.16), (2.0, 0.22)):
            _rounded_rect(ctx, px - spread * 0.35, py + spread * 0.45,
                          PILL_W + spread * 0.7, PILL_H + spread * 0.4, radius + spread * 0.3)
            ctx.set_source_rgba(0.0, 0.0, 0.0, s_alpha * alpha)
            ctx.fill()

        # 2. Frosted dark obsidian Liquid Glass pill body
        ctx.save()
        _rounded_rect(ctx, px, py, PILL_W, PILL_H, radius)
        ctx.clip()

        bg = cairo.LinearGradient(px, py, px, py + PILL_H)
        bg.add_color_stop_rgba(0.0, 0.13, 0.15, 0.21, 0.80 * alpha)
        bg.add_color_stop_rgba(0.55, 0.08, 0.10, 0.15, 0.86 * alpha)
        bg.add_color_stop_rgba(1.0, 0.06, 0.08, 0.12, 0.90 * alpha)
        ctx.set_source(bg)
        ctx.paint()

        # Subtle Liquid Glass ambient color wash behind left icon medallion
        wash = cairo.RadialGradient(px + 34.0, py + PILL_H * 0.5, 4.0,
                                    px + 34.0, py + PILL_H * 0.5, 82.0)
        wash.add_color_stop_rgba(0.0, ar, ag, ab, 0.26 * alpha)
        wash.add_color_stop_rgba(1.0, ar, ag, ab, 0.0)
        ctx.set_source(wash)
        ctx.paint()

        # Top Liquid Glass specular refraction sheen
        sheen = cairo.LinearGradient(px, py, px, py + PILL_H * 0.52)
        sheen.add_color_stop_rgba(0.0, 1.0, 1.0, 1.0, 0.20 * alpha)
        sheen.add_color_stop_rgba(0.45, 0.90, 0.95, 1.0, 0.06 * alpha)
        sheen.add_color_stop_rgba(1.0, 1.0, 1.0, 1.0, 0.0)
        ctx.set_source(sheen)
        ctx.rectangle(px, py, PILL_W, PILL_H * 0.52)
        ctx.fill()
        ctx.restore()

        # 3. Crisp specular glass rim border
        _rounded_rect(ctx, px + 0.5, py + 0.5, PILL_W - 1.0, PILL_H - 1.0, radius - 0.5)
        rim = cairo.LinearGradient(px, py, px, py + PILL_H)
        rim.add_color_stop_rgba(0.0, 1.0, 1.0, 1.0, 0.42 * alpha)
        rim.add_color_stop_rgba(0.35, 0.85, 0.92, 1.0, 0.16 * alpha)
        rim.add_color_stop_rgba(1.0, 1.0, 1.0, 1.0, 0.10 * alpha)
        ctx.set_source(rim)
        ctx.set_line_width(1.1)
        ctx.stroke()

        # 4. Left frosted glass icon medallion
        icx = px + 32.0
        icy = py + PILL_H * 0.5
        ctx.arc(icx, icy, 20.0, 0.0, math.tau)
        med = cairo.LinearGradient(icx, icy - 20.0, icx, icy + 20.0)
        med.add_color_stop_rgba(0.0, 1.0, 1.0, 1.0, 0.16 * alpha)
        med.add_color_stop_rgba(1.0, 1.0, 1.0, 1.0, 0.05 * alpha)
        ctx.set_source(med)
        ctx.fill_preserve()
        ctx.set_source_rgba(1.0, 1.0, 1.0, 0.22 * alpha)
        ctx.set_line_width(0.9)
        ctx.stroke()

        ctx.save()
        ctx.push_group()
        _draw_icon(ctx, state["icon"], icx, icy, state["smooth_level"] if state["target_level"] is not None else None,
                   state["muted"], state["accent"], state["phase"], state["pulse"])
        ctx.pop_group_to_source()
        ctx.paint_with_alpha(alpha)
        ctx.restore()

        # 5. Title + Value + Liquid Glass progress bar (or status line)
        tx = px + 62.0
        tw = PILL_W - 82.0
        has_bar = state["target_level"] is not None

        ctx.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
        ctx.set_font_size(12.5)
        ctx.set_source_rgba(0.96, 0.97, 1.0, 0.95 * alpha)
        title_y = py + (24.0 if has_bar else 27.0)
        ctx.move_to(tx, title_y)
        ctx.show_text(state["title"][:28])

        sub = state["subtitle"][:20]
        if sub:
            ctx.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
            ctx.set_font_size(12.0)
            ext = ctx.text_extents(sub)
            ctx.set_source_rgba(0.76 + 0.24 * ar, 0.76 + 0.24 * ag, 0.76 + 0.24 * ab, 0.95 * alpha)
            ctx.move_to(tx + tw - ext.width - ext.x_bearing, title_y)
            ctx.show_text(sub)

        if has_bar:
            bar_y = py + 35.0
            bar_h = 7.0
            # Recessed glass track
            _rounded_rect(ctx, tx, bar_y, tw, bar_h, bar_h * 0.5)
            ctx.set_source_rgba(1.0, 1.0, 1.0, 0.14 * alpha)
            ctx.fill()
            # Glowing Liquid Glass fill
            lvl = max(0.0, min(1.0, state["smooth_level"]))
            fill_w = max(bar_h, tw * lvl) if lvl > 0.005 else 0.0
            if fill_w > 0.0:
                _rounded_rect(ctx, tx, bar_y, fill_w, bar_h, bar_h * 0.5)
                if state["muted"]:
                    ctx.set_source_rgba(1.0, 0.36, 0.40, 0.75 * alpha)
                else:
                    fg = cairo.LinearGradient(tx, bar_y, tx + tw, bar_y)
                    fg.add_color_stop_rgba(0.0, ar * 0.85, ag * 0.85, ab * 0.95, 0.92 * alpha)
                    fg.add_color_stop_rgba(1.0, min(1.0, ar + 0.28), min(1.0, ag + 0.28), min(1.0, ab + 0.22), 0.98 * alpha)
                    ctx.set_source(fg)
                ctx.fill()
                # Subtle glass top highlight along filled bar
                _rounded_rect(ctx, tx + 1.5, bar_y + 0.9, max(0.0, fill_w - 3.0), 2.1, 1.0)
                ctx.set_source_rgba(1.0, 1.0, 1.0, 0.38 * alpha)
                ctx.fill()
            if state["note"]:
                ctx.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_NORMAL)
                ctx.set_font_size(9.5)
                ctx.set_source_rgba(0.75, 0.80, 0.90, 0.72 * alpha)
                ctx.move_to(tx, py + 53.0)
                ctx.show_text(state["note"][:34])
        elif state["note"]:
            ctx.select_font_face("Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_NORMAL)
            ctx.set_font_size(11.0)
            ctx.set_source_rgba(0.76, 0.82, 0.92, 0.82 * alpha)
            ctx.move_to(tx, py + 44.0)
            ctx.show_text(state["note"][:34])

        ctx.restore()
        return False

    area.connect("draw", on_draw)

    def anim_tick():
        now = time.monotonic()
        dt_update = now - state["updated_at"]
        enter_t = min(1.0, (now - state["shown_at"]) / FADE_IN_SEC)
        if dt_update <= HOLD_SEC:
            state["alpha"] = 1.0 - (1.0 - enter_t) ** 3
        else:
            out_t = min(1.0, (dt_update - HOLD_SEC) / FADE_OUT_SEC)
            state["alpha"] = max(0.0, (1.0 - out_t) ** 2)
            if out_t >= 1.0:
                state["visible"] = False
                state["anim_id"] = None
                win.hide()
                return False

        if state["target_level"] is not None:
            diff = state["target_level"] - state["smooth_level"]
            if abs(diff) < 0.002:
                state["smooth_level"] = state["target_level"]
            else:
                state["smooth_level"] += diff * 0.30
        state["pulse"] *= 0.82
        if state["pulse"] < 0.01:
            state["pulse"] = 0.0
        state["phase"] += 0.08
        area.queue_draw()
        return True

    def ensure_anim():
        if state["anim_id"] is None:
            state["anim_id"] = GLib.timeout_add(16, anim_tick)

    def on_socket(_source, _cond):
        while True:
            try:
                raw = sock.recv(4096)
            except BlockingIOError:
                break
            except OSError:
                return False
            if not raw:
                break
            try:
                msg = json.loads(raw.decode("utf-8", "replace"))
            except ValueError:
                continue
            if not isinstance(msg, dict) or msg.get("ping"):
                continue
            now = time.monotonic()
            state["last_activity"] = now
            was_visible = state["visible"]
            state["icon"] = str(msg.get("icon") or "volume")[:24]
            state["title"] = str(msg.get("title") or "")[:40]
            state["subtitle"] = str(msg.get("subtitle") or "")[:24]
            state["note"] = str(msg.get("note") or "")[:48]
            state["muted"] = bool(msg.get("muted", False))
            accent_name = str(msg.get("accent") or "blue")
            state["accent"] = ACCENTS.get(accent_name, ACCENTS["blue"])
            lvl = msg.get("level")
            if isinstance(lvl, (int, float)):
                clamped = max(0.0, min(1.0, float(lvl)))
                if not was_visible or state["target_level"] is None:
                    state["smooth_level"] = clamped
                state["target_level"] = clamped
            else:
                state["target_level"] = None
            state["updated_at"] = now
            state["pulse"] = 1.0
            if not was_visible:
                state["shown_at"] = now
                state["visible"] = True
                win.show_all()
                make_click_through(win)
            ensure_anim()
            area.queue_draw()
        return True

    def idle_check():
        if not state["visible"] and (time.monotonic() - state["last_activity"]) >= IDLE_EXIT_SEC:
            Gtk.main_quit()
            return False
        return True

    GLib.io_add_watch(sock.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN, on_socket)
    GLib.timeout_add_seconds(5, idle_check)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGTERM, Gtk.main_quit)
    GLib.unix_signal_add(GLib.PRIORITY_DEFAULT, signal.SIGINT, Gtk.main_quit)

    try:
        Gtk.main()
    finally:
        sock.close()
        try:
            os.unlink(sock_path)
        except OSError:
            pass
    return 0


def send_hud(payload, env=None):
    """Send a HUD update to the resident Liquid Glass daemon (spawning it lazily if needed)."""
    import subprocess
    run_env = dict(os.environ)
    if env:
        run_env.update(env)
    sock_path = hud_socket_path(run_env)
    data = json.dumps(payload, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        try:
            s.sendto(data, sock_path)
            return True
        except OSError:
            pass
        # Lazy-spawn the single-instance daemon
        try:
            subprocess.Popen(
                ["/usr/bin/python3", "-IB", str(Path(__file__).resolve()), "serve"],
                env=run_env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, start_new_session=True,
            )
        except OSError:
            return False
        for _ in range(35):
            time.sleep(0.02)
            try:
                s.sendto(data, sock_path)
                return True
            except OSError:
                continue
    return False


if __name__ == "__main__":
    if len(sys.argv) == 2 and sys.argv[1] == "serve":
        raise SystemExit(serve_hud())
    if len(sys.argv) == 3 and sys.argv[1] == "show":
        try:
            obj = json.loads(sys.argv[2])
        except ValueError:
            raise SystemExit(2)
        raise SystemExit(0 if send_hud(obj) else 1)
    raise SystemExit(64)

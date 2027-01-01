#!/usr/bin/python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Native macOS menu bar controls for host Wi-Fi, display brightness, and PipeWire audio.

Exposed through desktop/tray.py -> TuxBridge (--menu) so every item renders as a
standard macOS NSStatusItem with native NSMenu dropdowns and scroll-wheel support.
"""
import base64
import ctypes as c
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
import zlib

WIFI_ID = "00000000000000000000000000000001"
BRIGHTNESS_ID = "00000000000000000000000000000002"
AUDIO_ID = "00000000000000000000000000000003"
CONTROL_IDS = frozenset((WIFI_ID, BRIGHTNESS_ID, AUDIO_ID))

BACKLIGHT_DIR = Path("/sys/class/backlight")
BRIGHTNESS_PRESETS = (100, 80, 60, 40, 20, 10, 5)
VOLUME_PRESETS = (100, 80, 60, 40, 20)


# ---- Pure-Python crisp 36x36 RGBA PNG icon renderer ----

def _png_chunk(tag, payload):
    return (
        struct.pack(">I", len(payload))
        + tag
        + payload
        + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
    )


def _encode_rgba_png(width, height, rgba):
    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)
        raw.extend(rgba[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    data = (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 6))
        + _png_chunk(b"IEND", b"")
    )
    return base64.b64encode(data).decode("ascii")


def _render_icon(size, alpha_fn):
    """Render a white glyph with a subtle dark halo for readability on light & dark bars."""
    fg = [0.0] * (size * size)
    for y in range(size):
        for x in range(size):
            a = alpha_fn(x + 0.5, y + 0.5)
            if a > 0.0:
                fg[y * size + x] = min(1.0, a)
    # 1px soft dark outline behind the white glyph
    bg = [0.0] * (size * size)
    for y in range(size):
        for x in range(size):
            m = 0.0
            for dy in (-1, 0, 1):
                ny = y + dy
                if 0 <= ny < size:
                    for dx in (-1, 0, 1):
                        nx = x + dx
                        if 0 <= nx < size:
                            v = fg[ny * size + nx]
                            if dx and dy:
                                v *= 0.65
                            if v > m:
                                m = v
            bg[y * size + x] = m * 0.55
    rgba = bytearray(size * size * 4)
    for i in range(size * size):
        fa = fg[i]
        ba = bg[i]
        oa = fa + ba * (1.0 - fa)
        if oa <= 0.002:
            continue
        # Premultiplied blend of white (255) over dark outline (18)
        c_val = int(round((255.0 * fa + 18.0 * ba * (1.0 - fa)) / oa))
        c_val = max(0, min(255, c_val))
        rgba[i * 4 : i * 4 + 4] = bytes((c_val, c_val, c_val, int(round(oa * 255.0))))
    return _encode_rgba_png(size, size, rgba)


def _smoothstep(edge0, edge1, x):
    if x <= edge0:
        return 0.0
    if x >= edge1:
        return 1.0
    t = (x - edge0) / (edge1 - edge0)
    return t * t * (3.0 - 2.0 * t)


def _dist_segment(px, py, ax, ay, bx, by):
    vx, vy = bx - ax, by - ay
    wx, wy = px - ax, py - ay
    denom = vx * vx + vy * vy
    t = 0.0 if denom <= 1e-9 else max(0.0, min(1.0, (wx * vx + wy * vy) / denom))
    dx = px - (ax + t * vx)
    dy = py - (ay + t * vy)
    return math.hypot(dx, dy)


_ICON_CACHE = {}


def make_wifi_icon(bars=3, connected=True, enabled=True):
    key = ("wifi", bars, connected, enabled)
    if key in _ICON_CACHE:
        return _ICON_CACHE[key]
    cx, cy = 18.0, 27.5
    radii = (6.0, 11.2, 16.4)

    def sample(x, y):
        dx, dy = x - cx, y - cy
        r = math.hypot(dx, dy)
        a = 0.0
        # Center dot
        dot = 1.0 - _smoothstep(1.8, 2.8, r)
        if dot > 0:
            a = max(a, dot * (1.0 if (enabled and (connected or bars > 0)) else 0.45))
        # Upper cone (-135 deg to -45 deg in screen coordinates where -y is up)
        if dy < 0.0:
            ang = math.degrees(math.atan2(-dy, dx))  # 90 is straight up
            ang_dist = abs(ang - 90.0)
            if ang_dist < 46.0:
                ang_fade = 1.0 - _smoothstep(41.0, 46.0, ang_dist)
                for idx, rad in enumerate(radii):
                    ring = 1.0 - _smoothstep(1.05, 1.95, abs(r - rad))
                    if ring > 0.0:
                        lit = enabled and connected and (idx < bars)
                        strength = 1.0 if lit else (0.38 if enabled else 0.25)
                        a = max(a, ring * ang_fade * strength)
        if not enabled:
            slash = 1.0 - _smoothstep(1.05, 1.95, _dist_segment(x, y, 7.5, 8.5, 28.5, 29.5))
            a = max(a, slash)
        return a

    icon = _render_icon(36, sample)
    _ICON_CACHE[key] = icon
    return icon


def make_brightness_icon(level_bucket=2):
    key = ("brightness", level_bucket)
    if key in _ICON_CACHE:
        return _ICON_CACHE[key]
    cx, cy = 18.0, 18.0
    ray_outer = 14.5 if level_bucket >= 2 else (13.2 if level_bucket == 1 else 11.8)
    rays = [(math.cos(i * math.pi / 4.0), math.sin(i * math.pi / 4.0)) for i in range(8)]

    def sample(x, y):
        r = math.hypot(x - cx, y - cy)
        # Hollow ring + solid core look
        core = 1.0 - _smoothstep(4.6, 5.7, r)
        a = core
        for rx, ry in rays:
            d = _dist_segment(x, y, cx + rx * 8.6, cy + ry * 8.6, cx + rx * ray_outer, cy + ry * ray_outer)
            a = max(a, 1.0 - _smoothstep(0.95, 1.85, d))
        return a

    icon = _render_icon(36, sample)
    _ICON_CACHE[key] = icon
    return icon


def make_audio_icon(waves=2, muted=False):
    key = ("audio", waves, muted)
    if key in _ICON_CACHE:
        return _ICON_CACHE[key]

    def sample(x, y):
        a = 0.0
        # Speaker box (left)
        if 5.5 <= x <= 11.2 and 13.0 <= y <= 23.0:
            edge = min(x - 5.5, 11.2 - x, y - 13.0, 23.0 - y)
            a = max(a, _smoothstep(-0.5, 0.8, edge))
        # Speaker trapezoid flare (10.5..17.5)
        if 10.5 <= x <= 17.8:
            t = (x - 10.5) / 7.3
            half = 5.0 + t * 5.8
            dy = abs(y - 18.0)
            v = 1.0 - _smoothstep(half - 0.8, half + 0.4, dy)
            h = min(_smoothstep(10.0, 11.0, x), 1.0 - _smoothstep(17.2, 18.2, x))
            a = max(a, v * h)
        if muted:
            s1 = 1.0 - _smoothstep(1.0, 1.9, _dist_segment(x, y, 21.5, 13.5, 29.5, 22.5))
            s2 = 1.0 - _smoothstep(1.0, 1.9, _dist_segment(x, y, 29.5, 13.5, 21.5, 22.5))
            a = max(a, s1, s2)
        else:
            dx, dy = x - 17.5, y - 18.0
            if dx > 0.5:
                r = math.hypot(dx, dy)
                ang = abs(math.degrees(math.atan2(dy, dx)))
                if ang < 46.0:
                    af = 1.0 - _smoothstep(38.0, 46.0, ang)
                    for idx, rad in enumerate((4.5, 8.2, 11.8)):
                        if idx < waves:
                            ring = 1.0 - _smoothstep(0.95, 1.85, abs(r - rad))
                            a = max(a, ring * af)
        return a

    icon = _render_icon(36, sample)
    _ICON_CACHE[key] = icon
    return icon


# ---- Pure parsers (unit-testable without host daemons) ----

def split_nmcli_escaped(line):
    """Split an `nmcli -t` colon-delimited line while preserving escaped `\\:`."""
    parts = re.split(r"(?<!\\):", line)
    return [p.replace(r"\:", ":").replace(r"\\", "\\") for p in parts]


def parse_nmcli_devices(output):
    """Return dict(wifi_dev, wifi_state, wifi_conn, eth_conn)."""
    info = {"wifi_dev": None, "wifi_state": "unavailable", "wifi_conn": "", "eth_conn": ""}
    for raw in output.splitlines():
        if not raw.strip():
            continue
        fields = split_nmcli_escaped(raw)
        if len(fields) < 4:
            continue
        dev, kind, state, conn = fields[0], fields[1], fields[2], fields[3]
        if kind == "wifi" and info["wifi_dev"] is None:
            info["wifi_dev"] = dev
            info["wifi_state"] = state
            info["wifi_conn"] = conn if state == "connected" else ""
        elif kind == "ethernet" and state == "connected" and not info["eth_conn"]:
            info["eth_conn"] = conn or dev
    return info


def parse_nmcli_wifi_list(output):
    """Parse `nmcli -t -f IN-USE,SSID,SIGNAL,SECURITY,DEVICE device wifi list`."""
    by_ssid = {}
    for raw in output.splitlines():
        if not raw.strip():
            continue
        fields = split_nmcli_escaped(raw)
        if len(fields) < 4:
            continue
        in_use = fields[0].strip() == "*"
        ssid = fields[1].strip()
        if not ssid:
            continue
        try:
            signal = max(0, min(100, int(fields[2].strip() or "0")))
        except ValueError:
            signal = 0
        security = fields[3].strip()
        if security == "--":
            security = ""
        dev = fields[4].strip() if len(fields) > 4 else ""
        prev = by_ssid.get(ssid)
        if prev is None or (in_use and not prev["in_use"]) or (
            in_use == prev["in_use"] and signal > prev["signal"]
        ):
            by_ssid[ssid] = {
                "ssid": ssid,
                "in_use": in_use,
                "signal": signal,
                "security": security,
                "device": dev,
            }
    return sorted(by_ssid.values(), key=lambda n: (not n["in_use"], -n["signal"], n["ssid"].lower()))


def _parse_wpctl_section(output, section_name):
    """Parse a PipeWire Audio section ('Sinks:' or 'Sources:') from `wpctl status`."""
    entries = []
    in_audio = False
    in_section = False
    markers = ("Sinks:", "Sources:", "Filters:", "Streams:", "Devices:")
    line_re = re.compile(
        r"^[\s│├└─]*(\*)?\s*(\d+)\.\s+(.+?)\s+\[vol:\s*([0-9.]+)(\s+MUTED)?\]\s*$"
    )
    for raw in output.splitlines():
        stripped = raw.strip()
        if stripped == "Audio":
            in_audio = True
            in_section = False
            continue
        if in_audio and stripped in ("Video", "Settings"):
            break
        if not in_audio:
            continue
        if section_name in raw:
            in_section = True
            continue
        if in_section and any(marker in raw for marker in markers):
            in_section = False
            continue
        if not in_section:
            continue
        m = line_re.match(raw)
        if not m:
            continue
        default = bool(m.group(1))
        dev_id = int(m.group(2))
        name = m.group(3).strip()
        try:
            vol_pct = max(0, min(150, round(float(m.group(4)) * 100)))
        except ValueError:
            vol_pct = 100
        muted = bool(m.group(5))
        entries.append({
            "id": dev_id,
            "name": name,
            "default": default,
            "volume": vol_pct,
            "muted": muted,
        })
    return entries


def parse_wpctl_sinks(output):
    """Parse PipeWire Audio Sinks from `wpctl status` output."""
    return _parse_wpctl_section(output, "Sinks:")


def parse_wpctl_sources(output):
    """Parse PipeWire Audio Sources (microphones/inputs) from `wpctl status` output."""
    return _parse_wpctl_section(output, "Sources:")


# ---- Backlight helpers (systemd-logind, no sudo) ----

def read_asus_auto_brightness():
    path = Path("/sys/class/firmware-attributes/asus-armoury/attributes/screen_auto_brightness/current_value")
    try:
        return path.read_text().strip() == "1"
    except OSError:
        return False


def _brightness_state_path(gui_env=None):
    rt = (gui_env or {}).get("XDG_RUNTIME_DIR") or os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(rt) / "tuxintosh-brightness.state"


def _read_hyprsunset_gamma(gui_env=None):
    if not shutil.which("hyprsunset") or not shutil.which("hyprctl"):
        return None
    env = dict(os.environ)
    env.update(gui_env or {})
    if not env.get("HYPRLAND_INSTANCE_SIGNATURE"):
        return None
    try:
        out = subprocess.check_output(
            ["/usr/bin/hyprctl", "hyprsunset", "gamma"],
            env=env, text=True, stderr=subprocess.DEVNULL, timeout=1.0,
        ).strip()
        if out:
            return max(15, min(100, round(float(out.split()[0]))))
    except (OSError, ValueError, subprocess.SubprocessError):
        pass
    return None


def read_backlight(root=BACKLIGHT_DIR, gui_env=None):
    devs = []
    try:
        devs = sorted(p for p in Path(root).iterdir() if p.is_dir())
    except OSError:
        devs = []
    order = {"raw": 0, "platform": 1, "firmware": 2}

    def rank(entry):
        try:
            kind = (entry / "type").read_text().strip()
        except OSError:
            kind = ""
        return (order.get(kind, 3), entry.name)

    dev = min(devs, key=rank) if devs else None
    kind = ""
    max_val = 0
    cur_val = 0
    if dev is not None:
        try:
            kind = (dev / "type").read_text().strip()
        except OSError:
            kind = ""
        try:
            max_val = int((dev / "max_brightness").read_text().strip())
            cur_val = int((dev / "brightness").read_text().strip())
        except (OSError, ValueError):
            max_val = 0
    use_gamma = (dev is None or kind != "raw") and bool(shutil.which("hyprsunset"))
    if use_gamma:
        pct = None
        state_file = _brightness_state_path(gui_env)
        try:
            if state_file.is_file():
                pct = max(15, min(100, int(state_file.read_text().strip())))
        except (OSError, ValueError):
            pct = None
        if pct is None:
            pct = _read_hyprsunset_gamma(gui_env)
        if pct is None and max_val > 0:
            pct = max(15, min(100, round(max(0, min(max_val, cur_val)) * 100 / max_val)))
        if pct is None:
            pct = 100
        return {
            "device": dev.name if dev is not None else "hyprsunset",
            "type": kind or "gamma",
            "cur": pct,
            "max": max_val if max_val > 0 else 100,
            "percent": pct,
            "gamma": True,
        }
    if dev is None or max_val <= 0:
        return None
    cur_val = max(0, min(max_val, cur_val))
    return {
        "device": dev.name,
        "type": kind,
        "cur": cur_val,
        "max": max_val,
        "percent": round(cur_val * 100 / max_val),
        "gamma": False,
    }


def _apply_hyprsunset_gamma(pct, gui_env=None):
    if not shutil.which("hyprsunset") or not shutil.which("hyprctl"):
        return False
    env = dict(os.environ)
    env.update(gui_env or {})
    if not env.get("HYPRLAND_INSTANCE_SIGNATURE"):
        return False
    clamped = max(15, min(100, int(round(pct))))
    try:
        r = subprocess.run(
            ["/usr/bin/hyprctl", "hyprsunset", "gamma", str(clamped)],
            env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, timeout=1.5,
        )
        if r.returncode == 0:
            subprocess.run(
                ["/usr/bin/hyprctl", "hyprsunset", "identity"],
                env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, timeout=1.5,
            )
            return True
        subprocess.Popen(
            ["/usr/bin/hyprsunset", "--identity"], env=env,
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL, start_new_session=True,
        )
        for _ in range(15):
            time.sleep(0.05)
            r = subprocess.run(
                ["/usr/bin/hyprctl", "hyprsunset", "gamma", str(clamped)],
                env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, timeout=1.5,
            )
            if r.returncode == 0:
                subprocess.run(
                    ["/usr/bin/hyprctl", "hyprsunset", "identity"],
                    env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL, timeout=1.5,
                )
                return True
    except (OSError, subprocess.SubprocessError):
        return False
    return False


def set_backlight_percent(device, max_val, pct, dev_type="", gui_env=None):
    use_gamma = (dev_type != "raw") and bool(shutil.which("hyprsunset"))
    clamped = max(15 if use_gamma else 2, min(100, int(round(pct))))
    raw = max(1 if max_val >= 20 else 0, min(max_val, round(clamped * max_val / 100))) if max_val > 0 else 0
    hw_ok = False
    if device and device != "hyprsunset" and max_val > 0 and shutil.which("busctl"):
        try:
            res = subprocess.run(
                [
                    "/usr/bin/busctl", "call",
                    "org.freedesktop.login1",
                    "/org/freedesktop/login1/session/auto",
                    "org.freedesktop.login1.Session",
                    "SetBrightness", "ssu",
                    "backlight", str(device), str(raw),
                ],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=2,
            )
            hw_ok = res.returncode == 0
        except (OSError, subprocess.SubprocessError):
            hw_ok = False
    gamma_ok = _apply_hyprsunset_gamma(clamped, gui_env=gui_env) if use_gamma else False
    if hw_ok or gamma_ok:
        try:
            _brightness_state_path(gui_env).write_text(f"{clamped}\n")
        except OSError:
            pass
    return hw_ok or gamma_ok


# ---- Wi-Fi password overlay (GTK3 layer-shell on Hyprland, kdialog/zenity fallback) ----

def _prompt_wifi_password_dialog(ssid):
    """Run inside a child process with GUI env; prints entered password to stdout."""
    try:
        import gi
        gi.require_version("Gtk", "3.0")
        gi.require_version("Gdk", "3.0")
        from gi.repository import Gdk, Gtk
        if not Gtk.init_check(None)[0]:
            raise RuntimeError("Gtk init failed")
        win = Gtk.Window(title=f"Join {ssid}")
        win.set_resizable(False)
        win.set_decorated(False)
        win.set_default_size(380, -1)
        # Try gtk-layer-shell overlay so the dialog renders guaranteed above fullscreen macOS.
        try:
            lib = c.CDLL("libgtk-layer-shell.so.0")
            lib.gtk_layer_is_supported.argtypes = []
            lib.gtk_layer_is_supported.restype = c.c_int
            if lib.gtk_layer_is_supported():
                unpack = c.pythonapi.PyCapsule_GetPointer
                unpack.argtypes = (c.py_object, c.c_char_p)
                unpack.restype = c.c_void_p
                handle = unpack(win.__gpointer__, None)
                if handle:
                    lib.gtk_layer_init_for_window.argtypes = [c.c_void_p]
                    lib.gtk_layer_set_namespace.argtypes = [c.c_void_p, c.c_char_p]
                    lib.gtk_layer_set_layer.argtypes = [c.c_void_p, c.c_int]
                    lib.gtk_layer_set_keyboard_mode.argtypes = [c.c_void_p, c.c_int]
                    lib.gtk_layer_init_for_window(handle)
                    lib.gtk_layer_set_namespace(handle, b"tuxintosh-wifi-prompt")
                    lib.gtk_layer_set_layer(handle, 3)  # OVERLAY
                    lib.gtk_layer_set_keyboard_mode(handle, 1)  # EXCLUSIVE
        except (OSError, ValueError, AttributeError, TypeError):
            pass
        css = Gtk.CssProvider()
        css.load_from_data(b"""
            window { background: #1e222b; color: #f2f4f8; border: 1px solid #3c4354; border-radius: 14px; }
            label.title { font-size: 15px; font-weight: 600; color: #ffffff; }
            label.sub { font-size: 12px; color: #b8c0d0; }
            entry { background: #12151c; color: #ffffff; border: 1px solid #485269; border-radius: 8px; padding: 7px 10px; }
            button { background: #2d3444; color: #f2f4f8; border: none; border-radius: 8px; padding: 7px 16px; }
            button.suggested-action { background: #0a84ff; color: #ffffff; font-weight: 600; }
        """)
        Gtk.StyleContext.add_provider_for_screen(
            win.get_screen(), css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION
        )
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=12)
        box.set_border_width(20)
        title = Gtk.Label(label=f'Join Wi-Fi Network "{ssid}"')
        title.set_xalign(0.0)
        title.get_style_context().add_class("title")
        sub = Gtk.Label(label="Enter the WPA/WPA2 password:")
        sub.set_xalign(0.0)
        sub.get_style_context().add_class("sub")
        entry = Gtk.Entry()
        entry.set_visibility(False)
        entry.set_activates_default(True)
        entry.set_placeholder_text("Password")
        show_chk = Gtk.CheckButton(label="Show password")
        show_chk.connect("toggled", lambda btn: entry.set_visibility(btn.get_active()))
        buttons = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
        buttons.set_halign(Gtk.Align.END)
        cancel = Gtk.Button(label="Cancel")
        join = Gtk.Button(label="Join")
        join.set_can_default(True)
        join.get_style_context().add_class("suggested-action")
        result = {"password": None}

        def finish(ok):
            if ok:
                result["password"] = entry.get_text()
            Gtk.main_quit()

        cancel.connect("clicked", lambda *_: finish(False))
        join.connect("clicked", lambda *_: finish(True))
        entry.connect("activate", lambda *_: finish(True))
        win.connect("delete-event", lambda *_: (finish(False), False)[1])
        win.connect("key-press-event", lambda _w, ev: finish(False) if ev.keyval == Gdk.KEY_Escape else False)
        buttons.pack_start(cancel, False, False, 0)
        buttons.pack_start(join, False, False, 0)
        for widget in (title, sub, entry, show_chk, buttons):
            box.pack_start(widget, False, False, 0)
        win.add(box)
        win.show_all()
        win.set_default(join)
        entry.grab_focus()
        Gtk.main()
        if result["password"] is not None:
            sys.stdout.write(result["password"])
            return 0
        return 1
    except Exception:
        return 2


def prompt_wifi_password(ssid, gui_env):
    """Ask the user for a Wi-Fi password via layer-shell GTK dialog (or kdialog/zenity)."""
    env = dict(os.environ)
    env.update(gui_env or {})
    script = Path(__file__).resolve()
    try:
        res = subprocess.run(
            ["/usr/bin/python3", "-I", str(script), "--wifi-password", ssid],
            env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=180,
        )
        if res.returncode == 0:
            return res.stdout
        if res.returncode == 1:
            return None  # user cancelled
    except (OSError, subprocess.SubprocessError):
        pass
    for tool in ("kdialog", "zenity"):
        exe = shutil.which(tool)
        if not exe:
            continue
        cmd = (
            [exe, "--title", "Join Wi-Fi Network", "--password", f'Enter password for "{ssid}":']
            if tool == "kdialog"
            else [exe, "--password", "--title", f'Join Wi-Fi Network "{ssid}"']
        )
        try:
            res = subprocess.run(
                cmd, env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=180
            )
            if res.returncode == 0:
                return res.stdout.rstrip("\r\n")
            return None
        except (OSError, subprocess.SubprocessError):
            continue
    return None


# ---- Main Controller plugged into desktop/tray.py ----

class SystemControls:
    """Provides native macOS menu bar items for host Wi-Fi, Brightness, and Audio Output."""

    def __init__(self, on_change, gui_env=None, idle_add=None, timeout_add=None):
        self._on_change = on_change
        self._gui_env = dict(gui_env or {})
        self._idle_add = idle_add
        self._timeout_add = timeout_add
        self._lock = threading.Lock()
        self._nmcli = shutil.which("nmcli")
        self._wpctl = shutil.which("wpctl")
        self._pactl = shutil.which("pactl")
        self._busctl = shutil.which("busctl")

        self._wifi_enabled = True
        self._wifi_dev = None
        self._wifi_state = "unavailable"
        self._wifi_conn = ""
        self._eth_conn = ""
        self._networks = []
        self._wifi_status_msg = ""
        self._wifi_scanning = False
        self._last_scan_ts = 0.0
        self._wifi_busy = False

        self._brightness = None
        self._sinks = []
        self._sources = []

        self._refresh_all_async()
        if self._pactl and self._wpctl and os.environ.get("TUX_AUDIO_SUBSCRIBE", "1") != "0":
            self._run_bg(self._watch_audio_events)
        if os.environ.get("TUX_BRIGHTNESS_WATCH", "1") != "0":
            self._run_bg(self._watch_brightness_events)
        if self._timeout_add is not None:
            self._timeout_add(12000, self._periodic_tick)

    def _notify_change(self):
        if self._idle_add is not None:
            def once():
                self._on_change()
                return False
            self._idle_add(once)
        else:
            self._on_change()

    def _periodic_tick(self):
        self._refresh_all_async()
        return True

    def _run_bg(self, fn):
        threading.Thread(target=fn, daemon=True).start()

    def _refresh_all_async(self):
        self._run_bg(self._refresh_all)

    def _refresh_all(self):
        changed = False
        if self._refresh_brightness():
            changed = True
        if self._refresh_audio():
            changed = True
        if self._refresh_wifi(rescan=False):
            changed = True
        if changed:
            self._notify_change()

    def _refresh_brightness(self):
        if not self._busctl and not shutil.which("hyprsunset"):
            return False
        info = read_backlight(gui_env=self._gui_env)
        with self._lock:
            if info != self._brightness:
                self._brightness = info
                return True
        return False

    def _watch_brightness_events(self):
        """Watch brightness state file and sysfs backlight for instant hotkey -> bar sync."""
        state_file = _brightness_state_path(self._gui_env)

        def snapshot():
            sig = []
            try:
                st = state_file.stat()
                sig.append(("state", st.st_mtime_ns, st.st_size))
            except OSError:
                sig.append(("state", 0, 0))
            try:
                for entry in sorted(BACKLIGHT_DIR.iterdir()):
                    b = entry / "brightness"
                    try:
                        sig.append((entry.name, b.read_text().strip()))
                    except OSError:
                        pass
            except OSError:
                pass
            return tuple(sig)

        prev = snapshot()
        while True:
            time.sleep(0.15)
            cur = snapshot()
            if cur != prev:
                prev = cur
                if self._refresh_brightness():
                    self._notify_change()

    def _watch_audio_events(self):
        """Subscribe to PipeWire/Pulse sink/source/server events for instant menu bar sync."""
        last_refresh = 0.0
        while True:
            proc = None
            try:
                proc = subprocess.Popen(
                    [self._pactl, "subscribe"],
                    stdin=subprocess.DEVNULL,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.DEVNULL,
                    text=True,
                    bufsize=1,
                )
                assert proc.stdout is not None
                for line in proc.stdout:
                    if not (" on sink " in line or " on source " in line or " on server " in line):
                        continue
                    now = time.monotonic()
                    if now - last_refresh < 0.05:
                        continue
                    last_refresh = now
                    if self._refresh_audio():
                        self._notify_change()
            except (OSError, subprocess.SubprocessError):
                pass
            finally:
                if proc is not None:
                    try:
                        proc.terminate()
                        proc.wait(timeout=1)
                    except (OSError, subprocess.SubprocessError):
                        pass
            time.sleep(2.0)

    def _refresh_audio(self):
        if not self._wpctl:
            return False
        try:
            out = subprocess.check_output(
                [self._wpctl, "status"], text=True, stderr=subprocess.DEVNULL, timeout=2
            )
            sinks = parse_wpctl_sinks(out)
            sources = parse_wpctl_sources(out)
        except (OSError, subprocess.SubprocessError):
            return False
        with self._lock:
            if sinks != self._sinks or sources != self._sources:
                self._sinks = sinks
                self._sources = sources
                return True
        return False

    def _refresh_wifi(self, rescan=False):
        if not self._nmcli:
            return False
        try:
            radio = subprocess.check_output(
                [self._nmcli, "radio", "wifi"], text=True, stderr=subprocess.DEVNULL, timeout=2
            ).strip().lower()
            wifi_enabled = radio == "enabled"
            dev_out = subprocess.check_output(
                [self._nmcli, "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "device", "status"],
                text=True, stderr=subprocess.DEVNULL, timeout=2,
            )
            dev_info = parse_nmcli_devices(dev_out)
            networks = []
            if wifi_enabled and dev_info["wifi_dev"]:
                cmd = [
                    self._nmcli, "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY,DEVICE",
                    "device", "wifi", "list", "--rescan", "yes" if rescan else "no",
                ]
                list_out = subprocess.check_output(
                    cmd, text=True, stderr=subprocess.DEVNULL, timeout=10 if rescan else 2
                )
                networks = parse_nmcli_wifi_list(list_out)
        except (OSError, subprocess.SubprocessError):
            return False
        with self._lock:
            old = (
                self._wifi_enabled, self._wifi_dev, self._wifi_state,
                self._wifi_conn, self._eth_conn, self._networks,
            )
            self._wifi_enabled = wifi_enabled
            self._wifi_dev = dev_info["wifi_dev"]
            self._wifi_state = dev_info["wifi_state"]
            self._wifi_conn = dev_info["wifi_conn"]
            self._eth_conn = dev_info["eth_conn"]
            self._networks = networks
            new = (
                self._wifi_enabled, self._wifi_dev, self._wifi_state,
                self._wifi_conn, self._eth_conn, self._networks,
            )
            return new != old

    def _trigger_wifi_rescan(self, force=False):
        now = time.monotonic()
        with self._lock:
            if not self._nmcli or not self._wifi_enabled or not self._wifi_dev:
                return
            if self._wifi_scanning or (not force and (now - self._last_scan_ts) < 8.0):
                return
            self._wifi_scanning = True
            self._last_scan_ts = now
        self._notify_change()

        def worker():
            try:
                self._refresh_wifi(rescan=True)
            finally:
                with self._lock:
                    self._wifi_scanning = False
                self._notify_change()

        self._run_bg(worker)

    # ---- Export tray.json rows ----

    def items(self):
        rows = []
        with self._lock:
            wifi_row = self._build_wifi_row()
            bright_row = self._build_brightness_row()
            audio_row = self._build_audio_row()
        for row in (wifi_row, bright_row, audio_row):
            if row is not None:
                rows.append(row)
        return rows

    def _build_wifi_row(self):
        if not self._nmcli or (not self._wifi_dev and not self._eth_conn):
            return None
        active_net = next((n for n in self._networks if n["in_use"]), None)
        if not self._wifi_enabled:
            bars = 0
            tooltip = "Wi-Fi: Off"
        elif self._wifi_conn:
            sig = active_net["signal"] if active_net else 75
            bars = 3 if sig >= 66 else (2 if sig >= 33 else 1)
            tooltip = f"Wi-Fi: {self._wifi_conn} ({sig}%)"
        else:
            bars = 0
            tooltip = "Wi-Fi: Disconnected"
        if self._eth_conn:
            tooltip += f"  ·  Ethernet: {self._eth_conn}"

        menu = []
        if self._wifi_dev:
            header = (
                f"Wi-Fi: {self._wifi_conn}" if self._wifi_conn
                else ("Wi-Fi: Off" if not self._wifi_enabled else "Wi-Fi: Not Connected")
            )
            menu.append({"id": 1001, "label": header, "enabled": False})
        if self._eth_conn:
            menu.append({"id": 1002, "label": f"Ethernet: {self._eth_conn}", "enabled": False})
        if self._wifi_status_msg:
            menu.append({"id": 1003, "label": self._wifi_status_msg[:120], "enabled": False})
        if self._wifi_dev:
            menu.append({"separator": True})
            menu.append({
                "id": 1010,
                "label": "Turn Wi-Fi Off" if self._wifi_enabled else "Turn Wi-Fi On",
                "enabled": not self._wifi_busy,
            })
            if self._wifi_enabled:
                menu.append({
                    "id": 1011,
                    "label": "Scanning…" if self._wifi_scanning else "Scan for Networks",
                    "enabled": not self._wifi_scanning and not self._wifi_busy,
                })
                menu.append({"separator": True})
                if not self._networks:
                    menu.append({"id": 1012, "label": "No Wi-Fi Networks Found", "enabled": False})
                else:
                    for idx, net in enumerate(self._networks[:16]):
                        lock = "  🔒" if net["security"] else ""
                        label = f"{net['ssid']}  ({net['signal']}%){lock}"
                        menu.append({
                            "id": 1100 + idx,
                            "label": label,
                            "enabled": not self._wifi_busy,
                            "toggle": "checkmark",
                            "state": 1 if net["in_use"] else 0,
                        })
                if self._wifi_conn:
                    menu.append({"separator": True})
                    menu.append({
                        "id": 1013,
                        "label": f"Disconnect {self._wifi_conn}",
                        "enabled": not self._wifi_busy,
                    })

        return {
            "id": WIFI_ID,
            "title": "Wi-Fi",
            "tooltip": tooltip,
            "icon": make_wifi_icon(bars=bars, connected=bool(self._wifi_conn), enabled=self._wifi_enabled),
            "menuOnly": True,
            "menu": menu,
        }

    def _build_brightness_row(self):
        if not self._brightness:
            return None
        pct = self._brightness["percent"]
        bucket = 2 if pct >= 67 else (1 if pct >= 34 else 0)
        nearest = min(BRIGHTNESS_PRESETS, key=lambda p: abs(p - pct))
        menu = [
            {"id": 2001, "label": f"Display Brightness: {pct}%", "enabled": False},
        ]
        if read_asus_auto_brightness():
            menu.append({"id": 2004, "label": "Auto-Brightness is On in RCC", "enabled": False})
        menu.extend([
            {"separator": True},
            {"id": 2002, "label": "Brighter (+10%)", "enabled": pct < 100},
            {"id": 2003, "label": "Dimmer (-10%)", "enabled": pct > 2},
            {"separator": True},
        ])
        for idx, preset in enumerate(BRIGHTNESS_PRESETS):
            menu.append({
                "id": 2100 + idx,
                "label": f"{preset}%",
                "enabled": True,
                "toggle": "radio",
                "state": 1 if preset == nearest else 0,
            })
        return {
            "id": BRIGHTNESS_ID,
            "title": "Brightness",
            "tooltip": f"Display Brightness: {pct}% (scroll to adjust)",
            "icon": make_brightness_icon(bucket),
            "menuOnly": True,
            "menu": menu,
        }

    def _build_audio_row(self):
        if not self._wpctl or not self._sinks:
            return None
        cur = next((s for s in self._sinks if s["default"]), self._sinks[0])
        vol = cur["volume"]
        muted = cur["muted"]
        waves = 0 if muted or vol == 0 else (1 if vol < 35 else (2 if vol < 70 else 3))
        nearest = min(VOLUME_PRESETS, key=lambda p: abs(p - vol))
        menu = [{"id": 3001, "label": "Output Device", "enabled": False}]
        for idx, sink in enumerate(self._sinks[:12]):
            menu.append({
                "id": 3100 + idx,
                "label": sink["name"],
                "enabled": True,
                "toggle": "radio",
                "state": 1 if sink["default"] else 0,
            })
        menu.append({"separator": True})
        vol_header = f"Host Output Volume: {'Muted' if muted else f'{vol}%'}"
        menu.append({"id": 3002, "label": vol_header, "enabled": False})
        menu.append({"id": 3003, "label": "Unmute Output" if muted else "Mute Output", "enabled": True})
        menu.append({"id": 3004, "label": "Volume Up (+10%)", "enabled": vol < 100})
        menu.append({"id": 3005, "label": "Volume Down (-10%)", "enabled": vol > 0})
        menu.append({"separator": True})
        for idx, preset in enumerate(VOLUME_PRESETS):
            suffix = " (Full macOS Range)" if preset == 100 else ""
            menu.append({
                "id": 3200 + idx,
                "label": f"{preset}%{suffix}",
                "enabled": True,
                "toggle": "radio",
                "state": 1 if (not muted and preset == nearest) else 0,
            })
        if self._sources:
            cur_in = next((s for s in self._sources if s["default"]), self._sources[0])
            mic_muted = cur_in["muted"]
            menu.append({"separator": True})
            menu.append({"id": 3006, "label": "Input Device", "enabled": False})
            for idx, src in enumerate(self._sources[:12]):
                menu.append({
                    "id": 3300 + idx,
                    "label": src["name"],
                    "enabled": True,
                    "toggle": "radio",
                    "state": 1 if src["default"] else 0,
                })
            menu.append({
                "id": 3007,
                "label": "Unmute Microphone" if mic_muted else "Mute Microphone",
                "enabled": True,
            })
        return {
            "id": AUDIO_ID,
            "title": "Sound",
            "tooltip": f"{cur['name']} — {'Muted' if muted else f'{vol}%'} (scroll to adjust)",
            "icon": make_audio_icon(waves=waves, muted=muted),
            "menuOnly": True,
            "menu": menu,
        }

    # ---- Event handling from TuxBridge ----

    def handle(self, msg):
        tok = msg.get("id")
        if tok not in CONTROL_IDS:
            return False
        action = msg.get("action")
        if tok == WIFI_ID:
            self._handle_wifi(action, msg)
        elif tok == BRIGHTNESS_ID:
            self._handle_brightness(action, msg)
        elif tok == AUDIO_ID:
            self._handle_audio(action, msg)
        return True

    def _handle_wifi(self, action, msg):
        if action == "refresh":
            # Quickly refresh cached state and kick off a rate-limited background rescan.
            self._run_bg(lambda: (self._refresh_wifi(rescan=False) and self._notify_change()))
            self._trigger_wifi_rescan(force=False)
            return
        if action != "click":
            return
        item = msg.get("item")
        if item == 1010:
            self._toggle_wifi_radio()
        elif item == 1011:
            self._trigger_wifi_rescan(force=True)
        elif item == 1013:
            self._disconnect_wifi()
        elif isinstance(item, int) and 1100 <= item < 1116:
            idx = item - 1100
            with self._lock:
                net = dict(self._networks[idx]) if idx < len(self._networks) else None
            if net and not net["in_use"]:
                self._connect_wifi(net)

    def _toggle_wifi_radio(self):
        with self._lock:
            if self._wifi_busy or not self._nmcli:
                return
            target = "off" if self._wifi_enabled else "on"
            self._wifi_busy = True
            self._wifi_status_msg = f"Turning Wi-Fi {target}…"
        self._notify_change()

        def worker():
            try:
                subprocess.run(
                    [self._nmcli, "radio", "wifi", target],
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    timeout=5,
                )
                time.sleep(0.6)
                self._refresh_wifi(rescan=(target == "on"))
                with self._lock:
                    self._wifi_status_msg = ""
            finally:
                with self._lock:
                    self._wifi_busy = False
                self._notify_change()

        self._run_bg(worker)

    def _disconnect_wifi(self):
        with self._lock:
            if self._wifi_busy or not self._nmcli or not self._wifi_dev:
                return
            dev = self._wifi_dev
            self._wifi_busy = True
            self._wifi_status_msg = "Disconnecting…"
        self._notify_change()

        def worker():
            try:
                subprocess.run(
                    [self._nmcli, "device", "disconnect", dev],
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    timeout=8,
                )
                self._refresh_wifi(rescan=False)
                with self._lock:
                    self._wifi_status_msg = ""
            finally:
                with self._lock:
                    self._wifi_busy = False
                self._notify_change()

        self._run_bg(worker)

    def _saved_wifi_profile(self, ssid):
        try:
            out = subprocess.check_output(
                [self._nmcli, "-t", "-f", "NAME,TYPE", "connection", "show"],
                text=True, stderr=subprocess.DEVNULL, timeout=3,
            )
        except (OSError, subprocess.SubprocessError):
            return None
        for raw in out.splitlines():
            fields = split_nmcli_escaped(raw)
            if len(fields) >= 2 and fields[1] == "802-11-wireless" and fields[0] == ssid:
                return fields[0]
        return None

    def _connect_wifi(self, net):
        ssid = net["ssid"]
        security = net["security"]
        with self._lock:
            if self._wifi_busy or not self._nmcli:
                return
            dev = net.get("device") or self._wifi_dev or ""
            self._wifi_busy = True
            self._wifi_status_msg = f"Connecting to {ssid}…"
        self._notify_change()

        def worker():
            err = ""
            try:
                saved = self._saved_wifi_profile(ssid)
                if saved:
                    cmd = [self._nmcli, "connection", "up", saved]
                elif not security:
                    cmd = [self._nmcli, "device", "wifi", "connect", ssid]
                    if dev:
                        cmd.extend(["ifname", dev])
                else:
                    pw = prompt_wifi_password(ssid, self._gui_env)
                    if pw is None or pw == "":
                        with self._lock:
                            self._wifi_status_msg = ""
                        return
                    cmd = [self._nmcli, "device", "wifi", "connect", ssid, "password", pw]
                    if dev:
                        cmd.extend(["ifname", dev])
                res = subprocess.run(
                    cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=25
                )
                if res.returncode != 0:
                    msg = (res.stderr or res.stdout or "Connection failed").strip().splitlines()[-1]
                    err = f"Failed: {msg}"
                self._refresh_wifi(rescan=False)
            except (OSError, subprocess.SubprocessError) as exc:
                err = f"Failed: {exc}"
            finally:
                with self._lock:
                    self._wifi_busy = False
                    self._wifi_status_msg = err
                self._notify_change()

        self._run_bg(worker)

    def _handle_brightness(self, action, msg):
        if action == "refresh":
            self._run_bg(lambda: (self._refresh_brightness() and self._notify_change()))
            return
        with self._lock:
            info = dict(self._brightness) if self._brightness else None
        if not info:
            return
        target = None
        if action == "scroll":
            delta = msg.get("delta", 0)
            if isinstance(delta, (int, float)) and delta != 0:
                target = info["percent"] + (5 if delta > 0 else -5)
        elif action == "click":
            item = msg.get("item")
            if item == 2002:
                target = info["percent"] + 10
            elif item == 2003:
                target = info["percent"] - 10
            elif isinstance(item, int) and 2100 <= item < 2100 + len(BRIGHTNESS_PRESETS):
                target = BRIGHTNESS_PRESETS[item - 2100]
        if target is None:
            return

        def worker():
            set_backlight_percent(
                info["device"], info["max"], target,
                dev_type=info.get("type", ""), gui_env=self._gui_env,
            )
            if self._refresh_brightness():
                self._notify_change()

        self._run_bg(worker)

    def _handle_audio(self, action, msg):
        if not self._wpctl:
            return
        if action == "refresh":
            self._run_bg(lambda: (self._refresh_audio() and self._notify_change()))
            return
        cmd = None
        if action == "secondary":
            cmd = [self._wpctl, "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle"]
        elif action == "scroll":
            delta = msg.get("delta", 0)
            if isinstance(delta, (int, float)) and delta != 0:
                step = "5%+" if delta > 0 else "5%-"
                cmd = [self._wpctl, "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", step]
        elif action == "click":
            item = msg.get("item")
            if item == 3003:
                cmd = [self._wpctl, "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle"]
            elif item == 3004:
                cmd = [self._wpctl, "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", "10%+"]
            elif item == 3005:
                cmd = [self._wpctl, "set-volume", "@DEFAULT_AUDIO_SINK@", "10%-"]
            elif item == 3007:
                cmd = [self._wpctl, "set-mute", "@DEFAULT_AUDIO_SOURCE@", "toggle"]
            elif isinstance(item, int) and 3100 <= item < 3112:
                idx = item - 3100
                with self._lock:
                    sink = self._sinks[idx] if idx < len(self._sinks) else None
                if sink:
                    cmd = [self._wpctl, "set-default", str(sink["id"])]
            elif isinstance(item, int) and 3200 <= item < 3200 + len(VOLUME_PRESETS):
                pct = VOLUME_PRESETS[item - 3200]
                cmd = [self._wpctl, "set-volume", "@DEFAULT_AUDIO_SINK@", f"{pct}%"]
            elif isinstance(item, int) and 3300 <= item < 3312:
                idx = item - 3300
                with self._lock:
                    src = self._sources[idx] if idx < len(self._sources) else None
                if src:
                    cmd = [self._wpctl, "set-default", str(src["id"])]
        if cmd is None:
            return

        def _persist_mic_muted(muted):
            base = Path(os.environ.get("XDG_STATE_HOME", "") or (Path.home() / ".local/state"))
            if not base.is_absolute():
                base = Path.home() / ".local/state"
            path = base / "tuxintosh-session" / "device-state.json"
            try:
                raw = json.loads(path.read_text(encoding="utf-8"))
                state = raw if isinstance(raw, dict) else {}
            except (OSError, ValueError):
                state = {}
            state["mic_muted"] = bool(muted)
            try:
                path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                tmp = path.with_name(f".device-state-{os.getpid()}.tmp")
                tmp.write_text(json.dumps(state, indent=2, sort_keys=True) + "\n", encoding="utf-8")
                os.chmod(tmp, 0o600)
                os.replace(tmp, path)
            except OSError:
                pass

        def worker():
            clicked_item = msg.get("item") if action == "click" else None
            try:
                subprocess.run(
                    cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                    timeout=3,
                )
                if isinstance(clicked_item, int) and 3200 <= clicked_item < 3200 + len(VOLUME_PRESETS):
                    subprocess.run(
                        [self._wpctl, "set-mute", "@DEFAULT_AUDIO_SINK@", "0"],
                        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                        timeout=3,
                    )
                elif isinstance(clicked_item, int) and 3300 <= clicked_item < 3312:
                    subprocess.run(
                        [self._wpctl, "set-mute", "@DEFAULT_AUDIO_SOURCE@", "0"],
                        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                        timeout=3,
                    )
                    _persist_mic_muted(False)
            except (OSError, subprocess.SubprocessError):
                pass
            if self._refresh_audio():
                if clicked_item == 3007:
                    with self._lock:
                        cur_in = next((s for s in self._sources if s["default"]), self._sources[0] if self._sources else None)
                    if cur_in is not None:
                        _persist_mic_muted(bool(cur_in["muted"]))
                self._notify_change()

        self._run_bg(worker)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--wifi-password":
        raise SystemExit(_prompt_wifi_password_dialog(sys.argv[2]))
    raise SystemExit(0)

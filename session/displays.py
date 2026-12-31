# SPDX-License-Identifier: GPL-3.0-or-later
"""Display policy for the private login. Only the guest clock is synthesized."""
import configparser
import ctypes
import json
import math
import os
from pathlib import Path
import re
import subprocess
import time
from typing import NamedTuple

HERE = Path(__file__).resolve().parent


def valid_name(value):
    # Only connector names can enter Lua rules or launcher arguments.
    return isinstance(value, str) and bool(re.fullmatch(r"[A-Za-z][A-Za-z0-9_.-]{0,62}", value))


class Screen(NamedTuple):
    name: str
    width: int
    height: int
    hz: int
    x: int
    y: int
    # The compositor starts at the preferred resolution. Only use a faster
    # advertised timing at exactly that size. Never interpolate a modeline.
    mode: str = "preferred"
    vrr: bool = False


class _DrmObjProps(ctypes.Structure):
    _fields_ = [
        ("count_props", ctypes.c_uint32),
        ("props", ctypes.POINTER(ctypes.c_uint32)),
        ("prop_values", ctypes.POINTER(ctypes.c_uint64)),
    ]


class _DrmPropRes(ctypes.Structure):
    _fields_ = [
        ("prop_id", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
        ("name", ctypes.c_char * 32),
        ("count_values", ctypes.c_int),
        ("values", ctypes.POINTER(ctypes.c_uint64)),
        ("count_enums", ctypes.c_int),
        ("enums", ctypes.c_void_p),
        ("count_blobs", ctypes.c_int),
        ("blob_ids", ctypes.POINTER(ctypes.c_uint32)),
    ]


_DRM_MODE_OBJECT_CONNECTOR = 0xC0C0C0C0


def _drm_connector_prop_vrr(card, connector_id):
    """Query the DRM KMS 'vrr_capable' connector property via libdrm."""
    try:
        libdrm = ctypes.CDLL("libdrm.so.2")
        libdrm.drmModeObjectGetProperties.restype = ctypes.POINTER(_DrmObjProps)
        libdrm.drmModeObjectGetProperties.argtypes = [
            ctypes.c_int, ctypes.c_uint32, ctypes.c_uint32,
        ]
        libdrm.drmModeGetProperty.restype = ctypes.POINTER(_DrmPropRes)
        libdrm.drmModeGetProperty.argtypes = [ctypes.c_int, ctypes.c_uint32]
    except OSError:
        return False
    try:
        fd = os.open(f"/dev/dri/{card}", os.O_RDONLY | os.O_CLOEXEC)
    except OSError:
        return False
    try:
        props = libdrm.drmModeObjectGetProperties(
            fd, connector_id, _DRM_MODE_OBJECT_CONNECTOR
        )
        if not props:
            return False
        try:
            for i in range(props.contents.count_props):
                prop = libdrm.drmModeGetProperty(fd, props.contents.props[i])
                if not prop:
                    continue
                try:
                    if prop.contents.name == b"vrr_capable":
                        return bool(props.contents.prop_values[i])
                finally:
                    libdrm.drmModeFreeProperty(prop)
        finally:
            libdrm.drmModeFreeObjectProperties(props)
    finally:
        os.close(fd)
    return False


def drm_vrr_capable(name, drm=Path("/sys/class/drm")):
    """Check whether Linux DRM reports VRR capability for a connector."""
    if not valid_name(name):
        return False
    alt = name.replace("HDMI-", "HDMI-A-", 1) if re.fullmatch(r"HDMI-[0-9]+", name) else name
    try:
        for entry in Path(drm).iterdir():
            match = re.fullmatch(r"(card[0-9]+)-(.+)", entry.name)
            if not match or match[2] not in (name, alt):
                continue
            try:
                if (entry / "status").read_text().strip() != "connected":
                    continue
            except OSError:
                continue
            try:
                if (entry / "vrr_capable").read_text().strip() == "1":
                    return True
            except OSError:
                pass
            try:
                conn_id = int((entry / "connector_id").read_text().strip())
            except (OSError, ValueError):
                continue
            if _drm_connector_prop_vrr(match[1], conn_id):
                return True
    except OSError:
        return False
    return False


def vrr_paced_rate(hz, vrr_active):
    """Keep VRR frames cleanly inside the display ceiling (~0.25 ms headroom).

    Fixed-refresh panels retain their exact native rate. On active VRR
    displays, subtracting ceil(hz^2 / 4500) (minimum 2 Hz) maintains a
    constant ~0.24-0.29 ms margin across 120..300 Hz so scheduling jitter
    never collides with the VRR ceiling and triggers VSync backpressure.
    """
    if not vrr_active or hz < 60:
        return hz
    margin = max(2, math.ceil((hz * hz) / 4500.0))
    return max(48, hz - margin)


def native_mode(row, width, height):
    modes = row.get("availableModes")
    if not isinstance(modes, list):
        return "preferred"
    size = f"{width}x{height}"
    fastest = 0
    chosen = "preferred"
    for mode in modes:
        if not isinstance(mode, str) or len(mode) > 40:
            continue
        match = re.fullmatch(size + r"@([0-9]{1,4}(?:\.[0-9]{1,6})?)Hz", mode)
        if match:
            hz = float(match[1])
            if fastest < hz and 10 <= hz <= 1000:
                fastest, chosen = hz, mode[:-2]
    return chosen if fastest + 0.01 >= row["refreshRate"] else "preferred"


def screen(row):
    if not isinstance(row, dict) or not valid_name(row.get("name")):
        return None
    if (row.get("disabled") or row.get("mirrorOf") not in (None, "none", "") or
            row.get("scale") != 1 or row.get("transform", 0) != 0):
        return None
    w, h, x, y = (row.get(k) for k in ("width", "height", "x", "y"))
    if any(type(v) is not int for v in (w, h, x, y)):
        return None
    if not (320 <= w <= 4095 and 320 <= h <= 4095):
        return None
    rate = row.get("refreshRate")
    if type(rate) not in (int, float) or not 10 <= rate <= 1000:
        return None
    hz = min(round(rate), 300)
    vrr = row.get("vrr") is True
    return Screen(row["name"], w, h, hz, x, y, native_mode(row, w, h), vrr)


def select_outputs(rows, primary=None, secondary=None, single=False):
    if not isinstance(rows, list):
        return ()
    active = [s for s in map(screen, rows) if s]
    active.sort(key=lambda s: (s.x, s.y, s.name))
    by_name = {s.name: s for s in active}
    if not active or len(by_name) != len(active):
        return ()
    if ((primary is not None and not valid_name(primary)) or
            (secondary is not None and not valid_name(secondary))):
        return (active[0],)
    first = by_name.get(primary)
    if first is None:
        first = next((s for s in active if s.name != secondary), active[0])
    if (single or len(rows) != 2 or len(active) != 2 or
            (primary and primary != first.name) or
            (secondary and (secondary == first.name or secondary not in by_name))):
        return (first,)
    second = next(s for s in active if s != first)
    if (first.width, first.height) != (second.width, second.height):
        return (first,)
    return first, second


def arguments(screens):
    if not screens:
        return ["--size", "1920x1080", "--rate", "60"]
    first = screens[0]
    rate = min(s.hz for s in screens)
    if all(s.vrr for s in screens):
        if os.environ.get("TUX_VRR_PACING", "1") != "0":
            rate = vrr_paced_rate(rate, True)
    else:
        rate = vrr_target_rate(rate)
    args = ["--primary", first.name, "--size", f"{first.width}x{first.height}",
            "--rate", str(rate)]
    if len(screens) == 2:
        args.extend(["--secondary", screens[1].name])
    return args


def mouse_rules(path):
    """Translate Plasma's per-device libinput preferences into private Lua rules."""
    prefs = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        prefs.read(path, encoding="utf-8")
    except (configparser.Error, UnicodeError):
        return ""
    rules = []
    for section in prefs.sections():
        match = re.fullmatch(r"Libinput\]\[[0-9]+\]\[[0-9]+\]\[([a-zA-Z0-9 ._+-]{1,128})", section)
        if not match:
            continue
        name = match[1].lower().replace(" ", "-")
        device = prefs[section]
        values = []
        try:
            speed = device.getfloat("PointerAcceleration")
            if speed is not None and -1 <= speed <= 1:
                values.append(f"sensitivity={speed}")
        except ValueError:
            pass
        profile = {"1": "flat", "2": "adaptive"}.get(device.get("PointerAccelerationProfile"))
        if profile:
            values.append(f'accel_profile="{profile}"')
        for setting, option in (("NaturalScroll", "natural_scroll"), ("LeftHanded", "left_handed")):
            value = device.get(setting, "").lower()
            if value in ("true", "false"):
                values.append(f"{option}={value}")
        if values:
            rules.append(f'hl.device({{name="{name}", {", ".join(values)}}})\n')
    return "".join(rules)


def render(screens, mouse=""):
    text = (HERE / "desktop.lua").read_text() + mouse
    if any(output.vrr for output in screens):
        # Enable global VRR across all windows on VRR-capable displays.
        text += "hl.config({misc={vrr=1}})\n"
    for index, output in enumerate(screens):
        if not valid_name(output.name):
            raise ValueError("Invalid connector name")
        mode = output.mode
        if mode != "preferred" and not re.fullmatch(
                rf"{output.width}x{output.height}@[0-9]{{1,4}}(?:\.[0-9]{{1,6}})?", mode):
            raise ValueError("Invalid monitor mode")
        vrr_opt = ", vrr=1" if output.vrr else ""
        text += (f'hl.monitor({{output="{output.name}", mode="{mode}", '
                 f'position="{index * output.width}x0", scale=1{vrr_opt}}})\n')
        if index == 0:
            text += f'hl.config({{cursor={{default_monitor="{output.name}"}}}})\n'
        # Keep previous releases on the same monitors during recovery.
        title = "(Tuxintosh|Apfelkern)" + ("" if index == 0 else " — Display 2")
        text += (f'hl.workspace_rule({{workspace="{index+1}", monitor="{output.name}", default=true}})\n'
                 f'hl.window_rule({{name="tuxintosh-{index+1}", match={{initial_title="^{title}$"}}, '
                 f'monitor="{output.name}", fullscreen=true}})\n')
    return text


class Layout:
    def __init__(self, run, log, config):
        self.path = Path(run) / "desktop.lua"
        self.log = log
        self.primary = config.get("primary")
        self.secondary = config.get("secondary")
        self.single = config.get("single", False)
        config_home = Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config")
        self.mouse = mouse_rules(config_home / "kcminputrc") if config_home.is_absolute() else ""
        self.env = None
        self.write(())

    def write(self, screens):
        staged = self.path.with_suffix(".next")
        staged.write_text(render(screens, self.mouse))
        staged.replace(self.path)

    def ctl(self, *args):
        env = self.env or {}
        name = env.get("HYPRLAND_INSTANCE_SIGNATURE", "")
        if not (env.get("TUX_PRIVATE_BUS") == "1" and
                env.get("XDG_SESSION_DESKTOP") == "Tuxintosh" and env.get("WAYLAND_DISPLAY") and
                re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{8,}", name) and not name.isdigit()):
            return None
        try:
            return subprocess.check_output(
                ["/usr/bin/hyprctl", "-i", name, *args], env=env,
                timeout=1.5, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL, text=True)
        except (OSError, subprocess.SubprocessError, UnicodeError):
            return None

    def outputs(self):
        try:
            rows = json.loads(self.ctl("-j", "monitors") or "[]")
        except (ValueError, RecursionError):
            return []
        if not isinstance(rows, list):
            return []
        if self.env:
            for row in rows:
                if isinstance(row, dict) and row.get("vrr") is not True:
                    name = row.get("name")
                    if valid_name(name) and drm_vrr_capable(name):
                        row["vrr"] = True
        return rows

    def _default_layout(self):
        self.write(())
        self.ctl("reload")

    def restore(self):
        # An explicit Ctrl+Alt+Home persists for the rest of this login.
        self.single = True
        self._default_layout()
        self.log("Requested default output layout and one display on next boot")

    def launch_args(self, allow_dual):
        # Query again on every guest boot, including after a cable change.
        # Two identical reports of just the first output can arrive before
        # its neighbor. Give the pair a full second unless single was requested.
        single = self.single or not allow_dual
        previous = ()
        for attempt in range(6):
            if attempt:
                time.sleep(.2)
            selected = select_outputs(self.outputs(), self.primary, self.secondary, single)
            if selected and selected == previous and (single or len(selected) == 2):
                break
            previous = selected
        self.write(selected)
        loaded = self.ctl("reload") is not None
        if len(selected) == 2:
            left, right = selected
            for fallback in (False, True):
                if fallback:
                    if all(s.mode == "preferred" for s in selected):
                        break
                    self.write(tuple(s._replace(mode="preferred") for s in selected))
                    loaded = self.ctl("reload") is not None
                if not loaded:
                    continue
                # Confirm the settled pair, retrying preferred timings before
                # allowing an unsupported refresh to cost the second screen.
                previous = ()
                for _ in range(6):
                    time.sleep(.2)
                    current = select_outputs(self.outputs(), left.name, right.name)
                    if (len(current) == 2 and current == previous and
                            (current[0].width, current[0].height) == (left.width, left.height) and
                            (current[0].x, current[0].y) == (0, 0) and
                            (current[1].x, current[1].y) == (current[0].width, 0)):
                        self.log("Verified two aligned outputs")
                        return arguments(current)
                    previous = current
            # A transient alignment failure only affects this guest boot.
            self.log("Could not confirm dual layout, retrying on next boot")
            self._default_layout()
        if loaded or len(selected) == 2:
            # A mode reload can also change a lone output. Keep
            # the selected connector if present, and never promote a late
            # second display during an explicitly single guest boot.
            primary = selected[0].name if len(selected) == 1 else self.primary
            previous = selected = ()
            for _ in range(6):
                time.sleep(.2)
                current = select_outputs(self.outputs(), primary, self.secondary, single=True)
                if current and current == previous:
                    selected = current
                    break
                previous = current
        self.log("Using one detected display" if selected else "Using fallback guest mode")
        return arguments(selected)

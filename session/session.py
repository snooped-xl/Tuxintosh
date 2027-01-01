#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tuxintosh login controller. The compositor outlives every Mac boot."""
import contextlib
import fcntl
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = Path(__file__).resolve().parent
HOME = Path.home()
PY = '/usr/bin/python3'
STATE = HOME / '.local/state/tuxintosh-session'
READY_KEYS = ('WAYLAND_DISPLAY', 'DISPLAY', 'XAUTHORITY', 'HYPRLAND_INSTANCE_SIGNATURE', 'XDG_CURRENT_DESKTOP', 'HYPRLAND_CMD')
EVENTS = ('session', 'emergency', 'ready', 'outputs',
          'mic-mute', 'volume-mute', 'volume-up', 'volume-down',
          'brightness-up', 'brightness-down',
          'touchpad-toggle', 'touchpad-off', 'touchpad-on',
          'kbd-up', 'kbd-down', 'asus-aura', 'asus-profile', 'asus-rog')
STABLE = 120
HOTKEY_SOCKET = STATE / 'hotkey.sock'
CONSUMER_KEYS = {'volume-up': 0xe9, 'volume-down': 0xea, 'volume-mute': 0xe2}


def _guest_bridge_box():
    """Return the running TuxBridge directory, or None when macOS is inactive."""
    box = mac_installation_root() / 'Users/darwin/Library/Caches/Apfelkern/TuxBridge'
    try:
        info = box.lstat()
    except OSError:
        return None
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid():
        return None
    try:
        active = (box / 'active').lstat()
    except OSError:
        return None
    if not stat.S_ISREG(active.st_mode):
        return None
    return box


def _write_guest_control(box, name, payload):
    """Write an atomic guest control file with the guest owner attribute."""
    temp = f'.{name}-{os.getpid()}-{time.monotonic_ns()}'
    fd = -1
    try:
        fd = os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                     0o600, dir_fd=box)
        with contextlib.suppress(OSError):
            os.setxattr(fd, 'user.idroid.owner', struct.pack('<II', 501, 20))
        os.write(fd, payload)
        os.close(fd)
        fd = -1
        os.replace(temp, name, src_dir_fd=box, dst_dir_fd=box)
        return True
    except OSError:
        if fd >= 0:
            with contextlib.suppress(OSError):
                os.close(fd)
        with contextlib.suppress(OSError):
            os.unlink(temp, dir_fd=box)
        return False


def _guest_hud(payload):
    """Display a native macOS HUD inside Tuxintosh when the guest is active."""
    box_path = _guest_bridge_box()
    if box_path is None:
        return False
    try:
        box = os.open(str(box_path), os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW)
    except OSError:
        return False
    try:
        data = json.dumps(payload, separators=(',', ':'), ensure_ascii=True).encode('ascii')
        if len(data) > 1024:
            return False
        return _write_guest_control(box, 'host-hud.json', data + b'\n')
    finally:
        os.close(box)


def _hotkey_socket(env=None):
    source = os.environ if env is None else env
    override = source.get('TUX_HOTKEY_SOCKET')
    if isinstance(override, str) and override.startswith('/'):
        return Path(override)
    return HOTKEY_SOCKET


def _send_guest_consumer(usage, env=None):
    """Inject one HID Consumer Control key into the running macOS guest."""
    path = _hotkey_socket(env)
    try:
        info = path.lstat()
    except OSError:
        return False
    if (not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid()
            or info.st_mode & 0o077):
        return False
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as sock:
            sock.settimeout(0.25)
            sock.sendto(f'K {int(usage):x}\n'.encode('ascii'), str(path))
        return True
    except OSError:
        return False


def _guest_audio_hotkey(event, env=None):
    """Route a volume key to macOS so the native HUD and CoreAudio handle it."""
    usage = CONSUMER_KEYS.get(event)
    if usage is None:
        return False
    box = _guest_bridge_box()
    if box is None or not (box / 'host-mixer').is_file() or not (box / 'sound.json').is_file():
        return False
    return _send_guest_consumer(usage, env)


def _hud(title, subtitle='', icon='volume', level=None, accent='blue', muted=False, note='', env=None):
    target_env = dict(os.environ if env is None else env)
    if not target_env.get('HYPRLAND_INSTANCE_SIGNATURE'):
        return
    if not target_env.get('XDG_RUNTIME_DIR'):
        target_env['XDG_RUNTIME_DIR'] = f'/run/user/{os.getuid()}'
    payload = {'icon': icon, 'title': title, 'subtitle': subtitle, 'accent': accent, 'muted': muted}
    if level is not None:
        payload['level'] = max(0.0, min(1.0, float(level)))
    if note:
        payload['note'] = note
    if _guest_hud(payload):
        return
    hud_script = HERE / 'hud.py'
    if hud_script.is_file():
        with contextlib.suppress(Exception):
            mod = runpy.run_path(str(hud_script))
            if mod['send_hud'](payload, env=target_env):
                return
    msg = f'{title}: {subtitle}' if subtitle else title
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        subprocess.run(['/usr/bin/hyprctl', 'dismissnotify'], env=target_env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=0.5)
        subprocess.run(['/usr/bin/hyprctl', 'notify', '-1', '1400', 'rgb(2a84ff)', msg],
                       env=target_env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=0.5)


def _wpctl_read_volume(target, env=None):
    try:
        out = subprocess.check_output(['/usr/bin/wpctl', 'get-volume', target], env=env,
                                      text=True, stderr=subprocess.DEVNULL, timeout=1.5).strip()
    except (OSError, subprocess.SubprocessError):
        return None, False
    m = re.search(r'([0-9]+(?:\.[0-9]+)?)', out)
    pct = round(float(m.group(1)) * 100) if m else 0
    return pct, ('MUTED' in out)


def _hyprsunset_set_gamma(pct, env):
    if not os.access('/usr/bin/hyprsunset', os.X_OK) or not env.get('HYPRLAND_INSTANCE_SIGNATURE'):
        return False
    clamped = max(15, min(100, int(round(pct))))
    r = subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'gamma', str(clamped)], env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=1.5)
    if r.returncode == 0:
        subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'identity'], env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=1.5)
        return True
    with contextlib.suppress(OSError):
        subprocess.Popen(['/usr/bin/hyprsunset', '--identity'], env=env,
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
    for _ in range(15):
        time.sleep(0.05)
        r = subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'gamma', str(clamped)], env=env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=1.5)
        if r.returncode == 0:
            subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'identity'], env=env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=1.5)
            return True
    return False


def _step_brightness(delta, env):
    bl_root = Path('/sys/class/backlight')
    devs = []
    with contextlib.suppress(OSError):
        devs = sorted(p for p in bl_root.iterdir() if p.is_dir())
    order = {'raw': 0, 'platform': 1, 'firmware': 2}
    def dev_type(entry):
        try:
            return (entry / 'type').read_text().strip()
        except OSError:
            return ''
    dev = min(devs, key=lambda e: (order.get(dev_type(e), 3), e.name)) if devs else None
    kind = dev_type(dev) if dev else ''
    use_gamma = (dev is None) or (kind != 'raw' and os.access('/usr/bin/hyprsunset', os.X_OK))
    rt = env.get('XDG_RUNTIME_DIR') or f'/run/user/{os.getuid()}'
    state_file = Path(rt) / 'tuxintosh-brightness.state'
    cur_pct, max_val = 100, 0
    if use_gamma and state_file.is_file():
        with contextlib.suppress(OSError, ValueError):
            cur_pct = max(15, min(100, int(state_file.read_text().strip())))
    elif use_gamma and env.get('HYPRLAND_INSTANCE_SIGNATURE'):
        with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
            out = subprocess.check_output(['/usr/bin/hyprctl', 'hyprsunset', 'gamma'], env=env,
                                          text=True, stderr=subprocess.DEVNULL, timeout=1.0).strip()
            if out:
                cur_pct = max(15, min(100, round(float(out.split()[0]))))
    if dev is not None:
        try:
            max_val = int((dev / 'max_brightness').read_text().strip())
            cur_val = int((dev / 'brightness').read_text().strip())
            if max_val > 0 and not use_gamma:
                cur_pct = round(max(0, min(max_val, cur_val)) * 100 / max_val)
        except (OSError, ValueError):
            max_val = 0
    elif not use_gamma and state_file.is_file():
        with contextlib.suppress(OSError, ValueError):
            cur_pct = int(state_file.read_text().strip())
    min_pct = 15 if use_gamma else 2
    target_pct = max(min_pct, min(100, cur_pct + delta))
    hw_ok = False
    if dev is not None and max_val > 0:
        raw = max(1 if max_val >= 20 else 0, min(max_val, round(target_pct * max_val / 100)))
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            res = subprocess.run(
                ['/usr/bin/busctl', 'call', 'org.freedesktop.login1',
                 '/org/freedesktop/login1/session/auto', 'org.freedesktop.login1.Session',
                 'SetBrightness', 'ssu', 'backlight', dev.name, str(raw)],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=2)
            if res.returncode == 0:
                hw_ok = True
                target_pct = round(raw * 100 / max_val)
    gamma_ok = _hyprsunset_set_gamma(target_pct, env) if use_gamma else False
    if not use_gamma and kind == 'raw' and os.access('/usr/bin/hyprsunset', os.X_OK):
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'gamma', '100'], env=env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=0.5)
    if not hw_ok and not gamma_ok:
        return
    with contextlib.suppress(OSError):
        state_file.write_text(f'{target_pct}\n')
    _hud('Brightness', f'{target_pct}%', icon='brightness', level=target_pct / 100.0,
         accent='amber', note='GPU LUT' if gamma_ok else '', env=env)


def _resolve_control_center_app():
    """Resolve the installed ROG Control Center bundle inside the Mac guest."""
    root = mac_installation_root()
    candidates = []
    override = os.environ.get('TUX_CONTROL_CENTER_APP')
    if override:
        candidates.append(override)
    candidates.append('/Applications/ROG Control Center.app')
    with contextlib.suppress(OSError, ValueError, TypeError):
        manifest = json.loads((root / 'Library/Application Support/Apfelkern/LinuxApps/manifest.json').read_text())
        rows = manifest.get('apps') if isinstance(manifest, dict) else None
        if isinstance(rows, dict):
            for row in rows.values():
                if (isinstance(row, dict)
                        and row.get('desktop_id') == 'org.opengamingcollective.rog-control-center'
                        and isinstance(row.get('bundle'), str) and row['bundle'].endswith('.app')
                        and '/' not in row['bundle'] and '..' not in row['bundle']):
                    candidates.append('/Applications/' + row['bundle'])
    for app in candidates:
        if (isinstance(app, str) and app.startswith('/Applications/') and app.endswith('.app')
                and '..' not in app and (root / app.lstrip('/')).is_dir()):
            return app
    return ''


def _handle_extra_hardware(kind, env):
    if kind in ('kbd-up', 'kbd-down'):
        up = (kind == 'kbd-up')
        if os.access('/usr/bin/asusctl', os.X_OK):
            with contextlib.suppress(OSError, subprocess.SubprocessError):
                r = subprocess.run(['/usr/bin/asusctl', 'leds', 'next' if up else 'prev'],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, timeout=2)
                if r.returncode == 0:
                    _hud('Keyboard Light', 'Brighter' if up else 'Dimmer', icon='kbd', accent='cyan', env=env)
                    return
        for led in sorted(Path('/sys/class/leds').glob('*kbd_backlight*')):
            with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
                mx = int((led / 'max_brightness').read_text().strip())
                cur = int((led / 'brightness').read_text().strip())
                nxt = max(0, min(mx, cur + (1 if up else -1)))
                r = subprocess.run(['/usr/bin/busctl', 'call', 'org.freedesktop.login1',
                                    '/org/freedesktop/login1/session/auto',
                                    'org.freedesktop.login1.Session', 'SetBrightness', 'ssu',
                                    'leds', led.name, str(nxt)],
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL, timeout=2)
                if r.returncode == 0:
                    _hud('Keyboard Light', f'{nxt}/{mx}', icon='kbd',
                         level=(nxt / mx) if mx > 0 else 0.0, accent='cyan', env=env)
                    return
    elif kind == 'asus-aura' and os.access('/usr/bin/asusctl', os.X_OK):
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            r = subprocess.run(['/usr/bin/asusctl', 'aura', 'effect', '--next-mode'],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=2)
            if r.returncode == 0:
                _hud('Keyboard Aura', 'Next Effect', icon='aura', accent='purple',
                     note='RGB lighting updated', env=env)
    elif kind == 'asus-profile' and os.access('/usr/bin/asusctl', os.X_OK):
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            subprocess.run(['/usr/bin/asusctl', 'profile', 'next'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=2)
            out = subprocess.check_output(['/usr/bin/asusctl', 'profile', 'get'],
                                          text=True, stderr=subprocess.DEVNULL, timeout=2)
            first = out.strip().splitlines()[0] if out.strip() else 'Switched'
            prof = first.split(':')[-1].replace('Active profile is', '').strip() or 'Switched'
            lvl = {'quiet': 0.22, 'balanced': 0.56, 'performance': 1.0}.get(prof.lower(), 0.56)
            col = {'quiet': 'cyan', 'balanced': 'blue', 'performance': 'orange'}.get(prof.lower(), 'blue')
            _hud('Performance', prof, icon='profile', level=lvl, accent=col, env=env)
    elif kind == 'asus-rog':
        app_path = _resolve_control_center_app()
        if app_path:
            toggle_guest_app(app_path, 'ROG Control', icon='rog', accent='red')
        # Never launch the host Linux window over Tuxintosh. The user asked for
        # the guest ROG Control Center only.


def normalize_priority():
    """Reset degraded CPU nice and IDLE I/O class inherited from display managers.

    Policy daemons such as ananicy-cpp assign display managers (plasmalogin,
    sddm, gdm, lightdm, greetd) to low-priority Launcher/BG_CPUIO profiles
    (e.g. nice +16 and IOPRIO_CLASS_IDLE). Because a standalone session is
    spawned directly by the display manager instead of systemd --user, the
    entire compositor, GPU server, and audio stack would otherwise inherit
    background CPU/IO starvation.
    """
    with contextlib.suppress(OSError):
        if os.getpriority(os.PRIO_PROCESS, 0) > 0:
            os.setpriority(os.PRIO_PROCESS, 0, 0)
    with contextlib.suppress(OSError, AttributeError):
        import ctypes
        libc = ctypes.CDLL('libc.so.6')
        # Linux x86_64 SYS_ioprio_get=252, SYS_ioprio_set=251, IOPRIO_WHO_PROCESS=1
        current = libc.syscall(252, 1, 0)
        if current >= 0:
            cls = current >> 13
            data = current & 0x1fff
            if cls == 3 or (cls == 2 and data > 4):
                # IOPRIO_CLASS_BE=2, normal priority=4
                libc.syscall(251, 1, 0, (2 << 13) | 4)


def record(text):
    # No login details, terminal text, window titles or guest logs.
    with contextlib.suppress(OSError):
        STATE.mkdir(mode=0o700, parents=True, exist_ok=True)
        path = STATE / 'session.log'
        if path.exists() and path.stat().st_size > 65536:
            path.replace(STATE / 'previous.log')
        with path.open('a') as f:
            print(time.strftime('%Y-%m-%d %H:%M:%S'), text, file=f)


def version(path):
    """Return a verified launcher in a built Tuxintosh checkout."""
    if not path or not isinstance(path, (str, Path)) or not Path(path).is_absolute():
        return None
    try:
        root = Path(path).resolve(strict=True)
        files = ('scripts/tuxintosh-launch', 'build/runtime/kernel/ikernel', 'build/metal/kernel/ikernel')
        # A recovery checkout may still ship the original host executable.
        hosts = ('build/runtime/bin/tuxintosh', 'build/runtime/bin/apfelkern')

        def executable(name):
            return (root / name).is_file() and os.access(root / name, os.X_OK)

        if all(map(executable, files)) and any(map(executable, hosts)):
            return root / files[0]
    except (OSError, ValueError, RuntimeError):
        pass
    return None


def configuration():
    try:
        data = json.loads((HERE / 'login.json').read_text())
        if isinstance(data, dict) and data.get('format') == 'tuxintosh-login-1':
            return data
    except (OSError, ValueError):
        pass
    return {}


def packages():
    config = configuration()
    current = version(config.get('checkout'))
    previous = version(config.get('previous'))
    return current, previous if previous != current else None


def notify(kind):
    path = os.environ.get('TUX_CONTROL', '')
    if not path:
        return 1
    args = {k: os.environ[k] for k in READY_KEYS if k in os.environ} if kind == 'ready' else {}
    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
        s.settimeout(1)
        try:
            s.sendto(json.dumps([kind, args]).encode(), path)
        except OSError:
            return 1
    return 0


def read_event(chan):
    try:
        data = chan.recv(4096)
        kind, info = json.loads(data)
        if kind not in EVENTS or not isinstance(info, dict):
            return None, {}
        if not all(k in READY_KEYS and isinstance(v, str) and '\0' not in v for k, v in info.items()):
            return None, {}
        return kind, info
    except (OSError, ValueError, TypeError, RecursionError):
        return None, {}


def stop(p):
    if p and p.poll() is None:
        p.terminate()
        try:
            p.wait(4)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(3)

# Keep one idle connection across Mac reboots. Hyprland owns XWayland, and
# disconnecting the last client can invalidate the next launch's DISPLAY.
# Run Xlib in a small child so a dead server cannot terminate the controller
# via Xlib's fatal I/O handler. Never select events, inspect windows or grab input.


def hold_display():
    import ctypes as c
    if os.getenv('TUX_PRIVATE_BUS') != '1' or os.getenv('XDG_SESSION_DESKTOP') != 'Tuxintosh':
        return 77
    if not re.fullmatch(r':[0-9]{1,6}(?:\.[0-9]+)?', os.getenv('DISPLAY', '')):
        return 78
    x = c.CDLL('libX11.so.6')
    x.XOpenDisplay.argtypes = [c.c_char_p]
    x.XOpenDisplay.restype = c.c_void_p
    x.XSync.argtypes = [c.c_void_p, c.c_int]
    x.XCloseDisplay.argtypes = [c.c_void_p]
    d = x.XOpenDisplay(None)
    if not d:
        return 1
    while os.read(0, 1) == b'?':
        x.XSync(d, 1)
        os.write(1, b'+')
    x.XCloseDisplay(d)
    return 0


class DisplayLease:

    def __init__(self):
        self.proc = None

    def close(self):
        p, self.proc = self.proc, None
        if p is None:
            return
        p.stdin.close()
        p.stdout.close()
        try:
            p.wait(.2)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()

    def check(self, env):
        import select
        if not env.get('DISPLAY'):
            return False
        for attempt in range(2):
            try:
                if self.proc is None:
                    self.proc = subprocess.Popen([PY, '-IB', HERE / 'session.py', 'hold-display'],
                        env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                        stderr=subprocess.DEVNULL, bufsize=0)
                p = self.proc
                p.stdin.write(b'?')
                if select.select([p.stdout], [], [], 1.6)[0] and p.stdout.read(1) == b'+':
                    return True
            except OSError:
                pass
            self.close()
            if attempt == 0:
                time.sleep(.2)
        return False


class Restarts:

    def __init__(self):
        self.failures = 0

    def reset(self):
        self.failures = 0

    def closed(self, uptime):
        if uptime >= STABLE:
            self.reset()
        self.failures += 1
        return (2, 4, None)[min(self.failures, 3) - 1]


class Controller:

    def __init__(self, env, layout=None):
        self.layout = layout
        self.env = env
        self.ui_env = dict(env, GDK_BACKEND='wayland', TUX_RECOVERY_LAYER='1',
                         GTK_USE_PORTAL='0', GIO_USE_VFS='local', GSETTINGS_BACKEND='memory', NO_AT_BRIDGE='1')
        self.normal, self.previous = packages()
        self.boot = self.pipe = self.dialog = self.splash = None
        self.reason = None
        self.next = time.monotonic()
        self.plan = 'restart'
        self.history = Restarts()
        self.exiting = self.done = self.closing = False
        self.lost_ui = 0
        self.reason_exit = None
        self.mode = 'restart'
        self.display = DisplayLease()
        self.retry_wayland = self.wayland_boot = False

    def boot_target(self):
        self.normal, self.previous = packages()
        env = self.env.copy()
        env.pop('TUX_DUAL_DISPLAY', None)
        launch = self.previous if self.mode == 'previous' else self.normal
        args = []
        if self.layout and launch:
            kernel = launch.parents[1] / 'build/metal/kernel'
            dual = self.mode == 'restart' and all(
                p.is_file() and os.access(p, os.X_OK)
                for p in (kernel / 'ikernel-dual', kernel / 'loginwindow-dual')
            )
            # Older checkout launchers may predate explicit output options.
            layout_args = self.layout.launch_args(dual)
            if self.mode != 'previous':
                args = layout_args
        return launch, env, args

    def boot_mac(self):
        self.mode = self.plan
        self.plan = None
        launcher, boot_env, args = self.boot_target()
        record('Requesting two Mac displays' if '--secondary' in args else 'Requesting one Mac display')
        self.next = None
        if not launcher:
            self.show('launcher')
            return
        boot_env.pop('TUX_RECOVER_WAYLAND', None)
        if boot_env.get('WAYLAND_DISPLAY') and boot_env.get('TUX_PRIVATE_BUS') == '1':
            # Use only this login's original display. No guessing other
            # sessions' DISPLAYs or modifying their environment.
            if self.retry_wayland or not self.display.check(boot_env):
                boot_env['TUX_RECOVER_WAYLAND'] = '1'
                record('Using native Wayland for display recovery')
            else:
                record('XWayland connection verified')
        self.wayland_boot = boot_env.get('TUX_RECOVER_WAYLAND') == '1'
        self.retry_wayland = False
        a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        try:
            self.boot = subprocess.Popen([PY, '-IB', HERE / 'guard.py', str(b.fileno()), launcher, self.mode, *args],
                     pass_fds=(b.fileno(),), env=boot_env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                     stderr=subprocess.DEVNULL, start_new_session=True)
        except OSError:
            a.close()
            self.show('launcher')
            return
        finally:
            b.close()
        a.setblocking(False)
        self.pipe = a
        self.reason_exit = None
        self.closing = False
        self.running_since = None
        record('Started dedicated Mac guard in ' + self.mode + ' mode')
        self.status('start')

    def status(self, stage=None):
        stop(self.splash)
        self.splash = None
        if stage and not self.dialog and not self.exiting:
            with contextlib.suppress(OSError):
                self.splash = subprocess.Popen([PY, '-IB', HERE / 'status.py', stage], env=self.ui_env,
                    stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def send(self, cmd):
        if self.pipe:
            with contextlib.suppress(OSError):
                self.pipe.send(cmd.encode())

    def show(self, reason):
        if self.exiting or self.done:
            return
        if self.dialog:
            if reason != 'stuck':
                return
            stop(self.dialog)
        self.status()
        self.next = None
        self.reason = reason
        args = [PY, '-IB', HERE / 'recovery.py', '--reason', reason, '--count', str(self.history.failures)]
        if self.boot and not self.closing:
            args.append('--alive')
        if not self.previous:
            args.append('--no-previous')
        if not self.normal:
            args.append('--no-safe')
        record('Recovery menu ' + reason)
        try:
            self.dialog = subprocess.Popen(args, stdout=subprocess.PIPE, stdin=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, env=self.ui_env)
        except OSError:
            self.leave()

    def leave(self):
        self.exiting = True
        self.next = None
        self.plan = 'logout'
        stop(self.dialog)
        self.dialog = None
        self.status()
        if self.boot:
            self.closing = True
            self.send('halt')
        else:
            self.done = True

    def on_command(self, key):
        if key not in ('emergency', 'session') or self.exiting or self.done:
            return
        if self.closing:
            return
        self.show(key)

    def on_action(self, action):
        if self.reason == 'stuck':
            self.send('force' if action == 'force' else 'wait')
            self.status('stop')
            return
        if action == 'resume':
            if self.boot:
                self.send('resume')
                return
            if self.reason_exit in ('blocked', 'error'):
                self.show('blocked' if self.reason_exit == 'blocked' else 'startup')
            elif self.history.failures >= 3:
                self.show('crash-loop')
            else:
                self.plan = 'restart'
                self.next = time.monotonic() + 1
            return
        if action not in ('restart', 'safe', 'previous', 'logout'):
            # A failed menu must not abandon a running Mac or loop forever.
            self.lost_ui += 1
            if self.lost_ui == 1:
                self.ui_env['TUX_RECOVERY_LAYER'] = '0'
                self.show(self.reason)
            elif not self.boot:
                self.leave()
            else:
                record('Menu unavailable, Mac left running')
            return
        self.history.reset()
        self.plan = action
        if self.boot:
            self.closing = True
            self.send('halt')
            self.status('stop')
        elif action == 'logout':
            self.leave()
        else:
            self.next = time.monotonic() + .2

    def drain(self):
        if self.pipe is None:
            return
        while True:
            try:
                data = self.pipe.recv(128)
            except (BlockingIOError, ConnectionResetError):
                return
            if not data:
                return
            event = data.decode('ascii', 'ignore')
            if event == 'running':
                self.running_since = time.monotonic()
                self.status()
            elif event == 'closing':
                self.closing = True
                if not self.dialog:
                    self.status('stop')
            elif event == 'freeze' and not self.closing:
                self.show('freeze')
            elif event == 'stuck':
                self.show('stuck')
            elif event.startswith('boot-exit ') and not self.wayland_boot:
                # Allow one native Wayland retry if the display died in
                # between the round trip and Qt startup. Do not change the
                # backend after a successful boot or a guest crash.
                if ('step=scratch' not in event and
                        ('status=250 ' in event or re.search(r'hint=(?:x-auth|xcb|qpa|qt-plugin|driver)$', event))):
                    self.retry_wayland = True
            elif event in ('lost', 'graphics', 'blocked', 'startup', 'error'):
                self.reason_exit = event
            record('Guard ' + event)

    def ended(self, rc):
        self.drain()
        self.pipe.close()
        self.boot = self.pipe = None
        self.closing = False
        self.status()
        if self.reason == 'stuck' and self.dialog:
            stop(self.dialog)
            self.dialog = None
        if self.exiting or self.plan == 'logout':
            self.done = True
            return
        if self.plan in ('restart', 'safe', 'previous'):
            self.next = time.monotonic() + .4
            return
        if self.reason_exit == 'blocked':
            self.show('blocked')
            return
        if self.reason_exit == 'error' or rc != 0:
            self.show('cleanup')
            return
        age = time.monotonic() - self.running_since if self.running_since is not None else 0
        delay = self.history.closed(age)
        if self.dialog:
            return
        if delay is None:
            self.show('crash-loop')
        else:
            # An early display failure is still the requested one-shot boot.
            self.plan = self.mode if self.retry_wayland else 'restart'
            self.next = time.monotonic() + delay
            self.status('restart')
            record('Automatic restart in ' + str(delay) + ' seconds')

    def tick(self):
        if self.boot:
            self.drain()
            rc = self.boot.poll()
            if rc is not None:
                self.ended(rc)
        if self.dialog and self.dialog.poll() is not None:
            child = self.dialog
            self.dialog = None
            out = child.stdout.read(128).decode('ascii', 'ignore').strip()
            child.stdout.close()
            self.on_action(out if child.returncode == 0 else '')
        if self.splash and self.splash.poll() is not None:
            self.splash = None
        if self.next is not None and not self.boot and not self.dialog and not self.exiting and time.monotonic() >= self.next:
            self.boot_mac()


def mac_installation_root():
    """Resolve the active Mac root using the same migration order as the launcher."""
    default = HOME / '.local/share'
    data = Path(os.environ.get('XDG_DATA_HOME') or default)
    if not data.is_absolute():
        data = default
    for folder in (data / 'Tuxintosh', data / 'Apfelkern',
                   default / 'Tuxintosh', default / 'Apfelkern'):
        root = folder / 'root'
        if (root / 'sbin/launchd').is_file():
            return root
    return data / 'Tuxintosh' / 'root'


def host_launch_request(app_path, portal_id='', toggle=False):
    """Queue a generic launch, raise, or close request for any Mac app bundle."""
    if not (isinstance(app_path, str) and app_path.startswith('/Applications/') and
            app_path.endswith('.app') and '..' not in app_path):
        return False
    portal_id = str(portal_id) if str(portal_id).isdigit() else ''
    caches = mac_installation_root() / 'Users/darwin/Library/Caches/Apfelkern'
    if not caches.is_dir():
        return False
    verb = 'toggle' if toggle else 'reopen'
    payload = f'{verb}:{portal_id}:{app_path}\n' if portal_id else f'{app_path}\n'
    tmp = caches / f'.host-launch-{os.getpid()}'
    try:
        fd = os.open(str(tmp), os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW, 0o600)
        try:
            with contextlib.suppress(OSError):
                os.setxattr(fd, 'user.idroid.owner', struct.pack('<II', 501, 20))
            os.write(fd, payload.encode('utf-8'))
        finally:
            os.close(fd)
        os.replace(tmp, caches / 'host-launch')
        return True
    except OSError:
        with contextlib.suppress(OSError):
            tmp.unlink()
        return False


def guest_app_launch_state(app_path):
    """Read a Mac bundle's Linux portal id and whether its window is already open."""
    root = mac_installation_root()
    app_bundle = root / app_path.lstrip('/')
    portal_id = ''
    has_window = False
    if app_bundle.is_dir():
        with contextlib.suppress(OSError, ValueError):
            info = plistlib.loads((app_bundle / 'Contents/Info.plist').read_bytes())
            cid = info.get('TuxintoshClientIndex') or info.get('ApfelkernClientIndex')
            if isinstance(cid, int) and cid > 0:
                portal_id = str(cid)
        if portal_id:
            portal_dir = root / 'Library/Application Support/Apfelkern/LinuxApps' / portal_id
            with contextlib.suppress(OSError):
                with os.scandir(portal_dir) as entries:
                    has_window = any(
                        e.name.startswith('win-') and e.name.endswith('.json') and
                        e.is_file(follow_symlinks=False)
                        for e in entries
                    )
    return portal_id, has_window


def toggle_guest_app(app_path, title=None, icon='app', accent='blue'):
    """Open, raise, or close any Mac app inside the running guest."""
    portal_id, has_window = guest_app_launch_state(app_path)
    if not host_launch_request(app_path, portal_id, toggle=has_window):
        return 1
    _hud(title or Path(app_path).stem, 'Toggling…' if has_window else 'Opening…',
         icon=icon, accent=accent, note='Inside Tuxintosh')
    return 0


def _hypr_env():
    env = dict(os.environ)
    if not env.get('XDG_RUNTIME_DIR'):
        env['XDG_RUNTIME_DIR'] = f'/run/user/{os.getuid()}'
    return env


def is_asus_auto_brightness():
    path = Path('/sys/class/firmware-attributes/asus-armoury/attributes/screen_auto_brightness/current_value')
    try:
        return path.read_text().strip() == '1'
    except OSError:
        return False


def adjust_brightness(delta_text):
    """Step display brightness via systemd-logind, with hyprsunset CRTC LUT fallback."""
    try:
        delta = int(delta_text)
    except ValueError:
        return 64
    env = _hypr_env()
    bl_root = Path('/sys/class/backlight')
    devs = []
    with contextlib.suppress(OSError):
        devs = sorted(p for p in bl_root.iterdir() if p.is_dir())
    order = {'raw': 0, 'platform': 1, 'firmware': 2}
    def dev_type(entry):
        try:
            return (entry / 'type').read_text().strip()
        except OSError:
            return ''
    dev = min(devs, key=lambda e: (order.get(dev_type(e), 3), e.name)) if devs else None
    kind = dev_type(dev) if dev else ''
    use_gamma = (dev is None) or (kind != 'raw' and os.access('/usr/bin/hyprsunset', os.X_OK))
    state_file = Path(env['XDG_RUNTIME_DIR']) / 'tuxintosh-brightness.state'

    cur_pct = 100
    max_val = 0
    if use_gamma and state_file.is_file():
        with contextlib.suppress(OSError, ValueError):
            cur_pct = max(15, min(100, int(state_file.read_text().strip())))
    elif use_gamma and env.get('HYPRLAND_INSTANCE_SIGNATURE'):
        with contextlib.suppress(OSError, ValueError, subprocess.SubprocessError):
            out = subprocess.check_output(['/usr/bin/hyprctl', 'hyprsunset', 'gamma'], env=env,
                                          text=True, stderr=subprocess.DEVNULL, timeout=1.0).strip()
            if out:
                cur_pct = max(15, min(100, round(float(out.split()[0]))))
    if dev is not None:
        try:
            max_val = int((dev / 'max_brightness').read_text().strip())
            cur_val = int((dev / 'brightness').read_text().strip())
            if max_val > 0 and not use_gamma:
                cur_pct = round(max(0, min(max_val, cur_val)) * 100 / max_val)
        except (OSError, ValueError):
            max_val = 0
    elif not use_gamma and state_file.is_file():
        with contextlib.suppress(OSError, ValueError):
            cur_pct = int(state_file.read_text().strip())

    min_pct = 15 if use_gamma else 2
    target_pct = max(min_pct, min(100, cur_pct + delta))
    hw_ok = False
    if dev is not None and max_val > 0:
        raw = max(1 if max_val >= 20 else 0, min(max_val, round(target_pct * max_val / 100)))
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            res = subprocess.run(
                ['/usr/bin/busctl', 'call', 'org.freedesktop.login1',
                 '/org/freedesktop/login1/session/auto', 'org.freedesktop.login1.Session',
                 'SetBrightness', 'ssu', 'backlight', dev.name, str(raw)],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                timeout=2)
            if res.returncode == 0:
                hw_ok = True
                target_pct = round(raw * 100 / max_val)

    gamma_ok = False
    if use_gamma:
        gamma_ok = _hyprsunset_set_gamma(target_pct, env)
    elif kind == 'raw' and os.access('/usr/bin/hyprsunset', os.X_OK):
        # Native GPU backlight available: ensure gamma stays at neutral 100%.
        with contextlib.suppress(OSError, subprocess.SubprocessError):
            subprocess.run(['/usr/bin/hyprctl', 'hyprsunset', 'gamma', '100'], env=env,
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=0.5)

    if not hw_ok and not gamma_ok:
        return 1
    with contextlib.suppress(OSError):
        state_file.write_text(f'{target_pct}\n')
    note = 'GPU LUT' if gamma_ok else ('RCC Auto-Brightness On' if is_asus_auto_brightness() else '')
    _hud('Brightness', f'{target_pct}%', icon='brightness', level=target_pct / 100.0, accent='amber', note=note)
    return 0


def handle_volume(action):
    """Handle hardware Volume +/-/Mute and Mic Mute keys via PipeWire wpctl."""
    if action in ('up', 'down', 'mute') and _guest_audio_hotkey('volume-' + action):
        return 0
    wpctl = '/usr/bin/wpctl'
    if not os.access(wpctl, os.X_OK):
        return 1
    try:
        if action == 'up':
            subprocess.run([wpctl, 'set-mute', '@DEFAULT_AUDIO_SINK@', '0'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5)
            subprocess.run([wpctl, 'set-volume', '-l', '1.0', '@DEFAULT_AUDIO_SINK@', '5%+'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5)
            pct, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@')
            if pct is not None:
                _hud('Volume', 'Muted' if muted else f'{pct}%', icon='volume',
                     level=pct / 100.0, accent='red' if muted else 'blue', muted=muted)
            return 0
        if action == 'down':
            subprocess.run([wpctl, 'set-volume', '@DEFAULT_AUDIO_SINK@', '5%-'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5)
            pct, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@')
            if pct is not None:
                _hud('Volume', 'Muted' if muted else f'{pct}%', icon='volume',
                     level=pct / 100.0, accent='red' if muted else 'blue', muted=muted)
            return 0
        if action == 'mute':
            subprocess.run([wpctl, 'set-mute', '@DEFAULT_AUDIO_SINK@', 'toggle'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5)
            pct, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@')
            if pct is not None:
                _persist_device_state('speaker_muted', muted)
                _hud('Volume', 'Muted' if muted else f'{pct}%', icon='volume',
                     level=pct / 100.0, accent='red' if muted else 'blue', muted=muted)
            return 0
        if action == 'mic-mute':
            subprocess.run([wpctl, 'set-mute', '@DEFAULT_AUDIO_SOURCE@', 'toggle'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1.5)
            _, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SOURCE@')
            _persist_device_state('mic_muted', muted)
            _hud('Microphone', 'Muted' if muted else 'Active', icon='mic',
                 accent='red' if muted else 'green', muted=muted,
                 note='Audio input muted' if muted else 'Audio input live')
            return 0
    except (OSError, subprocess.SubprocessError):
        return 1
    return 64


def _device_state():
    path = HERE / 'device_state.py'
    return runpy.run_path(str(path)) if path.is_file() else None


def _persist_device_state(key, value):
    api = _device_state()
    if api is None:
        return
    path = STATE / 'device-state.json'
    state = api['load_state'](path)
    state[key] = bool(value)
    api['save_state'](state, path)


def handle_touchpad(action):
    """Toggle internal laptop touchpad(s) cleanly in Hyprland via hl.device."""
    if action not in ('toggle', 'on', 'off'):
        return 64
    env = _hypr_env()
    try:
        raw = subprocess.check_output(['/usr/bin/hyprctl', '-j', 'devices'], env=env,
                                      text=True, stderr=subprocess.DEVNULL, timeout=2)
        data = json.loads(raw)
    except (OSError, subprocess.SubprocessError, ValueError):
        return 1
    mice = [m['name'] for m in data.get('mice', []) if isinstance(m.get('name'), str)]
    pads = [name for name in mice if 'touchpad' in name.lower()]
    if not pads:
        return 1
    # Precision I2C touchpads (e.g. ASCP1200) also register a sibling '-mouse' node.
    targets = list(pads)
    for pad in pads:
        if pad.lower().endswith('-touchpad'):
            prefix = pad[:-len('-touchpad')]
            sibling = prefix + '-mouse'
            if sibling in mice and sibling not in targets:
                targets.append(sibling)
    api = _device_state()
    state_file = STATE / 'device-state.json'
    saved = api['load_state'](state_file).get('touchpad_disabled') if api else None
    if action == 'on':
        enable = True
    elif action == 'off':
        enable = False
    else:
        enable = bool(saved)
    lua_val = 'true' if enable else 'false'
    ok = False
    for name in targets:
        if not re.fullmatch(r'[A-Za-z0-9_.:/\-]+', name):
            continue
        code = f'hl.device({{name="{name}", enabled={lua_val}}})'
        try:
            r = subprocess.run(['/usr/bin/hyprctl', 'eval', code], env=env,
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=1.5)
            if r.returncode == 0:
                ok = True
        except (OSError, subprocess.SubprocessError):
            pass
    if not ok:
        return 1
    if api:
        state = api['load_state'](state_file)
        state['touchpad_disabled'] = not enable
        api['save_state'](state, state_file)
    _hud('Touchpad', 'Enabled' if enable else 'Disabled', icon='touchpad',
         accent='green' if enable else 'amber', muted=not enable,
         note='Built-in trackpad active' if enable else 'Built-in trackpad locked')
    return 0


def handle_kbd_backlight(action):
    """Step ASUS/laptop keyboard backlight via asusctl or systemd-logind."""
    if action not in ('up', 'down'):
        return 64
    if os.access('/usr/bin/asusctl', os.X_OK):
        try:
            subprocess.run(['/usr/bin/asusctl', 'leds', 'next' if action == 'up' else 'prev'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=2)
            out = subprocess.check_output(['/usr/bin/asusctl', 'leds', 'get'],
                                          text=True, stderr=subprocess.DEVNULL, timeout=2)
            level = out.strip().split(':')[-1].strip() or ('Up' if action == 'up' else 'Down')
            lvl_map = {'off': 0.0, 'low': 0.33, 'med': 0.66, 'medium': 0.66, 'high': 1.0}
            _hud('Keyboard Light', level, icon='kbd',
                 level=lvl_map.get(level.lower(), 0.5), accent='cyan')
            return 0
        except (OSError, subprocess.SubprocessError):
            pass
    led = Path('/sys/class/leds/asus::kbd_backlight')
    if led.is_dir():
        try:
            cur = int((led / 'brightness').read_text().strip())
            mx = int((led / 'max_brightness').read_text().strip())
            nxt = max(0, min(mx, cur + (1 if action == 'up' else -1)))
            r = subprocess.run(['/usr/bin/busctl', 'call', 'org.freedesktop.login1',
                                '/org/freedesktop/login1/session/auto',
                                'org.freedesktop.login1.Session', 'SetBrightness', 'ssu',
                                'leds', led.name, str(nxt)],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=2)
            if r.returncode == 0:
                _hud('Keyboard Light', f'{nxt}/{mx}', icon='kbd',
                     level=(nxt / mx) if mx > 0 else 0.0, accent='cyan')
                return 0
        except (OSError, ValueError, subprocess.SubprocessError):
            pass
    return 1


def handle_asus(action):
    """Handle ASUS TUF/ROG Aura, Performance Profile, and ROG Control Center keys."""
    if action == 'profile-next' and os.access('/usr/bin/asusctl', os.X_OK):
        try:
            subprocess.run(['/usr/bin/asusctl', 'profile', 'next'],
                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL, timeout=2)
            out = subprocess.check_output(['/usr/bin/asusctl', 'profile', 'get'],
                                          text=True, stderr=subprocess.DEVNULL, timeout=2)
            first = out.strip().splitlines()[0] if out.strip() else 'Switched'
            prof = first.split(':')[-1].replace('Active profile is', '').strip() or 'Switched'
            prof_lvl = {'quiet': 0.22, 'balanced': 0.56, 'performance': 1.0}.get(prof.lower(), 0.56)
            prof_col = {'quiet': 'cyan', 'balanced': 'blue', 'performance': 'orange'}.get(prof.lower(), 'blue')
            _hud('Performance', prof, icon='profile', level=prof_lvl, accent=prof_col)
            return 0
        except (OSError, subprocess.SubprocessError):
            return 1
    if action == 'aura-next' and os.access('/usr/bin/asusctl', os.X_OK):
        try:
            r = subprocess.run(['/usr/bin/asusctl', 'aura', 'effect', '--next-mode'],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, timeout=2)
            if r.returncode == 0:
                _hud('Keyboard Aura', 'Next Effect', icon='aura', accent='purple', note='RGB lighting updated')
                return 0
        except (OSError, subprocess.SubprocessError):
            pass
        return 1
    if action == 'rog-center':
        app_path = _resolve_control_center_app()
        return toggle_guest_app(app_path, 'ROG Control', icon='rog', accent='red') if app_path else 1
    return 64


def main():
    os.umask(0o077)
    if os.getuid() == 0 or os.getuid() != os.geteuid():
        return 77
    if len(sys.argv) == 3:
        cmd, arg = sys.argv[1], sys.argv[2]
        if cmd == 'brightness':
            return adjust_brightness(arg)
        if cmd == 'volume':
            return handle_volume(arg)
        if cmd == 'touchpad':
            return handle_touchpad(arg)
        if cmd == 'kbd-backlight':
            return handle_kbd_backlight(arg)
        if cmd == 'asus':
            return handle_asus(arg)
        if cmd == 'app':
            return toggle_guest_app(arg)
    if len(sys.argv) != 2:
        return 64
    if sys.argv[1] == 'hold-display':
        return hold_display()
    if sys.argv[1] in EVENTS:
        return notify(sys.argv[1])
    if sys.argv[1] not in ('login', 'private-login'):
        return 64
    # This is only a display-manager entry. Never nest a compositor on an
    # active desktop, or turn a terminal in GNOME into a session switcher.
    if any(os.getenv(k) for k in ('DISPLAY', 'WAYLAND_DISPLAY', 'WAYLAND_SOCKET', 'HYPRLAND_INSTANCE_SIGNATURE')):
        return 77
    runtime = Path(os.getenv('XDG_RUNTIME_DIR', ''))
    if (not runtime.is_absolute() or not runtime.is_dir() or runtime.is_symlink() or
            runtime.stat().st_uid != os.getuid() or runtime.stat().st_mode & 0o077):
        return 77
    # Own an activation bus for this login only. Never import the nested
    # display into systemd --user or the user's normal desktop bus.
    if not configuration():
        return 78
    normalize_priority()
    if sys.argv[1] == 'login':
        env = dict(os.environ, TUX_PRIVATE_BUS='1', XDG_SESSION_DESKTOP='Tuxintosh',
                 XDG_CURRENT_DESKTOP='Hyprland', XDG_SESSION_TYPE='wayland')
        for key in ('DBUS_SESSION_BUS_ADDRESS', 'DBUS_STARTER_ADDRESS', 'DBUS_STARTER_BUS_TYPE',
                    'DBUS_SESSION_BUS_PID', 'DBUS_SESSION_BUS_WINDOWID', 'WAYLAND_SOCKET'):
            env.pop(key, None)
        wrapper = '/usr/bin/dbus-run-session'
        os.execve(wrapper, [wrapper, '--', PY, '-IB', str(HERE / 'session.py'), 'private-login'], env)
    if os.getenv('TUX_PRIVATE_BUS') != '1' or not os.getenv('DBUS_SESSION_BUS_ADDRESS'):
        return 77
    lock = (runtime / 'tuxintosh-login.lock').open('a')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        return 75
    stop_requested = False

    def stopping(*args):
        nonlocal stop_requested
        stop_requested = True
    for sig in (signal.SIGINT, signal.SIGHUP, signal.SIGTERM):
        signal.signal(sig, stopping)
    with tempfile.TemporaryDirectory(prefix='tux-session-', dir=runtime) as run:
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as chan:
            control = run + '/control'
            chan.bind(control)
            chan.settimeout(.35)
            env = dict(os.environ, TUX_CONTROL=control, TUX_CONTROLLER=str(HERE / 'session.py'),
                       TUX_HOTKEY_SOCKET=str(HOTKEY_SOCKET),
                       HYPRLAND_NO_SD_VARS='1', HYPRLAND_NO_SD_TARGET='1', HYPRLAND_NO_SD_NOTIFY='1',
                       XDG_SESSION_TYPE='wayland', XDG_SESSION_DESKTOP='Tuxintosh',
                       XDG_CURRENT_DESKTOP='Hyprland', XDG_CONFIG_HOME=run + '/config',
                       XDG_STATE_HOME=run + '/state')
            for k in ('XDG_CONFIG_HOME', 'XDG_STATE_HOME'):
                Path(env[k]).mkdir(mode=0o700)
            # No imports into a pre-existing user systemd or D-Bus environment.
            # The package inherits the ordinary Linux configuration via Controller.
            layout = runpy.run_path(str(HERE / 'displays.py'))['Layout'](run, record, configuration())
            proc = subprocess.Popen(['/usr/bin/start-hyprland', '--', '--config', layout.path], env=env,
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            mgr = None
            deadline = time.monotonic() + 45
            record('Starting isolated compositor')
            try:
                while proc.poll() is None and not stop_requested:
                    k, info = read_event(chan)
                    if k == 'ready' and info.get('WAYLAND_DISPLAY') and info.get('HYPRLAND_INSTANCE_SIGNATURE'):
                        # A config reload may replay a ready notification. A
                        # fresh instance, in contrast, has lost the guest windows.
                        if mgr and info['HYPRLAND_INSTANCE_SIGNATURE'] == mgr.env.get('HYPRLAND_INSTANCE_SIGNATURE'):
                            continue
                        if mgr:  # compositor watchdog restarted
                            mgr.leave()
                            break
                        guest = dict(os.environ, XDG_CURRENT_DESKTOP='Hyprland',
                                     XDG_SESSION_TYPE='wayland', XDG_SESSION_DESKTOP='Tuxintosh')
                        guest.update(info)
                        layout.env = guest
                        mgr = Controller(guest, layout)
                        record('Compositor ready')
                        dev_mod = HERE / 'device_state.py'
                        if dev_mod.is_file():
                            dev_api = runpy.run_path(str(dev_mod))
                            threading.Thread(
                                target=dev_api['restore_state'],
                                args=(STATE / 'device-state.json', guest),
                                daemon=True,
                            ).start()
                        # Re-apply saved LUT brightness so screen matches the top-right UI.
                        rt = guest.get('XDG_RUNTIME_DIR') or f'/run/user/{os.getuid()}'
                        bfile = Path(rt) / 'tuxintosh-brightness.state'
                        if bfile.is_file():
                            with contextlib.suppress(OSError, ValueError):
                                saved_pct = max(15, min(100, int(bfile.read_text().strip())))
                                if saved_pct < 100:
                                    threading.Thread(
                                        target=_hyprsunset_set_gamma,
                                        args=(saved_pct, guest),
                                        daemon=True,
                                    ).start()
                    elif mgr and k == 'outputs':
                        layout.restore()
                    elif mgr and k in ('mic-mute', 'volume-mute', 'volume-up', 'volume-down',
                                       'brightness-up', 'brightness-down',
                                       'touchpad-toggle', 'touchpad-off', 'touchpad-on',
                                       'kbd-up', 'kbd-down', 'asus-aura', 'asus-profile', 'asus-rog'):
                        dev_mod = HERE / 'device_state.py'
                        if dev_mod.is_file():
                            dev_api = runpy.run_path(str(dev_mod))
                            sp = STATE / 'device-state.json'
                            if k == 'mic-mute':
                                muted = dev_api['toggle_mic_mute'](sp, mgr.env)
                                record('Mic ' + ('muted' if muted else 'unmuted'))
                                _hud('Microphone', 'Muted' if muted else 'Active', icon='mic',
                                     accent='red' if muted else 'green', muted=muted,
                                     note='Saved across reboots', env=mgr.env)
                            elif k == 'volume-mute':
                                muted = dev_api['toggle_speaker_mute'](sp, mgr.env)
                                record('Speaker ' + ('muted' if muted else 'unmuted'))
                                pct, _ = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@', mgr.env)
                                _hud('Volume', 'Muted' if muted else f'{pct or 0}%', icon='volume',
                                     level=(pct or 0) / 100.0, accent='red' if muted else 'blue',
                                     muted=muted, env=mgr.env)
                            elif k == 'volume-up':
                                dev_api['apply_speaker_muted'](False, mgr.env)
                                dev_api['adjust_volume'](5, mgr.env)
                                pct, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@', mgr.env)
                                if pct is not None:
                                    dev_api['save_speaker_volume'](pct / 100.0, muted=muted, path=sp)
                                    _hud('Volume', 'Muted' if muted else f'{pct}%', icon='volume',
                                         level=pct / 100.0, accent='red' if muted else 'blue',
                                         muted=muted, env=mgr.env)
                            elif k == 'volume-down':
                                dev_api['adjust_volume'](-5, mgr.env)
                                pct, muted = _wpctl_read_volume('@DEFAULT_AUDIO_SINK@', mgr.env)
                                if pct is not None:
                                    dev_api['save_speaker_volume'](pct / 100.0, muted=muted, path=sp)
                                    _hud('Volume', 'Muted' if muted else f'{pct}%', icon='volume',
                                         level=pct / 100.0, accent='red' if muted else 'blue',
                                         muted=muted, env=mgr.env)
                            elif k == 'brightness-up':
                                _step_brightness(5, mgr.env)
                            elif k == 'brightness-down':
                                _step_brightness(-5, mgr.env)
                            elif k == 'touchpad-toggle':
                                off = dev_api['toggle_touchpad'](sp, mgr.env)
                                record('Touchpad ' + ('disabled' if off else 'enabled'))
                                _hud('Touchpad', 'Disabled' if off else 'Enabled', icon='touchpad',
                                     accent='orange' if off else 'green', muted=off,
                                     note='Saved across reboots', env=mgr.env)
                            elif k == 'touchpad-off':
                                dev_api['set_touchpad_disabled'](True, sp, mgr.env)
                                record('Touchpad disabled')
                                _hud('Touchpad', 'Disabled', icon='touchpad', accent='orange',
                                     muted=True, note='Saved across reboots', env=mgr.env)
                            elif k == 'touchpad-on':
                                dev_api['set_touchpad_disabled'](False, sp, mgr.env)
                                record('Touchpad enabled')
                                _hud('Touchpad', 'Enabled', icon='touchpad', accent='green',
                                     muted=False, note='Saved across reboots', env=mgr.env)
                            else:
                                _handle_extra_hardware(k, mgr.env)
                    elif mgr and k:
                        mgr.on_command(k)
                    if mgr:
                        mgr.tick()
                        if mgr.done:
                            break
                    elif time.monotonic() > deadline:
                        record('Compositor startup timed out')
                        break
            finally:
                if mgr:
                    mgr.leave()
                    end = time.monotonic() + 134
                    while mgr.boot and time.monotonic() < end:
                        mgr.tick()
                        time.sleep(.25)
                    mgr.display.close()
                    if proc.poll() is None:
                        with contextlib.suppress(OSError, subprocess.TimeoutExpired):
                            layout.ctl('dispatch', 'hl.dsp.exit()')
                            proc.wait(5)
                stop(proc)
                record('Ended login session')
    return 0


if __name__ == '__main__':
    sys.exit(main())

# Compatibility aliases for device scripts and earlier hotkey handlers.
_adjust_brightness = adjust_brightness
_adjust_kbd_backlight = handle_kbd_backlight
_handle_asus = handle_asus



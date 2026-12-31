#!/usr/bin/python3 -IB
# SPDX-License-Identifier: GPL-3.0-or-later
"""One boot, in its own subreaper. No global kill, no privileged operations."""
import contextlib
import ctypes
import os
from pathlib import Path
import runpy
import select
import signal
import socket
import subprocess
import sys
import threading
import time

GRACE = 125
FAST_POLL = 1.0
SLOW_POLL = 3.0


class Startup:
    """Classify launcher errors locally. The controller logs only fixed tags and exit code."""
    stages = (b"tuxintosh: metal via reims", b"tuxintosh: filtered linux volume",
            b"tuxintosh: read-only disk images", b"tuxintosh: pc model and processor")
    # Specific diagnostics outrank generic follow-up errors and optional helper failures.
    reasons = (
        ("kernel", (b"tuxintosh kernel failure:",)),
        ("x-auth", (b"no protocol specified", b"authorization required, but no authorization protocol",
                    b"invalid mit-magic-cookie", b"invalid protocol specified", b"authorization failed",
                    b"x11 connection rejected because of wrong authentication")),
        ("xcb", (b"could not connect to display", b"x11 connection broke", b"cannot open display",
                 b"x connection refused", b"x11 connection refused", b"xcb connection refused",
                 b"cannot connect to x server", b"could not connect to x server", b"cannot open x display")),
        ("qt-plugin", (b"no qt platform plugin", b"could not load the qt platform plugin")),
        ("driver", (b"failed to create opengl", b"failed to create glx", b"glxbad", b"egl_not_initialized",
                    b"failed to load driver", b"cannot create platform opengl context", b"failed to create context",
                    b"failed to create egl", b"glx extension missing", b"libgl error: failed to load")),
        ("qpa", (b"qt.qpa.xcb:", b"qt.qpa.plugin:")),
        ("loader", (b"error while loading shared libraries", b"symbol lookup error")),
        ("active", (b"tuxintosh already has an active session", b"the desktop is already running",
                    b"close the existing tuxintosh session",)),
        ("options", (b"unknown option", b"unrecognized arguments:", b"missing value after")),
        ("storage", (b"no space left on device", b"disk quota exceeded", b"read-only file system")),
        ("resources", (b"cannot allocate memory", b"too many open files", b"resource temporarily unavailable")),
        ("permission", (b"permissionerror:", b"permission denied")),
        ("launcher", (b"traceback (most recent call last)", b"modulenotfounderror:", b"syntaxerror:")),
    )

    def __init__(self):
        self.stage = 0
        self.reason = len(self.reasons)
        self.active = True
        self.reader = None

    def drain(self, fd):
        # Bounded reads, including for binaries or output with no newlines. After
        # startup keep draining to prevent backpressure, without examining output.
        tail = b""
        try:
            while True:
                block = os.read(fd, 32768)
                if not block:
                    break
                if self.active:
                    # Recovery can still launch a build with the old prefix.
                    raw = tail + block.lower()
                    data = raw.replace(b"apfelkern", b"tuxintosh")
                    for i, token in enumerate(self.stages, 1):
                        if token in data:
                            self.stage = max(self.stage, i)
                    for i, (_, words) in enumerate(self.reasons[:self.reason]):
                        if any(w in data for w in words):
                            self.reason = i
                            break
                    tail = raw[-64:]
                    del raw, data
                else:
                    tail = b""
                del block
        except OSError:
            pass
        finally:
            os.close(fd)

    def start(self, args):
        # The diagnostic reader must never become a prerequisite for boot.
        read = write = None
        try:
            read, write = os.pipe()
            reader = threading.Thread(target=self.drain, args=(read,), daemon=True)
            reader.start()
            self.reader = reader
        except (OSError, RuntimeError):
            if read is not None:
                os.close(read)
            if write is not None:
                os.close(write)
            write = None
        try:
            return subprocess.Popen(args, start_new_session=True, stdin=subprocess.DEVNULL,
                                    stdout=subprocess.DEVNULL,
                                    stderr=write if write is not None else subprocess.DEVNULL)
        finally:
            if write is not None:
                os.close(write)

    def summary(self, rc, seen):
        # An independent child may keep stderr open. Never wait for its exit.
        if self.reader:
            self.reader.join(timeout=.08)
        self.active = False
        stage = ("init", "gpu", "volume", "devices", "scratch")[self.stage]
        reason = self.reason
        cause = self.reasons[reason][0] if reason < len(self.reasons) else "unknown"
        live = ",".join(k for k in ("gpu", "qt", "launchd", "ws") if k in seen) or "none"
        return f"boot-exit status={rc} step={stage} seen={live} hint={cause}"


def children(pid):
    # All four supervisors (this worker, launcher, launcher worker, Qt)
    # create their managed processes on the main thread.
    try:
        return [int(v) for v in Path(f"/proc/{pid}/task/{pid}/children").read_text().split()]
    except OSError:
        return []


def exe(pid):
    try:
        return os.readlink(f"/proc/{pid}/exe").removesuffix(" (deleted)")
    except OSError:
        return None


def comm(pid):
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except (OSError, UnicodeError):
        return ""


def direct_signal(pid, sig, allowed=None):
    # Open first, then verify ancestry and identity. Even a PID reused at
    # this point cannot redirect the signal to another desktop.
    try:
        fd = os.pidfd_open(pid)
        try:
            if pid not in children(os.getpid()) or (allowed is not None and exe(pid) not in allowed):
                return False
            signal.pidfd_send_signal(fd, sig)
            return True
        finally:
            os.close(fd)
    except OSError:
        return False


def progress(pid):
    try:
        s = Path(f"/proc/{pid}/task/{pid}/status").read_text()
    except (OSError, UnicodeError):
        return None
    state = next((r.split()[1] for r in s.splitlines() if r.startswith("State:")), "")
    if state in ("Z", "X"):
        return None
    n = next((int(r.split()[1]) for r in s.splitlines() if r.startswith("voluntary_ctxt_switches:")), 0)
    return state, n


class Health:
    """Infer a possible hang conservatively. Only process loss triggers a restart."""

    def __init__(self, start):
        self.start = start
        self.seen = set()
        self.missing = {}
        self.last_beat = None
        self.beat_at = start
        self.next_warning = 0
        self.warned = False

    def sample(self, now, live, pulse, stopped=False):
        self.seen.update(live)
        for k in live:
            self.missing.pop(k, None)
        for k in self.seen - live:
            self.missing.setdefault(k, now)
        if any(now - since >= delay for k, delay in (("gpu", 4), ("qt", 8), ("launchd", 20))
               if (since:=self.missing.get(k)) is not None):
            return "graphics" if "gpu" in self.missing else "lost"
        if "qt" not in live or "launchd" not in live:
            suspect = now - self.start > 180
        else:
            if pulse is not None and pulse != self.last_beat:
                self.last_beat = pulse
                self.beat_at = now
            suspect = (now - self.beat_at >= 45 or
                     ("ws" in self.missing and now - self.missing["ws"] >= 45) or
                     ("ws" not in self.seen and now - self.start > 210))
        if stopped:
            self.missing.setdefault("paused", now)
        else:
            self.missing.pop("paused", None)
        if now - self.missing.get("paused", now) >= 45:
            suspect = True
        if not suspect:
            self.warned = False
        if suspect and not self.warned and now >= self.next_warning:
            self.warned = True
            self.next_warning = now + 90
            return "freeze"
        return None


class Tree:

    def __init__(self, base, root):
        self.root = root
        self.windows = {str(base / 'runtime/bin' / name) for name in ('tuxintosh', 'apfelkern')}
        self.gpu = str(base / 'metal/bin/gpu-host')
        self.kernels = {str(base / x / 'kernel/ikernel') for x in ('runtime', 'metal')}
        self.kernels.add(str(base / 'metal/kernel/ikernel-dual'))
        self.owned = self.kernels | self.windows | {self.gpu}
        self.worker = self.window = self.pid1 = self.ws = 0
        self.gpu_pid = 0
        self.last_ws = -1
        self.saved_fds = {}

    def pin(self, pid):
        if pid and pid not in self.saved_fds:
            with contextlib.suppress(OSError):
                self.saved_fds[pid] = os.pidfd_open(pid)

    def pin_valid(self, pid):
        fd = self.saved_fds.get(pid)
        return fd is not None and not select.select([fd], [], [], 0)[0]

    def signal_worker(self):
        if self.pin_valid(self.worker):
            with contextlib.suppress(OSError):
                signal.pidfd_send_signal(self.saved_fds[self.worker], signal.SIGTERM)

    def sample(self, now):
        if not self.worker:
            for p in children(self.root):
                if exe(p) == exe(self.root):
                    self.worker = p
                    self.pin(p)
                    break
        if self.worker and self.pin_valid(self.worker):
            for p in children(self.worker):
                image = exe(p)
                if image in self.windows:
                    self.window = p
                if image == self.gpu:
                    self.gpu_pid = p
        live = set()
        if self.gpu_pid and exe(self.gpu_pid) == self.gpu:
            live.add("gpu")
        pulse = None
        stopped = False
        if self.window and exe(self.window) in self.windows:
            live.add("qt")
            pulse = progress(self.window)
            for p in children(self.window):
                if exe(p) in self.kernels and comm(p) == "launchd":
                    if p != self.pid1:
                        self.ws = 0
                    self.pid1 = p
                    live.add("launchd")
                    break
        if "launchd" in live:
            stat = progress(self.pid1)
            stopped = bool(stat and stat[0] in "Tt")
            if not self.ws and now - self.last_ws >= 6:
                # launchd may submit its spawn on a dispatch worker thread.
                self.last_ws = now
                try:
                    for line in Path(f"/proc/{self.pid1}/task").iterdir():
                        try:
                            pids = (line / 'children').read_text().split()
                        except OSError:
                            continue
                        self.ws = next((int(x) for x in pids if comm(x) == 'WindowServer'
                                      and exe(x) in self.kernels), 0)
                        if self.ws:
                            break
                except OSError:
                    pass
            if self.ws and comm(self.ws) == "WindowServer" and exe(self.ws) in self.kernels:
                live.add("ws")
                stat = progress(self.ws)
                stopped = stopped or bool(stat and stat[0] in "Tt")
            else:
                self.ws = 0
        return live, pulse, stopped

    def adopted(self):
        # This process launches only one Mac. Reap only direct children,
        # including orphaned grandchildren adopted via PR_SET_CHILD_SUBREAPER.
        # Leave independently launched Linux apps alone.
        left = []
        for pid in children(os.getpid()):
            try:
                if os.waitpid(pid, os.WNOHANG)[0]:
                    continue
            except ChildProcessError:
                continue
            if exe(pid) in self.owned or (pid == self.worker and self.pin_valid(pid)):
                left.append(pid)
        return left


def guard(sock, launcher, software, display_args):
    if ctypes.CDLL(None).prctl(36, 1, 0, 0, 0) != 0:
        raise OSError("cannot isolate children")
    api = runpy.run_path(str(launcher))
    state = api['STATE']
    if api['already_running'](launcher.parents[1], api['DEFAULT_ROOT']):
        sock.send(b'blocked')
        return
    # The installed launcher takes the actual exclusive lock on every boot.
    if (state / 'desktop.lock').exists():
        import fcntl
        try:
            with (state / 'desktop.lock').open('rb') as fp:
                fcntl.flock(fp, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            sock.send(b'blocked')
            return
    startup = Startup()
    try:
        proc = startup.start([str(launcher), *display_args] + (['--software'] if software else []))
    except OSError as exc:
        with contextlib.suppress(OSError):
            sock.send(f'boot-spawn errno={exc.errno}'.encode())
        raise
    tree = Tree(launcher.parents[1] / 'build', proc.pid)
    health = Health(time.monotonic())
    requested = False
    lost = False
    force = False
    reported = False
    next_sample = 0
    ready = False

    def send(event):
        nonlocal lost
        if not lost:
            try:
                sock.send(event.encode())
            except OSError:
                lost = True

    def end():
        nonlocal requested
        if not requested:
            requested = time.monotonic()
            if proc.poll() is None:
                direct_signal(proc.pid, signal.SIGTERM)
            else:
                tree.signal_worker()
            send("closing")

    def signal_request(*_):
        nonlocal lost
        lost = True
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGINT):
        signal.signal(sig, signal_request)
    while True:
        now = time.monotonic()
        if lost:
            end()
        if not lost and select.select([sock], [], [], 0)[0]:
            try:
                cmd = sock.recv(128)
            except OSError:
                cmd = b''
            if not cmd:
                lost = True
                end()
            elif cmd == b'halt':
                end()
            elif cmd == b'wait' and requested and reported:
                requested = now
                reported = False
            elif cmd == b'force' and requested and reported:
                force = True
            elif cmd == b'resume':
                health.warned = False
                health.next_warning = now + 120
        done = proc.poll() is not None
        if done:
            remaining = tree.adopted()
            if not remaining:
                break
            if not requested:
                end()
            if force:
                for p in remaining:
                    if p == tree.worker and tree.pin_valid(p):
                        direct_signal(p, signal.SIGKILL)
                    else:
                        direct_signal(p, signal.SIGKILL, tree.owned)
        elif force:
            direct_signal(proc.pid, signal.SIGKILL)
        elif not requested and now >= next_sample:
            live, pulse, stopped = tree.sample(now)
            if not ready and {'qt', 'launchd'} <= live:
                ready = True
                startup.active = False
                send("running")
            event = health.sample(now, live, pulse, stopped)
            if event:
                send(event)
                if event in ("lost", "graphics"):
                    end()
            next_sample = now + (SLOW_POLL if ready else FAST_POLL)
        if requested and now - requested >= GRACE and not reported:
            reported = True
            send("stuck")
            if lost:
                break  # Never force after losing our controller.
        if lost and requested and now - requested >= GRACE:
            break
        if lost:
            time.sleep(.25)
        else:
            select.select([sock], [], [], .15 if force else .65)
    if not ready and proc.returncode is not None:
        message = startup.summary(proc.returncode, health.seen)
        send(message)
        if message.endswith('hint=active'):
            send('blocked')
            return
    send("finished" if ready else "startup")


if __name__ == "__main__":
    sock = socket.socket(fileno=int(sys.argv[1]))
    try:
        guard(sock, Path(sys.argv[2]), sys.argv[3] == 'safe', sys.argv[4:])
    except Exception:
        with contextlib.suppress(OSError):
            sock.send(b'error')
        raise

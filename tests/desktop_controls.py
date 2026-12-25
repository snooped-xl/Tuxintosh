#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Integration check for the native Qt shell. Run under a private xvfb-run display only."""
import ctypes as c
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time


def check_private_display():
    if not (os.environ.get("APFELKERN_TEST_XVFB") == "1" and
            re.fullmatch(r":[0-9]+", os.environ.get("DISPLAY", "")) and
            "xvfb-run." in os.environ.get("XAUTHORITY", "") and
            "WAYLAND_DISPLAY" not in os.environ):
        raise SystemExit("Use env -u DISPLAY -u WAYLAND_DISPLAY APFELKERN_TEST_XVFB=1 xvfb-run -a with this test")
    number = os.environ["DISPLAY"].encode()
    for entry in Path("/proc").glob("[0-9]*/cmdline"):
        try:
            cmd = entry.read_bytes().split(b"\0")
            if len(cmd) >= 2 and cmd[0].split(b"/")[-1] == b"Xvfb" and cmd[1] == number:
                return
        except OSError:
            pass
    raise SystemExit("No private Xvfb server for this display")


class Message(c.Structure):
    _fields_ = [("type", c.c_int), ("serial", c.c_ulong), ("sent", c.c_int), ("display", c.c_void_p),
                ("window", c.c_ulong), ("atom", c.c_ulong), ("format", c.c_int), ("data", c.c_long * 5),
                ("padding", c.c_long * 20)]


def run(exe, finish):
    check_private_display()
    x = c.CDLL("libX11.so.6")
    test = c.CDLL("libXtst.so.6")
    x.XOpenDisplay.restype = c.c_void_p
    x.XDefaultRootWindow.restype = x.XInternAtom.restype = c.c_ulong
    d = c.c_void_p(x.XOpenDisplay(None))
    assert d
    root = c.c_ulong(x.XDefaultRootWindow(d))

    def sync():
        x.XSync(d, 0)
        time.sleep(.08)

    def key(name, down=None):
        for b in ([1, 0] if down is None else [down]):
            code = x.XKeysymToKeycode(d, x.XStringToKeysym(name.encode()))
            assert code
            test.XTestFakeKeyEvent(d, code, b, 0)
            sync()

    def grabbed():
        kb = x.XGrabKeyboard(d, root, 0, 1, 1, 0)
        if kb == 0:
            x.XUngrabKeyboard(d, 0)
        mouse = x.XGrabPointer(d, root, 0, 0, 1, 1, 0, 0, 0)
        if mouse == 0:
            x.XUngrabPointer(d, 0)
        sync()
        assert kb == mouse and kb in (0, 1), (kb, mouse)
        return bool(kb)

    with tempfile.TemporaryDirectory() as name, socket.socket() as server:
        tmp = Path(name)
        config = tmp / "config" / "Apfelkern" / "Apfelkern.conf"
        config.parent.mkdir(parents=True)
        config.write_text("[General]\nclipboard=false\n")
        guest = tmp / "root"
        (guest / "sbin").mkdir(parents=True)
        (guest / "sbin" / "launchd").touch()
        fake = tmp / "dummy"
        fake.write_text("#!/bin/sh\nset -e\necho start >>starts\nwhile [ ! -f scratch/host-halt ]; do sleep .04; done\n"
                        "sleep .35\necho confirmed >proof\nexit " + str(ord(finish)) + "\n")
        fake.chmod(0o700)
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(5)
        args = [exe, "--root", guest, "--kernel", fake, "--scratch", tmp / "scratch",
                "--port", str(server.getsockname()[1]), "--panel", "1920x1080", "--refresh", "72",
                "--shutdown-on-close", "--fullscreen-output", "screen"]
        env = dict(os.environ, HOME=name, XDG_CONFIG_HOME=str(tmp / "config"), XDG_CACHE_HOME=str(tmp / "cache"),
                   XDG_DATA_HOME=str(tmp / "data"), XDG_RUNTIME_DIR=name, APFELKERN_SOFTWARE="1",
                   QT_QPA_PLATFORM="xcb", QT_ACCESSIBILITY="0")
        log = tmp / "output"
        with log.open("w") as stream, subprocess.Popen(args, cwd=tmp, env=env, stderr=stream) as app:
            try:
                with server.accept()[0] as conn:
                    conn.sendall(struct.pack("<4sIII4sIII", b"IDPW", 1, 72, 0, b"IDFB", 320, 200, 1)
                                 + bytes([135, 74, 44, 255]) * 320 * 200)
                    time.sleep(.65)
                    rows = subprocess.check_output(["xwininfo", "-root", "-tree"], text=True)
                    match = re.search(r'(0x[0-9a-f]+) "Apfelkern": .*?1280x800\+0\+0', rows)
                    assert match, rows
                    win = c.c_ulong(int(match[1], 16))
                    x.XSetInputFocus(d, win, 2, 0)
                    test.XTestFakeMotionEvent(d, 0, 230, 324, 0)
                    sync()

                    def read():
                        data = b""
                        while select.select([conn], [], [], .06)[0]:
                            chunk = conn.recv(4096)
                            assert chunk
                            data += chunk
                        return list(struct.iter_unpack("<4sIIII", data))

                    def keys():
                        return [(a, b) for kind, page, a, b, _ in read() if kind == b"IDKY" and page == 7]

                    assert not grabbed()
                    assert "performance t_ms" not in log.read_text()
                    read()
                    key("F6")
                    assert grabbed(), "F6 failed to grab"
                    assert keys() == []
                    request = guest / "Users/darwin/Library/Caches/Apfelkern/open-spotlight"
                    for name, usage in (("Super_L", 227), ("Super_R", 231)):
                        key(name, 1)
                        assert not request.exists()
                        key(name, 0)
                        events = keys()
                        assert events == [(usage, 1), (usage, 0)], events
                        assert request.read_bytes() == b""
                        request.unlink()
                    key("Super_L", 1)
                    key("c")
                    key("Super_L", 0)
                    events = keys()
                    assert events == [(227, 1), (6, 1), (6, 0), (227, 0)], events
                    assert not request.exists()
                    key("F5")
                    time.sleep(1.1)
                    assert "performance t_ms" in log.read_text()
                    key("F5")
                    assert not keys()
                    test.XTestFakeMotionEvent(d, 0, 444, 375, 0)
                    test.XTestFakeButtonEvent(d, 1, 1, 0)
                    test.XTestFakeButtonEvent(d, 1, 0, 0)
                    sync()
                    data = [row[3] for row in read() if row[0] == b"IDPR"]
                    assert 1 in data and data[-1] == 0, data
                    key("F6")
                    assert not grabbed(), "F6 failed to release"
                    assert not keys()
                    key("Super_L")
                    assert not request.exists()
                    keys()
                    key("F6")
                    assert grabbed()
                    key("Shift_L", 1)
                    x.XSetInputFocus(d, root, 2, 0)
                    sync()
                    key("Shift_L", 0)
                    assert not grabbed(), "focus loss did not release"
                    assert keys() == [(225, 1), (225, 0)]
                    x.XSetInputFocus(d, win, 2, 0)
                    sync()
                    key("F6")
                    assert grabbed()
                    event = Message()
                    event.type, event.format, event.window = 33, 32, win.value
                    event.atom = x.XInternAtom(d, b"WM_PROTOCOLS", 0)
                    event.data[0] = x.XInternAtom(d, b"WM_DELETE_WINDOW", 0)
                    x.XSendEvent(d, win, 0, 0, c.byref(event))
                    sync()
                    assert (tmp / "scratch" / "host-halt").is_file()
                    assert not grabbed()
                    assert app.poll() is None
                    assert app.wait(timeout=5) == 0
                    assert (tmp / "proof").read_text().strip() == "confirmed"
                    assert (tmp / "starts").read_text().splitlines() == ["start"]
                    assert "launchd exit " + str(ord(finish)) in log.read_text()
                    print("Passed X11 grabs, both Super taps, direct Spotlight requests, Cmd+C, pointer, F5, focus loss and close, exit", finish)
            except BaseException:
                print(log.read_text(), file=sys.stderr)
                raise
            finally:
                if app.poll() is None:
                    app.terminate()
                    try:
                        app.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        app.kill()
    x.XCloseDisplay(d)


if __name__ == "__main__":
    for status in ("H", "R"):
        run(Path(sys.argv[1]).resolve(strict=True), status)

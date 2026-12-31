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
    if not (os.environ.get("TUXINTOSH_TEST_XVFB") == "1" and
            re.fullmatch(r":[0-9]+", os.environ.get("DISPLAY", "")) and
            "xvfb-run." in os.environ.get("XAUTHORITY", "") and
            "WAYLAND_DISPLAY" not in os.environ):
        raise SystemExit("Use env -u DISPLAY -u WAYLAND_DISPLAY TUXINTOSH_TEST_XVFB=1 xvfb-run -a with this test")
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
    for name in ("TUX_SESSION_DIR", "TUX_ABSOLUTE_MOUSE", "TUX_RAW_MOUSE", "TUX_HOST_CURSOR", "TUX_DUAL_DISPLAY", "TUX_BRIDGE_DIR"):
        os.environ.pop(name, None)
    supports = finish == "R"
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

    def cursor_image():
        class Cursor(c.Structure):
            _fields_ = [(name, c.c_ushort) for name in ("x", "y", "width", "height", "hot_x", "hot_y")]

        fixes = c.CDLL("libXfixes.so.3")
        fixes.XFixesGetCursorImage.restype = c.POINTER(Cursor)
        image = fixes.XFixesGetCursorImage(d)
        assert image
        try:
            cur = image.contents
            return cur.width, cur.height, cur.hot_x, cur.hot_y
        finally:
            x.XFree(image)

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
        config = tmp / "config" / "Tuxintosh" / "Tuxintosh.conf"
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
                   XDG_DATA_HOME=str(tmp / "data"), XDG_RUNTIME_DIR=name, TUXINTOSH_SOFTWARE="1",
                   QT_QPA_PLATFORM="xcb", QT_ACCESSIBILITY="0")
        if supports:
            os.mkfifo(tmp / "cursor", 0o600)
            env["TUX_BRIDGE_DIR"] = name
        log = tmp / "output"
        with log.open("w") as stream, subprocess.Popen(args, cwd=tmp, env=env, stderr=stream) as app:
            try:
                with server.accept()[0] as conn:
                    conn.sendall(struct.pack("<4sIII4sIII", b"IDPW", 1, 72, int.from_bytes(b"IDBX","little"), b"IDFB", 320, 200, 1)
                                 + bytes([135, 74, 44, 255]) * 320 * 200)
                    time.sleep(.65)
                    rows = subprocess.check_output(["xwininfo", "-root", "-tree"], text=True)
                    match = re.search(r'(0x[0-9a-f]+) "Tuxintosh": .*?1280x800\+0\+0', rows)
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

                    time.sleep(.25)
                    assert grabbed(), "initial auto capture"
                    assert "performance t_ms" not in log.read_text()
                    initial = read()
                    assert (b"IDBX", 0, int.from_bytes(b"IDRM", "little"), 0, 0) in initial, initial
                    assert any(row[0] == b"IDPR" for row in initial), initial
                    if supports:
                        conn.sendall(struct.pack("<4sIII",b"IDRM",1,0,0))
                        sync()
                    mission = [(224, 1), (82, 1), (82, 0), (224, 0)]  # Control-Up
                    def burst(*names):
                        for symbol in names:
                            code = x.XKeysymToKeycode(d, x.XStringToKeysym(symbol.encode()))
                            assert code
                            for flag in (1, 0):
                                test.XTestFakeKeyEvent(d, code, flag, 0)
                        sync()
                        time.sleep(.12)
                        return keys()

                    for super_name, usage in (("Super_L", 227), ("Super_R", 231)):
                        key(super_name, 1)
                        assert keys() == [(usage, 1)]
                        key(super_name, 0)
                        time.sleep(.14)
                        events = keys()
                        assert events == [(usage, 0)] + mission, events
                        for symbol, code in (("c", 6), ("v", 25), ("space", 44)):
                            key(super_name, 1)
                            key(symbol)
                            key(super_name, 0)
                            events = keys()
                            assert events == [(usage, 1), (code, 1), (code, 0), (usage, 0)], events
                    # Drain any in-flight synthetic chord before unrelated typing.
                    events = burst("Super_L", "a")
                    assert events == [(227, 1), (227, 0)] + mission + [(4, 1), (4, 0)], events
                    events = burst("Super_R", "F6")
                    assert events == [(231, 1), (231, 0), (63, 1), (63, 0)], events
                    key("Super_L", 1)
                    time.sleep(.76)
                    key("Super_L", 0)
                    events = keys()
                    assert events == [(227, 1), (227, 0)], events
                    # A Command-scroll is a chord too.
                    key("Super_R", 1)
                    for state in (1, 0):
                        test.XTestFakeButtonEvent(d, 4, state, 0)
                    sync()
                    key("Super_R", 0)
                    events = keys()
                    assert events == [(231, 1), (231, 0)], events
                    print("PASS both Super taps -> Control-Up, Cmd-Space once, Cmd-C/V, fast typing, F6 cancellation, hold and wheel", flush=True)
                    def hold_to_release():
                        key("F6", 1)
                        time.sleep(10.25)
                        key("F6", 0)
                        assert not grabbed()
                    key("F5")
                    time.sleep(1.1)
                    assert "performance t_ms" in log.read_text()
                    key("F5")
                    assert not keys()
                    def mouse():
                        events = read()
                        return [(kind,*struct.unpack("<ff",struct.pack("<II",a,b)),buttons)
                            for kind,a,b,buttons,_ in events if kind in (b"IDPR", b"IDRM")]

                    if supports:
                        def motion(dx,dy,buttons):
                            test.XTestFakeRelativeMotionEvent(d,dx,dy,0)
                            sync()
                            result = mouse()
                            assert result == [(b"IDRM", dx, dy, buttons)], result

                        def button(num, flag, buttons):
                            test.XTestFakeButtonEvent(d,num,flag,0)
                            sync()
                            result = mouse()
                            assert result == [(b"IDRM", 0., 0., buttons)], result

                        motion(17, -8, 0)
                        for _ in range(8):
                            test.XTestFakeButtonEvent(d, 1, 1, 0)
                            for _ in range(8):
                                test.XTestFakeRelativeMotionEvent(d, 3, -2, 0)
                            test.XTestFakeButtonEvent(d, 1, 0, 0)
                            sync()
                            burst = mouse()
                            # XI2 may combine consecutive moves, never across a button change.
                            assert burst[0] == (b"IDRM",0,0,1) and burst[-1] == (b"IDRM",0,0,0), burst
                            moves = burst[1:-1]
                            assert all(k == b"IDRM" and b == 1 and dx > 0 and 2*dx == -3*dy
                                       for k,dx,dy,b in moves), burst
                            assert sum(dx for _,dx,_,_ in moves) == 24, burst
                        print("PASS 8 rapid drags with no event reordering")
                        button(1, 1, 1)
                        motion(2400,0,1)
                        motion(93,0,1)
                        motion(0,-2100,1)
                        motion(0,-88,1)
                        button(3, 1, 3)
                        motion(-1400,1100,3)
                        button(1,0,2)
                        button(3,0,0)
                        motion(-18,9,0)
                        # Relative motion must outlast the portal's lease.
                        time.sleep(.85)
                        motion(-6,-4,0)
                        button(1,1,1)
                        hold_to_release()
                        assert mouse() == [(b"IDRM",0.,0.,0)]
                        test.XTestFakeButtonEvent(d,1,0,0)
                        test.XTestFakeMotionEvent(d,0,444,375,0)
                        sync()
                        after=mouse()
                        assert after and all(k == b"IDPR" for k,*_ in after), after
                        key("F6")
                        motion(9,5,0)
                        # Only a valid shape confirms that the guest hid its cursor.
                        fd = os.open(tmp / "cursor", os.O_NONBLOCK | os.O_WRONLY)
                        with os.fdopen(fd, "wb", buffering=0) as pipe:
                            packet = struct.pack("<4sBBBB", b"CUR1", 14, 20, 3, 3) + struct.pack("<I", 0xff202122)*961
                            assert pipe.write(packet) == len(packet)
                            sync()
                            test.XTestFakeMotionEvent(d, 0, 640, 400, 0)
                            sync()
                            shape = cursor_image()
                            assert shape == (14, 20, 3, 3), shape
                            test.XTestFakeButtonEvent(d, 1, 1, 0)
                            sync()
                            test.XTestFakeMotionEvent(d, 0, 960, 400, 0)
                            sync()
                            test.XTestFakeButtonEvent(d, 1, 0, 0)
                            sync()
                            drag = mouse()
                            assert drag == [(b"IDPR", .5, .5, 0), (b"IDPR", .5, .5, 1),
                                            (b"IDPR", .75, .5, 1), (b"IDPR", .75, .5, 0)], drag
                        sync()
                        motion(11, 7, 0)
                        # The bridge can briefly disconnect while macOS finishes logging in.
                        time.sleep(.2)
                        fd = os.open(tmp / "cursor", os.O_NONBLOCK | os.O_WRONLY)
                        with os.fdopen(fd, "wb", buffering=0) as pipe:
                            large = struct.pack("<4sBBBB", b"CUR1", 22, 31, 4, 4) + packet[8:]
                            assert pipe.write(large) == len(large)
                            sync()
                            shape = cursor_image()
                            assert shape == (22, 31, 4, 4), shape
                        sync()
                        motion(2, 1, 0)
                        print("PASS native cursor handoff, absolute drag, fallback and larger cursor after reconnect", flush=True)
                    else:
                        test.XTestFakeMotionEvent(d, 0, 444, 375, 0)
                        test.XTestFakeButtonEvent(d, 1, 1, 0)
                        test.XTestFakeButtonEvent(d, 1, 0, 0)
                        sync()
                        result = mouse()
                        assert all(row[0] == b"IDPR" for row in result)
                        data = [row[3] for row in result]
                        assert 1 in data and data[-1] == 0, data
                    print("PASS relative HID beyond edges, button masks, toggle and lease" if supports else "PASS absolute fallback with an older kernel")
                    hold_to_release()
                    assert not keys()
                    key("Super_L")
                    assert not any(code in (44, 82) for code, state in keys())
                    key("F6")
                    assert grabbed()
                    key("Shift_L", 1)
                    if supports:
                        test.XTestFakeButtonEvent(d,1,1,0)
                        sync()
                    x.XSetInputFocus(d, root, 2, 0)
                    sync()
                    key("Shift_L", 0)
                    if supports:
                        test.XTestFakeButtonEvent(d,1,0,0)
                        sync()
                    assert not grabbed(), "focus loss did not release"
                    events=read()
                    assert [(a,b) for kind,page,a,b,_ in events if kind==b"IDKY"] == [(225, 1), (225, 0)]
                    if supports:
                        assert [row[3] for row in events if row[0]==b"IDRM"]==[1,0],events
                        print("PASS focus loss released held mouse and keyboard")
                    x.XSetInputFocus(d, win, 2, 0)
                    sync()
                    time.sleep(.25)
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
                    print("Passed X11 grabs, both Super taps for Mission Control, fast follow-up typing, F6 cancellation, Cmd+C/V, real Cmd-Space, pointer, F5, focus loss and close, exit", finish)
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
